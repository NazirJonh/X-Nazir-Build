/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup RNA
 */

#include <algorithm>
#include <cstdlib>
#include <optional>

#include <fmt/format.h>

#include "DNA_brush_types.h"
#include "DNA_gpencil_legacy_types.h"
#include "DNA_material_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"

#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_vector.h"
#include "BLI_string.h"
#include "BLI_string_utf8_symbols.h"
#include "BLI_uuid.h"

#include "BKE_brush.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_curve_patch.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_material_resolve.hh"

#include "BLT_translation.hh"

#include "RNA_define.hh"
#include "RNA_enum_types.hh"

#include "rna_internal.hh"

#include "IMB_imbuf.hh"

#include "WM_types.hh"

namespace blender {

static const EnumPropertyItem prop_direction_items[] = {
    {0, "ADD", ICON_ADD, "Add", "Add effect of brush"},
    {BRUSH_DIR_IN, "SUBTRACT", ICON_REMOVE, "Subtract", "Subtract effect of brush"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem sculpt_stroke_method_items[] = {
    {BRUSH_STROKE_DOTS, "DOTS", 0, "Dots", "Apply paint on each mouse move step"},
    {BRUSH_STROKE_DRAG_DOT,
     "DRAG_DOT",
     0,
     "Drag Dot",
     "Allows a single dot to be carefully positioned"},
    {BRUSH_STROKE_SPACE,
     "SPACE",
     0,
     "Space",
     "Limit brush application to the distance specified by spacing"},
    {BRUSH_STROKE_AIRBRUSH,
     "AIRBRUSH",
     0,
     "Airbrush",
     "Keep applying paint effect while holding mouse (spray)"},
    {BRUSH_STROKE_ANCHORED,
     "ANCHORED",
     0,
     "Anchored",
     "Keep the brush anchored to the initial location"},
    {BRUSH_STROKE_LINE, "LINE", 0, "Line", "Draw a line with dabs separated according to spacing"},
    {BRUSH_STROKE_CURVE,
     "CURVE",
     0,
     "Curve",
     "Define the stroke curve with a Bézier curve (dabs are separated according to spacing)"},
    {BRUSH_STROKE_CURVE_PATCH,
     "CURVE_PATCH",
     0,
     "Curve Patch",
     "Anchor-drag a stroke, then edit an explicit control curve with live preview before "
     "committing to the mesh"},
    {BRUSH_STROKE_ROLL, "ROLL", 0, "Roll", "Roll the texture along the freehand stroke path"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_texture_slot_map_all_mode_items[] = {
    {MTEX_MAP_MODE_VIEW, "VIEW_PLANE", 0, "View Plane", ""},
    {MTEX_MAP_MODE_AREA, "AREA_PLANE", 0, "Area Plane", ""},
    {MTEX_MAP_MODE_TILED, "TILED", 0, "Tiled", ""},
    {MTEX_MAP_MODE_3D, "3D", 0, "3D", ""},
    {MTEX_MAP_MODE_RANDOM, "RANDOM", 0, "Random", ""},
    {MTEX_MAP_MODE_STENCIL, "STENCIL", 0, "Stencil", ""},
    {MTEX_MAP_MODE_ROLL, "ROLL", 0, "Roll", "Roll texture along the stroke path"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem brush_jitter_axis_items[] = {
    {BRUSH_JITTER_AXIS_BOTH, "BOTH", 0, "Both", "Jitter the stamp along both X and Y"},
    {BRUSH_JITTER_AXIS_X, "X", 0, "X", "Jitter the stamp along the X axis only"},
    {BRUSH_JITTER_AXIS_Y, "Y", 0, "Y", "Jitter the stamp along the Y axis only"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem brush_smooth_stroke_mode_items[] = {
    {BRUSH_SMOOTH_STROKE_LAG,
     "LAG",
     0,
     "Lag",
     "Steer toward the cursor with a dead-zone radius: sharp turns inside the radius are "
     "followed directly"},
    {BRUSH_SMOOTH_STROKE_CATCH_UP,
     "CATCH_UP",
     0,
     "Catch Up",
     "Always chase the cursor with a constant pull and never lag more than the radius behind "
     "(Photoshop / Substance Painter-like regular smoothing)"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem brush_random_seed_mode_items[] = {
    {BRUSH_RANDOM_SEED_PER_STROKE,
     "PER_STROKE",
     0,
     "Per Stroke",
     "One fresh random sequence per stroke (the historical behavior)"},
    {BRUSH_RANDOM_SEED_PER_STAMP,
     "PER_STAMP",
     0,
     "Per Stamp",
     "Reseed per stamp from the seed plus the stamp index, so the random pattern is "
     "reproducible across strokes"},
    {BRUSH_RANDOM_SEED_MANUAL,
     "MANUAL",
     0,
     "Manual",
     "The whole stroke uses the seed as-is, so every stroke paints the same random pattern"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_length_mode_items[] = {
    {BRUSH_CURVE_PATCH_LENGTH_DEFAULT,
     "DEFAULT",
     0,
     "Default",
     "Fit one texture tile on short curves and tile by brush radius on longer ones"},
    {BRUSH_CURVE_PATCH_LENGTH_REPEAT,
     "REPEAT",
     0,
     "Repeat",
     "Repeat the texture a fixed number of times along the curve length"},
    {BRUSH_CURVE_PATCH_LENGTH_STRETCH,
     "STRETCH",
     0,
     "Stretch",
     "Stretch a single texture tile across the whole curve length"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_end_falloff_items[] = {
    {BRUSH_CURVE_PATCH_END_HARD,
     "HARD",
     0,
     "Hard",
     "Start and end the relief abruptly at the curve's endpoints"},
    {BRUSH_CURVE_PATCH_END_SMOOTH,
     "SMOOTH",
     0,
     "Smooth",
     "Fade the relief in and out over a length at each end of the curve"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_radius_interp_items[] = {
    {BRUSH_CURVE_PATCH_RADIUS_INTERP_LINEAR,
     "LINEAR",
     0,
     "Linear",
     "Blend the width straight between control points (the historical behavior)"},
    {BRUSH_CURVE_PATCH_RADIUS_INTERP_SMOOTH,
     "SMOOTH",
     0,
     "Smooth",
     "Ease the width in and out of each control point (smoothstep)"},
    {BRUSH_CURVE_PATCH_RADIUS_INTERP_SPLINE,
     "SPLINE",
     0,
     "Spline",
     "Run a smooth monotone cubic through the control point radii"},
    {BRUSH_CURVE_PATCH_RADIUS_INTERP_EASE,
     "EASE",
     0,
     "Ease",
     "Blend the width with a gentle sinusoidal ease"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_point_shape_items[] = {
    {BRUSH_CURVE_PATCH_POINT_SQUARE,
     "SQUARE",
     0,
     "Square",
     "Terminate with a straight edge perpendicular to the curve"},
    {BRUSH_CURVE_PATCH_POINT_ROUND,
     "ROUND",
     0,
     "Round",
     "Round the two corners at the curve endpoint"},
    {BRUSH_CURVE_PATCH_POINT_TRIANGLE,
     "TRIANGLE",
     0,
     "Triangle",
     "Taper from the curve endpoint to the full ribbon width"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_stamp_mode_items[] = {
    {BRUSH_CURVE_PATCH_STAMP_RIBBON,
     "RIBBON",
     0,
     "Ribbon",
     "Project one continuous texture stretched along the whole curve"},
    {BRUSH_CURVE_PATCH_STAMP_STAMPS,
     "STAMPS",
     0,
     "Stamps",
     "Place separate randomized texture stamps spaced along the curve"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_stamp_layout_items[] = {
    {BRUSH_CURVE_PATCH_STAMP_LAYOUT_FILL,
     "FILL",
     0,
     "Fill",
     "Place stamps along the curve at every Spacing step"},
    {BRUSH_CURVE_PATCH_STAMP_LAYOUT_POINTS,
     "POINTS",
     0,
     "Points",
     "Place one stamp centered on every control point"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_stamp_projection_items[] = {
    {BRUSH_CURVE_PATCH_STAMP_PROJ_CURVE,
     "CURVE",
     0,
     "Curve-Following",
     "Sample the stamp in the curve's own space, so the texture bends along the curve"},
    {BRUSH_CURVE_PATCH_STAMP_PROJ_PLANAR,
     "PLANAR",
     0,
     "Planar",
     "Sample the stamp on a rigid frame, so the texture keeps its shape through sharp turns"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_stamp_texture_source_items[] = {
    {BRUSH_CURVE_PATCH_TEX_SINGLE,
     "SINGLE",
     0,
     "Single",
     "Stamp the brush's own texture everywhere along the curve"},
    /* Same identifier as the ribbon enum's second item on purpose: both surface the one
     * #BRUSH_CURVE_PATCH_TEX_MULTI value, so a script that copies the setting between the two
     * properties must not hit a `TypeError`. Only the UI name and description differ. */
    {BRUSH_CURVE_PATCH_TEX_MULTI,
     "MULTI",
     0,
     "List",
     "Draw each stamp's texture at random from the brush's texture list"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_brush_curve_patch_ribbon_texture_source_items[] = {
    {BRUSH_CURVE_PATCH_TEX_SINGLE,
     "SINGLE",
     0,
     "Single",
     "Stretch the brush's own texture along the whole curve"},
    /* "MULTI" here too -- see the note on the stamp enum above. */
    {BRUSH_CURVE_PATCH_TEX_MULTI,
     "MULTI",
     0,
     "Start/Middle/End",
     "Use separate textures for the curve's start and end, repeating the middle one between them"},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_curve_preset_items[] = {
    {BRUSH_CURVE_CUSTOM, "CUSTOM", ICON_RNDCURVE, "Custom", ""},
    {BRUSH_CURVE_SMOOTH, "SMOOTH", ICON_SMOOTHCURVE, "Smooth", ""},
    {BRUSH_CURVE_SMOOTHER, "SMOOTHER", ICON_SMOOTHCURVE, "Smoother", ""},
    {BRUSH_CURVE_SPHERE, "SPHERE", ICON_SPHERECURVE, "Sphere", ""},
    {BRUSH_CURVE_ROOT, "ROOT", ICON_ROOTCURVE, "Root", ""},
    {BRUSH_CURVE_SHARP, "SHARP", ICON_SHARPCURVE, "Sharp", ""},
    {BRUSH_CURVE_LIN, "LIN", ICON_LINCURVE, "Linear", ""},
    {BRUSH_CURVE_POW4, "POW4", ICON_SHARPCURVE, "Sharper", ""},
    {BRUSH_CURVE_INVSQUARE, "INVSQUARE", ICON_INVERSESQUARECURVE, "Inverse Square", ""},
    {BRUSH_CURVE_CONSTANT, "CONSTANT", ICON_NOCURVE, "Constant", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

/* NOTE: we don't actually turn these into a single enum bit-mask property,
 * instead we construct individual boolean properties. */
const EnumPropertyItem rna_enum_shared_automasking_flag_items[] = {
    {BRUSH_AUTOMASKING_TOPOLOGY,
     "use_automasking_topology",
     0,
     "Topology",
     "Affect only vertices connected to the active vertex under the brush"},
    {BRUSH_AUTOMASKING_FACE_SETS,
     "use_automasking_face_sets",
     0,
     "Face Sets",
     "Affect only vertices that share face sets with the active vertex"},
    {BRUSH_AUTOMASKING_BOUNDARY_EDGES,
     "use_automasking_boundary_edges",
     0,
     "Mesh Boundary Auto-Masking",
     "Do not affect non manifold boundary edges"},
    {BRUSH_AUTOMASKING_BOUNDARY_FACE_SETS,
     "use_automasking_boundary_face_sets",
     0,
     "Face Sets Boundary Automasking",
     "Do not affect vertices that belong to a face set boundary"},
    {BRUSH_AUTOMASKING_CAVITY_NORMAL,
     "use_automasking_cavity",
     0,
     "Cavity Mask",
     "Do not affect vertices on peaks, based on the surface curvature"},
    {BRUSH_AUTOMASKING_CAVITY_INVERTED,
     "use_automasking_cavity_inverted",
     0,
     "Inverted Cavity Mask",
     "Do not affect vertices within crevices, based on the surface curvature"},
    {BRUSH_AUTOMASKING_CAVITY_USE_CURVE,
     "use_automasking_custom_cavity_curve",
     0,
     "Custom Cavity Curve",
     "Use custom curve"},
    {BRUSH_AUTOMASKING_BRUSH_NORMAL,
     "use_automasking_start_normal",
     0,
     "Area Normal",
     "Affect only vertices with a similar normal to where the stroke starts"},
    {BRUSH_AUTOMASKING_VIEW_NORMAL,
     "use_automasking_view_normal",
     0,
     "View Normal",
     "Affect only vertices with a normal that faces the viewer"},
    {BRUSH_AUTOMASKING_VIEW_OCCLUSION,
     "use_automasking_view_occlusion",
     0,
     "Occlusion",
     "Only affect vertices that are not occluded by other faces (slower performance)"},
    {0, nullptr, 0, nullptr, nullptr}};

static const EnumPropertyItem rna_enum_brush_clone_stamp_mesh_apply_mode_items[] = {
    {CLONE_STAMP_MESH_APPLY_IMPRINT,
     "IMPRINT",
     0,
     "Imprint",
     "Converge the surface onto the stamped source form"},
    {CLONE_STAMP_MESH_APPLY_ADDITIVE,
     "ADDITIVE",
     0,
     "Additive",
     "Build the source form up on top of the current surface, like an alpha brush"},
    {0, nullptr, 0, nullptr, nullptr}};

static const EnumPropertyItem rna_enum_brush_clone_stamp_mesh_missing_source_items[] = {
    {CLONE_STAMP_MESH_MISSING_IGNORE, "IGNORE", 0, "Ignore", "Leave unsampled vertices alone"},
    {CLONE_STAMP_MESH_MISSING_FILL_PLANE,
     "FILL_PLANE",
     0,
     "Fill Plane",
     "Treat a missing sample as source height zero, pulling the region onto the stamp plane "
     "in Imprint mode"},
    {0, nullptr, 0, nullptr, nullptr}};

const EnumPropertyItem rna_enum_brush_sculpt_brush_type_items[] = {
    {SCULPT_BRUSH_TYPE_DRAW, "DRAW", 0, "Draw", ""},
    {SCULPT_BRUSH_TYPE_DRAW_SHARP, "DRAW_SHARP", 0, "Draw Sharp", ""},
    {SCULPT_BRUSH_TYPE_CLAY, "CLAY", 0, "Clay", ""},
    {SCULPT_BRUSH_TYPE_CLAY_STRIPS, "CLAY_STRIPS", 0, "Clay Strips", ""},
    {SCULPT_BRUSH_TYPE_CLAY_THUMB, "CLAY_THUMB", 0, "Clay Thumb", ""},
    {SCULPT_BRUSH_TYPE_LAYER, "LAYER", 0, "Layer", ""},
    {SCULPT_BRUSH_TYPE_INFLATE, "INFLATE", 0, "Inflate", ""},
    {SCULPT_BRUSH_TYPE_BLOB, "BLOB", 0, "Blob", ""},
    {SCULPT_BRUSH_TYPE_CREASE, "CREASE", 0, "Crease", ""},
    RNA_ENUM_ITEM_SEPR,
    {SCULPT_BRUSH_TYPE_SMOOTH, "SMOOTH", 0, "Smooth", ""},
    {SCULPT_BRUSH_TYPE_PLANE, "PLANE", 0, "Plane", ""},
    {SCULPT_BRUSH_TYPE_MULTIPLANE_SCRAPE, "MULTIPLANE_SCRAPE", 0, "Multi-plane Scrape", ""},
    {SCULPT_BRUSH_TYPE_PINCH, "PINCH", 0, "Pinch", ""},
    RNA_ENUM_ITEM_SEPR,
    {SCULPT_BRUSH_TYPE_GRAB, "GRAB", 0, "Grab", ""},
    {SCULPT_BRUSH_TYPE_ELASTIC_DEFORM, "ELASTIC_DEFORM", 0, "Elastic Deform", ""},
    {SCULPT_BRUSH_TYPE_SNAKE_HOOK, "SNAKE_HOOK", 0, "Snake Hook", ""},
    {SCULPT_BRUSH_TYPE_THUMB, "THUMB", 0, "Thumb", ""},
    {SCULPT_BRUSH_TYPE_POSE, "POSE", 0, "Pose", ""},
    {SCULPT_BRUSH_TYPE_NUDGE, "NUDGE", 0, "Nudge", ""},
    {SCULPT_BRUSH_TYPE_ROTATE, "ROTATE", 0, "Rotate", ""},
    {SCULPT_BRUSH_TYPE_SLIDE_RELAX, "TOPOLOGY", 0, "Slide Relax", ""},
    {SCULPT_BRUSH_TYPE_BOUNDARY, "BOUNDARY", 0, "Boundary", ""},
    {SCULPT_BRUSH_TYPE_SCENE_PROJECT, "SCENE_PROJECT", 0, "Scene Project", ""},
    RNA_ENUM_ITEM_SEPR,
    {SCULPT_BRUSH_TYPE_CLOTH, "CLOTH", 0, "Cloth", ""},
    {SCULPT_BRUSH_TYPE_SIMPLIFY, "SIMPLIFY", 0, "Simplify", ""},
    {SCULPT_BRUSH_TYPE_MASK, "MASK", 0, "Mask", ""},
    {SCULPT_BRUSH_TYPE_DRAW_FACE_SETS, "DRAW_FACE_SETS", 0, "Draw Face Sets", ""},
    {SCULPT_BRUSH_TYPE_DISPLACEMENT_ERASER,
     "DISPLACEMENT_ERASER",
     0,
     "Multires Displacement Eraser",
     ""},
    {SCULPT_BRUSH_TYPE_LAYER_ERASER,
     "LAYER_ERASER",
     0,
     "Erase Sculpt Layer",
     "Reduce the active sculpt layer's own contribution under the brush, on Mesh or Multires"},
    {SCULPT_BRUSH_TYPE_DISPLACEMENT_SMEAR,
     "DISPLACEMENT_SMEAR",
     0,
     "Multires Displacement Smear",
     ""},
    {SCULPT_BRUSH_TYPE_PAINT, "PAINT", 0, "Paint", ""},
    {SCULPT_BRUSH_TYPE_SMEAR, "SMEAR", 0, "Smear", ""},
    {SCULPT_BRUSH_TYPE_BLUR, "BLUR", 0, "Blur", ""},
    {SCULPT_BRUSH_TYPE_TEXTURE_FILL, "TEXTURE_FILL", 0, "Texture Fill", ""},
    {SCULPT_BRUSH_TYPE_ERASE, "ERASE", 0, "Erase", ""},
    {SCULPT_BRUSH_TYPE_CLONE,
     "CLONE",
     0,
     "Clone Stamp",
     "Copy every visible material channel from a source point on the mesh"},
    {SCULPT_BRUSH_TYPE_CLONE_MESH,
     "CLONE_MESH",
     0,
     "Clone Stamp Mesh",
     "Stamp the surface form of a source object onto the mesh under the brush, with symmetry "
     "and an absolute or brush-relative source"},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_vertex_brush_type_items[] = {
    {VPAINT_BRUSH_TYPE_DRAW, "DRAW", 0, "Draw", ""},
    {VPAINT_BRUSH_TYPE_BLUR, "BLUR", 0, "Blur", ""},
    {VPAINT_BRUSH_TYPE_AVERAGE, "AVERAGE", 0, "Average", ""},
    {VPAINT_BRUSH_TYPE_SMEAR, "SMEAR", 0, "Smear", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_weight_brush_type_items[] = {
    {WPAINT_BRUSH_TYPE_DRAW, "DRAW", 0, "Draw", ""},
    {WPAINT_BRUSH_TYPE_BLUR, "BLUR", 0, "Blur", ""},
    {WPAINT_BRUSH_TYPE_AVERAGE, "AVERAGE", 0, "Average", ""},
    {WPAINT_BRUSH_TYPE_SMEAR, "SMEAR", 0, "Smear", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_image_brush_type_items[] = {
    {IMAGE_PAINT_BRUSH_TYPE_DRAW, "DRAW", 0, "Draw", ""},
    {IMAGE_PAINT_BRUSH_TYPE_SOFTEN, "SOFTEN", 0, "Soften", ""},
    {IMAGE_PAINT_BRUSH_TYPE_SMEAR, "SMEAR", 0, "Smear", ""},
    {IMAGE_PAINT_BRUSH_TYPE_CLONE, "CLONE", 0, "Clone", ""},
    {IMAGE_PAINT_BRUSH_TYPE_FILL, "FILL", 0, "Fill", ""},
    {IMAGE_PAINT_BRUSH_TYPE_MASK, "MASK", 0, "Mask", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_gpencil_types_items[] = {
    {GPAINT_BRUSH_TYPE_DRAW,
     "DRAW",
     ICON_STROKE,
     "Draw",
     "The brush is of type used for drawing strokes"},
    {GPAINT_BRUSH_TYPE_FILL,
     "FILL",
     ICON_COLOR,
     "Fill",
     "The brush is of type used for filling areas"},
    {GPAINT_BRUSH_TYPE_ERASE,
     "ERASE",
     ICON_PANEL_CLOSE,
     "Erase",
     "The brush is used for erasing strokes"},
    {GPAINT_BRUSH_TYPE_TINT, "TINT", 0, "Tint", "The brush is of type used for tinting strokes"},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_gpencil_vertex_types_items[] = {
    {GPVERTEX_BRUSH_TYPE_DRAW, "DRAW", 0, "Draw", "Paint a color on stroke points"},
    {GPVERTEX_BRUSH_TYPE_BLUR,
     "BLUR",
     0,
     "Blur",
     "Smooth out the colors of adjacent stroke points"},
    {GPVERTEX_BRUSH_TYPE_AVERAGE,
     "AVERAGE",
     0,
     "Average",
     "Smooth out colors with the average color under the brush"},
    {GPVERTEX_BRUSH_TYPE_SMEAR,
     "SMEAR",
     0,
     "Smear",
     "Smudge colors by grabbing and dragging them"},
    {GPVERTEX_BRUSH_TYPE_REPLACE,
     "REPLACE",
     0,
     "Replace",
     "Replace the color of stroke points that already have a color applied"},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_gpencil_sculpt_types_items[] = {
    {GPSCULPT_BRUSH_TYPE_SMOOTH, "SMOOTH", 0, "Smooth", "Smooth stroke points"},
    {GPSCULPT_BRUSH_TYPE_THICKNESS, "THICKNESS", 0, "Thickness", "Adjust thickness of strokes"},
    {GPSCULPT_BRUSH_TYPE_STRENGTH, "STRENGTH", 0, "Strength", "Adjust color strength of strokes"},
    {GPSCULPT_BRUSH_TYPE_RANDOMIZE,
     "RANDOMIZE",
     0,
     "Randomize",
     "Introduce jitter/randomness into strokes"},
    {GPSCULPT_BRUSH_TYPE_GRAB,
     "GRAB",
     0,
     "Grab",
     "Translate the set of points initially within the brush circle"},
    {GPSCULPT_BRUSH_TYPE_PUSH,
     "PUSH",
     0,
     "Push",
     "Move points out of the way, as if combing them"},
    {GPSCULPT_BRUSH_TYPE_TWIST,
     "TWIST",
     0,
     "Twist",
     "Rotate points around the midpoint of the brush"},
    {GPSCULPT_BRUSH_TYPE_PINCH,
     "PINCH",
     0,
     "Pinch",
     "Pull points towards the midpoint of the brush"},
    {GPSCULPT_BRUSH_TYPE_CLONE,
     "CLONE",
     0,
     "Clone",
     "Paste copies of the strokes stored on the internal clipboard"},
    {0, nullptr, 0, nullptr, nullptr}};

const EnumPropertyItem rna_enum_brush_gpencil_weight_types_items[] = {
    {GPWEIGHT_BRUSH_TYPE_DRAW, "WEIGHT", 0, "Weight", "Paint weight in active vertex group"},
    {GPWEIGHT_BRUSH_TYPE_BLUR, "BLUR", 0, "Blur", "Blur weight in active vertex group"},
    {GPWEIGHT_BRUSH_TYPE_AVERAGE,
     "AVERAGE",
     0,
     "Average",
     "Average weight in active vertex group"},
    {GPWEIGHT_BRUSH_TYPE_SMEAR, "SMEAR", 0, "Smear", "Smear weight in active vertex group"},
    {0, nullptr, 0, nullptr, nullptr},
};

const EnumPropertyItem rna_enum_brush_curves_sculpt_brush_type_items[] = {
    {CURVES_SCULPT_BRUSH_TYPE_SELECTION_PAINT, "SELECTION_PAINT", 0, "Paint Selection", ""},
    RNA_ENUM_ITEM_SEPR,
    {CURVES_SCULPT_BRUSH_TYPE_ADD, "ADD", 0, "Add", ""},
    {CURVES_SCULPT_BRUSH_TYPE_DELETE, "DELETE", 0, "Delete", ""},
    {CURVES_SCULPT_BRUSH_TYPE_DENSITY, "DENSITY", 0, "Density", ""},
    RNA_ENUM_ITEM_SEPR,
    {CURVES_SCULPT_BRUSH_TYPE_COMB, "COMB", 0, "Comb", ""},
    {CURVES_SCULPT_BRUSH_TYPE_SNAKE_HOOK, "SNAKE_HOOK", 0, "Snake Hook", ""},
    {CURVES_SCULPT_BRUSH_TYPE_GROW_SHRINK, "GROW_SHRINK", 0, "Grow / Shrink", ""},
    {CURVES_SCULPT_BRUSH_TYPE_PINCH, "PINCH", 0, "Pinch", ""},
    {CURVES_SCULPT_BRUSH_TYPE_PUFF, "PUFF", 0, "Puff", ""},
    {CURVES_SCULPT_BRUSH_TYPE_SMOOTH, "SMOOTH", 0, "Smooth", ""},
    {CURVES_SCULPT_BRUSH_TYPE_SLIDE, "SLIDE", 0, "Slide", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

#ifndef RNA_RUNTIME
static EnumPropertyItem rna_enum_gpencil_brush_eraser_modes_items[] = {
    {GP_BRUSH_ERASER_SOFT,
     "SOFT",
     0,
     "Dissolve",
     "Erase strokes, fading their points strength and thickness"},
    {GP_BRUSH_ERASER_HARD, "HARD", 0, "Point", "Erase stroke points"},
    {GP_BRUSH_ERASER_STROKE, "STROKE", 0, "Stroke", "Erase entire strokes"},
    {0, nullptr, 0, nullptr, nullptr},
};

static EnumPropertyItem rna_enum_gpencil_fill_draw_modes_items[] = {
    {GP_FILL_DMODE_BOTH,
     "BOTH",
     0,
     "All",
     "Use both visible strokes and edit lines as fill boundary limits"},
    {GP_FILL_DMODE_STROKE, "STROKE", 0, "Strokes", "Use visible strokes as fill boundary limits"},
    {GP_FILL_DMODE_CONTROL, "CONTROL", 0, "Edit Lines", "Use edit lines as fill boundary limits"},
    {0, nullptr, 0, nullptr, nullptr}};

static EnumPropertyItem rna_enum_gpencil_fill_extend_modes_items[] = {
    {GP_FILL_EMODE_EXTEND, "EXTEND", 0, "Extend", "Extend strokes in straight lines"},
    {GP_FILL_EMODE_RADIUS, "RADIUS", 0, "Radius", "Connect endpoints that are close together"},
    {0, nullptr, 0, nullptr, nullptr}};

static EnumPropertyItem rna_enum_gpencil_fill_layers_modes_items[] = {
    {GP_FILL_GPLMODE_VISIBLE, "VISIBLE", 0, "Visible", "Visible layers"},
    {GP_FILL_GPLMODE_ACTIVE, "ACTIVE", 0, "Active", "Only active layer"},
    {GP_FILL_GPLMODE_ABOVE, "ABOVE", 0, "Layer Above", "Layer above active"},
    {GP_FILL_GPLMODE_BELOW, "BELOW", 0, "Layer Below", "Layer below active"},
    {GP_FILL_GPLMODE_ALL_ABOVE, "ALL_ABOVE", 0, "All Above", "All layers above active"},
    {GP_FILL_GPLMODE_ALL_BELOW, "ALL_BELOW", 0, "All Below", "All layers below active"},
    {0, nullptr, 0, nullptr, nullptr}};

static EnumPropertyItem rna_enum_gpencil_fill_direction_items[] = {
    {0, "NORMAL", ICON_ADD, "Normal", "Fill internal area"},
    {BRUSH_DIR_IN, "INVERT", ICON_REMOVE, "Inverted", "Fill inverted area"},
    {0, nullptr, 0, nullptr, nullptr},
};

static EnumPropertyItem rna_enum_gpencil_fill_solver_items[] = {
    {GP_FILL_SOLVER_DELAUNAY, "DELAUNAY", 0, "Delaunay", "Use the exact geometry to create fills"},
    {GP_FILL_SOLVER_PIXEL, "PIXEL", 0, "Pixel", "Use pixel based flooding to create fills"},
    {0, nullptr, 0, nullptr, nullptr}};

static EnumPropertyItem rna_enum_gpencil_brush_modes_items[] = {
    {GP_BRUSH_MODE_ACTIVE, "ACTIVE", 0, "Active", "Use current mode"},
    {GP_BRUSH_MODE_MATERIAL, "MATERIAL", 0, "Material", "Use always material mode"},
    {GP_BRUSH_MODE_VERTEXCOLOR, "VERTEXCOLOR", 0, "Vertex Color", "Use always Vertex Color mode"},
    {0, nullptr, 0, nullptr, nullptr}};

#endif

}  // namespace blender
#ifdef RNA_RUNTIME

#  include "DNA_material_types.h"

#  include "RNA_access.hh"

#  include "DNA_image_types.h"

#  include "BKE_brush.hh"
#  include "BKE_colorband.hh"
#  include "BKE_context.hh"
#  include "BKE_global.hh"
#  include "BKE_gpencil_legacy.h"
#  include "BKE_icons.hh"
#  include "BKE_layer.hh"
#  include "BKE_lib_id.hh"
#  include "BKE_library.hh"
#  include "BKE_material.hh"
#  include "BKE_paint.hh"
#  include "BKE_paint_types.hh"
#  include "BKE_preview_image.hh"
#  include "BKE_report.hh"
#  include "BKE_image.hh"
#  include "BKE_texture.h"

#  include "BLI_math_vector_types.hh"

#  include <optional>

#  include "DEG_depsgraph.hh"

#  include "ED_brush_layer_source.hh"
#  include "ED_material_bake.hh"

#  include "IMB_colormanagement.hh"

#  include "WM_api.hh"

namespace blender {

static bool rna_TextureCapabilities_has_random_texture_angle_get(PointerRNA *ptr)
{
  MTex *mtex = static_cast<MTex *>(ptr->data);
  return ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_VIEW, MTEX_MAP_MODE_AREA, MTEX_MAP_MODE_RANDOM);
}

static bool rna_TextureCapabilities_has_texture_angle_get(PointerRNA *ptr)
{
  MTex *mtex = static_cast<MTex *>(ptr->data);
  return mtex->brush_map_mode != MTEX_MAP_MODE_3D;
}

static bool rna_TextureCapabilities_has_texture_angle_source_get(PointerRNA *ptr)
{
  MTex *mtex = static_cast<MTex *>(ptr->data);
  return ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_VIEW, MTEX_MAP_MODE_AREA, MTEX_MAP_MODE_RANDOM);
}

/**
 * Ctrl+F writes #Brush.texture_slot.angle (#MTex.rot on #Brush.mtex). PBR Paint stores Angle in
 * Image Transform Settings (#BrushMaterialPaint.shared_source_mapping.rot). Redirect the primary
 * slot so the operator and the panel stay on the same field. Mask and the shared slot itself keep
 * their own #rot.
 */
static float *rna_BrushTextureSlot_pbr_shared_angle(PointerRNA *ptr)
{
  ID *id = ptr->owner_id;
  if (id == nullptr || GS(id->name) != ID_BR) {
    return nullptr;
  }
  Brush *br = reinterpret_cast<Brush *>(id);
  const MTex *mtex = static_cast<const MTex *>(ptr->data);
  if (br->material_paint == nullptr || mtex != &br->mtex) {
    return nullptr;
  }
  return &br->material_paint->shared_source_mapping.rot;
}

static float rna_BrushTextureSlot_angle_get(PointerRNA *ptr)
{
  if (float *rot = rna_BrushTextureSlot_pbr_shared_angle(ptr)) {
    return *rot;
  }
  return static_cast<const MTex *>(ptr->data)->rot;
}

static void rna_BrushTextureSlot_angle_set(PointerRNA *ptr, float value)
{
  if (float *rot = rna_BrushTextureSlot_pbr_shared_angle(ptr)) {
    *rot = value;
    return;
  }
  static_cast<MTex *>(ptr->data)->rot = value;
}

static bool rna_BrushCapabilities_has_overlay_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  /* Keep this list in sync with the map modes actually drawn by the paint cursor overlay
   * (see `paint_draw_tex_overlay` for the 2D path and `paint_draw_tex_overlay_3d` for the 3D
   * path). Modes without a drawing implementation must not advertise an overlay, otherwise the
   * UI exposes a toggle that does nothing. */
  return ELEM(br->mtex.brush_map_mode,
              MTEX_MAP_MODE_VIEW,
              MTEX_MAP_MODE_TILED,
              MTEX_MAP_MODE_AREA,
              MTEX_MAP_MODE_STENCIL);
}

static bool rna_BrushCapabilities_has_random_texture_angle_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return !(br->stroke_method == BRUSH_STROKE_ANCHORED);
}

static bool rna_BrushCapabilities_has_smooth_stroke_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return (!(ELEM(br->stroke_method,
                 BRUSH_STROKE_ANCHORED,
                 BRUSH_STROKE_DRAG_DOT,
                 BRUSH_STROKE_LINE,
                 BRUSH_STROKE_CURVE)));
}

static bool rna_BrushCapabilities_has_spacing_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return (!(br->stroke_method == BRUSH_STROKE_ANCHORED));
}

static bool rna_BrushCapabilitiesSculpt_has_accumulate_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_accumulate(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_topology_rake_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_topology_rake(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_auto_smooth_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_auto_smooth(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_hardness_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_hardness(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_height_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_height(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_plane_height_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_plane_height(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_plane_depth_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_plane_depth(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_jitter_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_jitter(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_normal_weight_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_normal_weight(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_rake_factor_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_rake_factor(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_persistence_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_persistence(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_pinch_factor_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_pinch_factor(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_plane_offset_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_plane_offset(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_random_texture_angle_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_random_texture_angle(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_sculpt_plane_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_sculpt_plane(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_color_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_color(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_secondary_color_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_secondary_cursor_color(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_face_set_texture_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_face_set_texture(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_smooth_stroke_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_smooth_stroke(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_space_attenuation_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_space_attenuation(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_strength_pressure_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_strength_pressure(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_size_pressure_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_size_pressure(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_auto_smooth_pressure_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_auto_smooth_pressure(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_normal_radius_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_normal_radius(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_hardness_pressure_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_hardness_pressure(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_direction_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_inverted_direction(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_gravity_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_gravity(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_tilt_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_tilt(*br);
}

static bool rna_BrushCapabilitiesSculpt_has_dyntopo_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return bke::brush::supports_dyntopo(*br);
}

static bool rna_BrushCapabilitiesImagePaint_has_accumulate_get(PointerRNA *ptr)
{
  /* only support for draw brush */
  Brush *br = static_cast<Brush *>(ptr->data);

  return (ELEM(br->stroke_method,
               BRUSH_STROKE_AIRBRUSH,
               BRUSH_STROKE_DRAG_DOT,
               BRUSH_STROKE_ANCHORED) ||
          (br->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_SOFTEN) ||
          (br->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_SMEAR) ||
          (br->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_FILL) ||
          (br->mtex.tex && !ELEM(br->mtex.brush_map_mode,
                                 MTEX_MAP_MODE_TILED,
                                 MTEX_MAP_MODE_STENCIL,
                                 MTEX_MAP_MODE_3D))) ?
             false :
             true;
}

static bool rna_BrushCapabilitiesImagePaint_has_radius_get(PointerRNA *ptr)
{
  /* only support for draw brush */
  Brush *br = static_cast<Brush *>(ptr->data);

  return (br->image_brush_type != IMAGE_PAINT_BRUSH_TYPE_FILL);
}

static bool rna_BrushCapabilitiesImagePaint_has_space_attenuation_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return (ELEM(br->stroke_method, BRUSH_STROKE_SPACE, BRUSH_STROKE_LINE, BRUSH_STROKE_CURVE)) &&
         br->image_brush_type != IMAGE_PAINT_BRUSH_TYPE_FILL;
}

static bool rna_BrushCapabilitiesImagePaint_has_color_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  /* The shared material Erase brush is a Draw brush by type but paints no color. */
  if (BKE_brush_is_material_erase(*br)) {
    return false;
  }
  return ELEM(br->image_brush_type, IMAGE_PAINT_BRUSH_TYPE_DRAW, IMAGE_PAINT_BRUSH_TYPE_FILL);
}

static bool rna_BrushCapabilitiesVertexPaint_has_color_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return ELEM(br->vertex_brush_type, VPAINT_BRUSH_TYPE_DRAW);
}

static bool rna_BrushCapabilitiesWeightPaint_has_weight_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return ELEM(br->weight_brush_type, WPAINT_BRUSH_TYPE_DRAW);
}

static PointerRNA rna_Sculpt_brush_capabilities_get(PointerRNA *ptr)
{
  BLI_assert(ptr->owner_id == ptr->data);
  return RNA_pointer_create_with_parent(*ptr, RNA_BrushCapabilitiesSculpt, ptr->data);
}

static PointerRNA rna_Imapaint_brush_capabilities_get(PointerRNA *ptr)
{
  BLI_assert(ptr->owner_id == ptr->data);
  return RNA_pointer_create_with_parent(*ptr, RNA_BrushCapabilitiesImagePaint, ptr->data);
}

static PointerRNA rna_Vertexpaint_brush_capabilities_get(PointerRNA *ptr)
{
  BLI_assert(ptr->owner_id == ptr->data);
  return RNA_pointer_create_with_parent(*ptr, RNA_BrushCapabilitiesVertexPaint, ptr->data);
}

static PointerRNA rna_Weightpaint_brush_capabilities_get(PointerRNA *ptr)
{
  BLI_assert(ptr->owner_id == ptr->data);
  return RNA_pointer_create_with_parent(*ptr, RNA_BrushCapabilitiesWeightPaint, ptr->data);
}

static PointerRNA rna_Brush_capabilities_get(PointerRNA *ptr)
{
  BLI_assert(ptr->owner_id == ptr->data);
  return RNA_pointer_create_with_parent(*ptr, RNA_BrushCapabilities, ptr->data);
}

static bool rna_Brush_is_curve_patch_snapshot_get(PointerRNA *ptr)
{
  return BKE_paint_layers_is_curve_patch_snapshot(*static_cast<const Brush *>(ptr->data));
}

static void rna_Brush_curve_patch_source_name_get(PointerRNA *ptr, char *value)
{
  const char *name = BKE_paint_layers_curve_patch_snapshot_source_name(
      *static_cast<const Brush *>(ptr->data));
  BLI_strncpy(value, name, strlen(name) + 1);
}

static int rna_Brush_curve_patch_source_name_length(PointerRNA *ptr)
{
  return int(strlen(BKE_paint_layers_curve_patch_snapshot_source_name(
      *static_cast<const Brush *>(ptr->data))));
}

static void rna_Brush_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
  // WM_main_add_notifier(NC_SPACE | ND_SPACE_VIEW3D, nullptr);
}

/** Enable the 2D Flow at full Flow when the brush carries the DNA default 0: enabling the option
 * on such a brush would otherwise paint nothing until the user finds the Flow slider. */
static void rna_Brush_use_flow_2d_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  if ((br->paint_flags & BRUSH_PAINT_USE_FLOW_2D) && br->flow <= 0.0f) {
    br->flow = 1.0f;
  }
  rna_Brush_update(bmain, scene, ptr);
}

/** The wireframe is drawn by the viewport overlays, so the spaces need a redraw too. */
static void rna_Brush_fill_show_wire_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  rna_Brush_update(bmain, scene, ptr);
  WM_main_add_notifier(NC_SPACE | ND_SPACE_VIEW3D, nullptr);
  WM_main_add_notifier(NC_SPACE | ND_SPACE_IMAGE, nullptr);
}

/**
 * Shared `update` callback for #Brush.sculpt_brush_type and #Brush.cloth_deform_type: both feed
 * #Brush.drag_kind's classification (see #BKE_brush_drag_kind_update), so a write to either must
 * keep it in sync.
 */
static void rna_Brush_drag_kind_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  BKE_brush_drag_kind_update(br);
  rna_Brush_update(bmain, scene, ptr);
}

/** \name Face Sets-from-texture toggles
 *
 * #Brush.texture_data_mode is the effective mode (NONE / alpha / color); all 59 C++ reads stay on
 * it. The booleans below are convenience accessors over it plus #Brush.face_sets_texture_mode,
 * which remembers the last explicitly picked sub-mode across on/off toggles. They share one
 * entry point (#BKE_brush_face_sets_texture_mode_set) with the open-assign operators.
 * \{ */

static bool rna_Brush_use_face_sets_from_texture_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return br->texture_data_mode != BRUSH_TEXTURE_DATA_MODE_NONE;
}

static void rna_Brush_use_face_sets_from_texture_set(PointerRNA *ptr, const bool value)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  if (value) {
    BKE_brush_face_sets_texture_mode_set(*br, eBrushTextureDataMode(br->face_sets_texture_mode));
  }
  else if (br->texture_data_mode != BRUSH_TEXTURE_DATA_MODE_NONE) {
    /* Only the effective mode is cleared; the sub-mode choice survives for the next enable. */
    br->texture_data_mode = BRUSH_TEXTURE_DATA_MODE_NONE;
  }
}

static bool rna_Brush_face_set_texture_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return br->texture_data_mode == BRUSH_TEXTURE_DATA_MODE_FACE_SETS_FROM_TEXTURE;
}

static void rna_Brush_face_set_texture_set(PointerRNA *ptr, const bool value)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  if (value) {
    BKE_brush_face_sets_texture_mode_set(*br, BRUSH_TEXTURE_DATA_MODE_FACE_SETS_FROM_TEXTURE);
  }
  else if (br->texture_data_mode == BRUSH_TEXTURE_DATA_MODE_FACE_SETS_FROM_TEXTURE) {
    br->texture_data_mode = BRUSH_TEXTURE_DATA_MODE_NONE;
  }
}

static bool rna_Brush_face_set_color_texture_get(PointerRNA *ptr)
{
  const Brush *br = static_cast<const Brush *>(ptr->data);
  return br->texture_data_mode == BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE;
}

static void rna_Brush_face_set_color_texture_set(PointerRNA *ptr, const bool value)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  if (value) {
    BKE_brush_face_sets_texture_mode_set(*br, BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE);
  }
  else if (br->texture_data_mode == BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE) {
    /* Unchecking must leave both sub-toggles off: falling back to the alpha mode here would
     * silently re-select a mode the user did not ask for. */
    br->texture_data_mode = BRUSH_TEXTURE_DATA_MODE_NONE;
  }
}

/** \} */

static void rna_Brush_color_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  rna_Brush_update(bmain, scene, ptr);
  BKE_brush_color_sync_legacy(br);

  /* Sync Base Color channel from brush primary Color when Sync with Brush is on. There is no
   * Paint here, so the brush color is used directly; unified color edits arrive through
   * #rna_UnifiedPaintSettings_color_update instead, which does have one. */
  BKE_brush_material_paint_base_color_sync_to_channel(nullptr, br);
}

static void rna_Brush_face_set_color_get(PointerRNA *ptr, float *values)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  copy_v3_v3(values, br->face_set_color);
}

static void rna_Brush_face_set_color_set(PointerRNA *ptr, const float *values)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  if (compare_v3v3(br->face_set_color, values, FLT_EPSILON)) {
    return;
  }
  /* Only invalidate the cached sample when the color actually changes. */
  br->face_set_sample_id = -1;
  copy_v3_v3(br->face_set_color, values);
}

static bool rna_Brush_use_write_color_attribute_get(PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  return br->write_vcol != 0;
}

static void rna_Brush_use_write_color_attribute_set(PointerRNA *ptr, bool value)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  const bool was_enabled = br->write_vcol != 0;
  br->write_vcol = value;
  if (value && !was_enabled) {
    br->vcol_channel = BRUSH_VCOL_CHANNEL_RGB;
  }
}

static void rna_Brush_material_update(bContext * /*C*/, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  BKE_brush_tag_unsaved_changes(br);
  /* number of material users changed */
  WM_main_add_notifier(NC_SPACE | ND_SPACE_PROPERTIES, nullptr);
}

static void rna_Brush_main_tex_update(bContext *C, PointerRNA *ptr)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  Brush *br = static_cast<Brush *>(ptr->data);
  BKE_paint_invalidate_overlay_tex(*bmain, scene, view_layer, br->mtex.tex);
  rna_Brush_update(bmain, scene, ptr);
}

static void rna_Brush_secondary_tex_update(bContext *C, PointerRNA *ptr)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  Brush *br = static_cast<Brush *>(ptr->data);
  BKE_paint_invalidate_overlay_tex(*bmain, scene, view_layer, br->mask_mtex.tex);
  rna_Brush_update(bmain, scene, ptr);
}

static void rna_Brush_face_set_color_tex_update(bContext *C, PointerRNA *ptr)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  Brush *br = static_cast<Brush *>(ptr->data);
  BKE_paint_invalidate_overlay_tex(*bmain, scene, view_layer, br->face_set_color_mtex.tex);
  rna_Brush_update(bmain, scene, ptr);
}

static void rna_Brush_size_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  BKE_paint_invalidate_overlay_all();
  rna_Brush_update(bmain, scene, ptr);
}

/** The Mask slot is baked into the cursor overlay, so changing its invert has to rebuild it. */
static void rna_Brush_mask_texture_invert_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  BKE_paint_invalidate_overlay_all();
  rna_Brush_update(bmain, scene, ptr);
}

static void rna_Brush_stroke_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  /* #Brush.stroke_method feeds #Brush.drag_kind's classification for Smear (anchored-stroke
   * grab-like behavior); see #BKE_brush_drag_kind_update. */
  BKE_brush_drag_kind_update(static_cast<Brush *>(ptr->data));
  WM_main_add_notifier(NC_SCENE | ND_TOOLSETTINGS, scene);
  rna_Brush_update(bmain, scene, ptr);
}

static void rna_Brush_use_locked_size_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);

  /* Only invalidate overlay when use_locked_size changes - don't modify brush properties */
  BKE_paint_invalidate_overlay_all();

  /* Minimal notification without side effects */
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

/**
 * Remembers whether the active brush's texture overlay is on (and at what alpha) for the
 * current paint mode's session, so #BKE_paint_brush_set can reapply it to whichever brush
 * becomes active next.
 */
static void rna_Brush_texture_overlay_session_update(bContext *C, PointerRNA *ptr)
{
  Brush *br = static_cast<Brush *>(ptr->data);
  Paint *paint = BKE_paint_get_active_from_context(C);
  if (paint && paint->runtime) {
    paint->runtime->session_use_texture_overlay = (br->overlay_flags & BRUSH_OVERLAY_PRIMARY) != 0;
    paint->runtime->session_texture_overlay_alpha = br->texture_overlay_alpha;
  }

  rna_Brush_update(CTX_data_main(C), CTX_data_scene(C), ptr);
}

static void rna_TextureSlot_brush_angle_update(bContext *C, PointerRNA *ptr)
{
  const Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  MTex *mtex = static_cast<MTex *>(ptr->data);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  ID *id = ptr->owner_id;
  Brush *br = (id != nullptr && GS(id->name) == ID_BR) ? reinterpret_cast<Brush *>(id) : nullptr;
  /* PBR Ctrl+F writes the shared mapping through #rna_BrushTextureSlot_angle_set; #Brush.mtex.tex
   * is empty so the usual tex-identity overlay invalidation would miss. */
  if (br != nullptr && br->material_paint != nullptr && mtex == &br->mtex) {
    BKE_paint_invalidate_overlay_all();
  }
  /* skip invalidation of overlay for stencil mode */
  else if (mtex->brush_map_mode != MTEX_MAP_MODE_STENCIL) {
    BKE_paint_invalidate_overlay_tex(*bmain, scene, view_layer, mtex->tex);
  }

  rna_TextureSlot_update(C, ptr);
}

static void rna_Brush_set_size(PointerRNA *ptr, int value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);

  /* Keep the setter idempotent: only rescale the paired unprojected size when `size` truly
   * changes. The UI and mode switching may re-assign the current value, and rescaling on a no-op
   * would accumulate rounding drift in `unprojected_size`.
   * The rescale itself is required so WM_OT_radial_control (which drives `size`) keeps
   * `unprojected_size` synchronized. */
  if (brush->size != value) {
    BKE_brush_scale_unprojected_size(&brush->unprojected_size, value, brush->size);
    brush->size = value;
  }
}

static void rna_Brush_use_gradient_set(PointerRNA *ptr, int value)
{
  Brush *br = static_cast<Brush *>(ptr->data);

  if (value & BRUSH_USE_GRADIENT) {
    br->flag |= BRUSH_USE_GRADIENT;
  }
  else {
    br->flag &= ~BRUSH_USE_GRADIENT;
  }

  if ((br->flag & BRUSH_USE_GRADIENT) && br->gradient == nullptr) {
    br->gradient = BKE_colorband_add(true);
  }
}

static void rna_Brush_set_unprojected_size(PointerRNA *ptr, float value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);

  /* Keep the setter idempotent: re-assigning the current value (e.g. from UI refreshes during
   * mode switching) must not rescale the paired `size`, otherwise rounding drift accumulates. */
  if (brush->unprojected_size != value) {
    if (brush->flag & BRUSH_LOCK_SIZE) {
      /* Scene/locked-size mode: only store `unprojected_size`. The projected `size` is recomputed
       * in the paint cursor from `unprojected_size` and the current view, so scaling it here would
       * fight that recalculation when switching into Scene mode. */
      brush->unprojected_size = value;
    }
    else {
      /* View mode: scale `size` so it stays consistent with `unprojected_size`. */
      BKE_brush_scale_size(&brush->size, value, brush->unprojected_size);
      brush->unprojected_size = value;
    }
  }
}

static const EnumPropertyItem *rna_Brush_direction_itemf(bContext *C,
                                                         PointerRNA *ptr,
                                                         PropertyRNA * /*prop*/,
                                                         bool * /*r_free*/)
{
  PaintMode mode = BKE_paintmode_get_active_from_context(C);

  /* sculpt mode */
  static const EnumPropertyItem prop_smooth_direction_items[] = {
      {0,
       "SMOOTH",
       ICON_ADD,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Smooth"),
       N_("Smooth the surface")},
      {BRUSH_DIR_IN,
       "ENHANCE_DETAILS",
       ICON_REMOVE,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Enhance Details"),
       N_("Enhance the surface detail")},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_pinch_magnify_items[] = {
      {BRUSH_DIR_IN,
       "MAGNIFY",
       ICON_ADD,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Magnify"),
       N_("Subtract effect of brush")},
      {0,
       "PINCH",
       ICON_REMOVE,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Pinch"),
       N_("Add effect of brush")},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_inflate_deflate_items[] = {
      {0,
       "INFLATE",
       ICON_ADD,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Inflate"),
       N_("Add effect of brush")},
      {BRUSH_DIR_IN,
       "DEFLATE",
       ICON_REMOVE,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Deflate"),
       N_("Subtract effect of brush")},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* texture paint mode */
  static const EnumPropertyItem prop_soften_sharpen_items[] = {
      {BRUSH_DIR_IN,
       "SHARPEN",
       ICON_ADD,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Sharpen"),
       N_("Sharpen effect of brush")},
      {0,
       "SOFTEN",
       ICON_REMOVE,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Soften"),
       N_("Blur effect of brush")},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* gpencil sculpt */
  static const EnumPropertyItem prop_pinch_items[] = {
      {0, "ADD", ICON_ADD, CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Pinch"), N_("Add effect of brush")},
      {BRUSH_DIR_IN,
       "SUBTRACT",
       ICON_REMOVE,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Inflate"),
       N_("Subtract effect of brush")},
      {0, nullptr, 0, nullptr, nullptr},
  };
  static const EnumPropertyItem prop_twist_items[] = {
      {0,
       "ADD",
       ICON_ADD,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Counter-Clockwise"),
       N_("Add effect of brush")},
      {BRUSH_DIR_IN,
       "SUBTRACT",
       ICON_REMOVE,
       CTX_N_(BLT_I18NCONTEXT_ID_BRUSH, "Clockwise"),
       N_("Subtract effect of brush")},
      {0, nullptr, 0, nullptr, nullptr},
  };

  Brush *me = static_cast<Brush *>(ptr->data);

  switch (mode) {
    case PaintMode::Sculpt:
      switch (me->sculpt_brush_type) {
        case SCULPT_BRUSH_TYPE_DRAW:
        case SCULPT_BRUSH_TYPE_DRAW_SHARP:
        case SCULPT_BRUSH_TYPE_CREASE:
        case SCULPT_BRUSH_TYPE_BLOB:
        case SCULPT_BRUSH_TYPE_LAYER:
        case SCULPT_BRUSH_TYPE_CLAY:
        case SCULPT_BRUSH_TYPE_CLAY_STRIPS:
        case SCULPT_BRUSH_TYPE_PLANE:
        case SCULPT_BRUSH_TYPE_SCENE_PROJECT:
          return prop_direction_items;
        case SCULPT_BRUSH_TYPE_SMOOTH:
          return prop_smooth_direction_items;
        case SCULPT_BRUSH_TYPE_MASK:
          switch (BrushMaskTool(me->mask_tool)) {
            case BRUSH_MASK_DRAW:
              return prop_direction_items;

            case BRUSH_MASK_SMOOTH:
              return rna_enum_dummy_DEFAULT_items;

            default:
              return rna_enum_dummy_DEFAULT_items;
          }

        case SCULPT_BRUSH_TYPE_PINCH:
          return prop_pinch_magnify_items;

        case SCULPT_BRUSH_TYPE_INFLATE:
          return prop_inflate_deflate_items;

        default:
          return rna_enum_dummy_DEFAULT_items;
      }

    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      switch (me->image_brush_type) {
        case IMAGE_PAINT_BRUSH_TYPE_SOFTEN:
          return prop_soften_sharpen_items;

        default:
          return rna_enum_dummy_DEFAULT_items;
      }
    case PaintMode::SculptCurves:
      switch (me->curves_sculpt_brush_type) {
        case CURVES_SCULPT_BRUSH_TYPE_GROW_SHRINK:
        case CURVES_SCULPT_BRUSH_TYPE_SELECTION_PAINT:
        case CURVES_SCULPT_BRUSH_TYPE_PINCH:
          return prop_direction_items;
        default:
          return rna_enum_dummy_DEFAULT_items;
      }
    case PaintMode::SculptGPencil:
      switch (me->gpencil_sculpt_brush_type) {
        case GPSCULPT_BRUSH_TYPE_THICKNESS:
        case GPSCULPT_BRUSH_TYPE_STRENGTH:
          return prop_direction_items;
        case GPSCULPT_BRUSH_TYPE_TWIST:
          return prop_twist_items;
        case GPSCULPT_BRUSH_TYPE_PINCH:
          return prop_pinch_items;
        default:
          return rna_enum_dummy_DEFAULT_items;
      }
    case PaintMode::WeightGPencil:
      switch (me->gpencil_weight_brush_type) {
        case GPWEIGHT_BRUSH_TYPE_DRAW:
          return prop_direction_items;
        default:
          return rna_enum_dummy_DEFAULT_items;
      }
    default:
      return rna_enum_dummy_DEFAULT_items;
  }
}

static const EnumPropertyItem *rna_Brush_stroke_itemf(bContext *C,
                                                      PointerRNA *ptr,
                                                      PropertyRNA * /*prop*/,
                                                      bool *r_free)
{
  PaintMode mode = (C) ? BKE_paintmode_get_active_from_context(C) : PaintMode::Invalid;

  static const EnumPropertyItem brush_stroke_method_items[] = {
      {BRUSH_STROKE_DOTS, "DOTS", 0, "Dots", "Apply paint on each mouse move step"},
      {BRUSH_STROKE_SPACE,
       "SPACE",
       0,
       "Space",
       "Limit brush application to the distance specified by spacing"},
      {BRUSH_STROKE_AIRBRUSH,
       "AIRBRUSH",
       0,
       "Airbrush",
       "Keep applying paint effect while holding mouse (spray)"},
      {BRUSH_STROKE_LINE,
       "LINE",
       0,
       "Line",
       "Draw a line with dabs separated according to spacing"},
      {BRUSH_STROKE_CURVE,
       "CURVE",
       0,
       "Curve",
       "Define the stroke curve with a Bézier curve. Dabs are separated according to spacing."},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* Image Paint now exposes Roll and Curve Patch alongside the historical Texture Paint
   * items. Curve Patch is further restricted at runtime to Image Editor + DRAW brush via
   * `image_curve_patch_session_begin()` in `paint_image_curve_patch.cc`, which is the
   * authoritative "this brush can run a session" gate; the RNA here only decides which
   * enum values show up in the picker so unsupported combinations don't toggle into a
   * no-op stroke method. */
  static const EnumPropertyItem texture_paint_stroke_method_items[] = {
      {BRUSH_STROKE_DOTS, "DOTS", 0, "Dots", "Apply paint on each mouse move step"},
      {BRUSH_STROKE_DRAG_DOT,
       "DRAG_DOT",
       0,
       "Drag Dot",
       "Allows a single dot to be carefully positioned"},
      {BRUSH_STROKE_SPACE,
       "SPACE",
       0,
       "Space",
       "Limit brush application to the distance specified by spacing"},
      {BRUSH_STROKE_AIRBRUSH,
       "AIRBRUSH",
       0,
       "Airbrush",
       "Keep applying paint effect while holding mouse (spray)"},
      {BRUSH_STROKE_ANCHORED,
       "ANCHORED",
       0,
       "Anchored",
       "Keep the brush anchored to the initial location"},
      {BRUSH_STROKE_LINE,
       "LINE",
       0,
       "Line",
       "Draw a line with dabs separated according to spacing"},
      {BRUSH_STROKE_CURVE,
       "CURVE",
       0,
       "Curve",
       "Define the stroke curve with a Bézier curve. Dabs are separated according to spacing."},
      {BRUSH_STROKE_ROLL,
       "ROLL",
       0,
       "Roll",
       "Roll texture along the stroke path. Available in Image Paint since spec rollout."},
      {BRUSH_STROKE_CURVE_PATCH,
       "CURVE_PATCH",
       0,
       "Curve Patch",
       "Draw a Curve Patch in the Image Editor. Only available for Draw brushes "
       "(see `image_curve_patch_session_begin()`)."},
      {0, nullptr, 0, nullptr, nullptr},
  };

  switch (mode) {
    case PaintMode::Sculpt: {
      const Brush *brush = static_cast<const Brush *>(ptr->data);
      if (brush == nullptr || bke::brush::supports_curve_patch(*brush)) {
        return sculpt_stroke_method_items;
      }
      /* Curve Patch has no meaning for this brush type (see #supports_curve_patch), so drop just
       * that item and keep the rest of the sculpt list intact. */
      EnumPropertyItem *item = nullptr;
      int totitem = 0;
      for (const EnumPropertyItem *it = sculpt_stroke_method_items; it->identifier; it++) {
        if (it->value == BRUSH_STROKE_CURVE_PATCH) {
          continue;
        }
        RNA_enum_item_add(&item, &totitem, it);
      }
      RNA_enum_item_end(&item, &totitem);
      *r_free = true;
      return item;
    }

    case PaintMode::Texture2D: {
      /* Texture 2D shows Roll and Curve Patch in the picker. Curve Patch is gated to
       * baseline Draw brushes because the planned session determinism (`Paint Curve in
       * Sculpt Mode` §7.3) only snapshots image paint state for that brush type -- Clone,
       * Smear, Fill, Soften need additional capture paths that are out of scope for the
       * first rollout. */
      const Brush *brush = static_cast<const Brush *>(ptr->data);
      if (brush == nullptr || brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_DRAW) {
        return texture_paint_stroke_method_items;
      }
      EnumPropertyItem *item = nullptr;
      int totitem = 0;
      for (const EnumPropertyItem *it = texture_paint_stroke_method_items; it->identifier; it++) {
        if (it->value == BRUSH_STROKE_CURVE_PATCH) {
          continue;
        }
        RNA_enum_item_add(&item, &totitem, it);
      }
      RNA_enum_item_end(&item, &totitem);
      *r_free = true;
      return item;
    }

    case PaintMode::Texture3D:
      /* Texture3D keeps the historical list only. Roll/Curve Patch remain 2D-only since
       * 3D paint runs through the 3D Roll path (#PaintStroke::need_roll_mapping) and
       * follows `texture_paint_stroke_method_items`. */
      return texture_paint_stroke_method_items;

    default:
      return brush_stroke_method_items;
  }
}

/* Grease Pencil Drawing Brushes Settings */
static std::optional<std::string> rna_BrushGpencilSettings_path(const PointerRNA * /*ptr*/)
{
  return "gpencil_settings";
}

static void rna_BrushGpencilSettings_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  /* Synchronize the general randomization flag with the brush color jitter flag */
  if (br->gpencil_settings->flag & GP_BRUSH_GROUP_RANDOM) {
    br->flag2 |= BRUSH_JITTER_COLOR;
  }
  else {
    br->flag2 &= ~BRUSH_JITTER_COLOR;
  }
  BKE_brush_tag_unsaved_changes(br);
}

static void rna_BrushGpencilSettings_use_material_pin_update(bContext *C, PointerRNA *ptr)
{
  const Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Object *ob = BKE_view_layer_active_object_get(view_layer);
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);

  if (brush->gpencil_settings->flag & GP_BRUSH_MATERIAL_PINNED) {
    Material *material = BKE_object_material_get(ob, ob->actcol);
    BKE_gpencil_brush_material_set(brush, material);
  }
  else {
    BKE_gpencil_brush_material_set(brush, nullptr);
  }

  rna_BrushGpencilSettings_update(CTX_data_main(C), CTX_data_scene(C), ptr);
  /* number of material users changed */
  WM_event_add_notifier(C, NC_SPACE | ND_SPACE_PROPERTIES, nullptr);
}

static bool rna_BrushGpencilSettings_material_poll(PointerRNA * /*ptr*/, PointerRNA value)
{
  Material *ma = static_cast<Material *>(value.data);

  /* GP materials only */
  return (ma->gp_style != nullptr);
}

static bool rna_GPencilBrush_pin_mode_get(PointerRNA *ptr)
{
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);
  if ((brush != nullptr) && (brush->gpencil_settings != nullptr)) {
    return (brush->gpencil_settings->brush_draw_mode != GP_BRUSH_MODE_ACTIVE);
  }
  return false;
}

static void rna_GPencilBrush_pin_mode_set(PointerRNA * /*ptr*/, bool /*value*/)
{
  /* All data is set in update. Keep this function only to avoid RNA compilation errors. */
}

static void rna_GPencilBrush_pin_mode_update(bContext *C, PointerRNA *ptr)
{
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);
  if ((brush != nullptr) && (brush->gpencil_settings != nullptr)) {
    if (brush->gpencil_settings->brush_draw_mode != GP_BRUSH_MODE_ACTIVE) {
      /* If not active, means that must be set to off. */
      brush->gpencil_settings->brush_draw_mode = GP_BRUSH_MODE_ACTIVE;
    }
    else {
      ToolSettings *ts = CTX_data_tool_settings(C);
      brush->gpencil_settings->brush_draw_mode = GPENCIL_USE_VERTEX_COLOR(ts) ?
                                                     GP_BRUSH_MODE_VERTEXCOLOR :
                                                     GP_BRUSH_MODE_MATERIAL;
    }
  }
  rna_BrushGpencilSettings_update(CTX_data_main(C), CTX_data_scene(C), ptr);
}

static void rna_BrushCurvesSculptSettings_update(Main * /*bmain*/,
                                                 Scene * /*scene*/,
                                                 PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  BKE_brush_tag_unsaved_changes(br);
}

static const EnumPropertyItem *rna_BrushTextureSlot_map_mode_itemf(bContext *C,
                                                                   PointerRNA * /*ptr*/,
                                                                   PropertyRNA * /*prop*/,
                                                                   bool * /*r_free*/)
{
  static const EnumPropertyItem rna_enum_brush_texture_slot_map_texture_mode_items[] = {
      {MTEX_MAP_MODE_VIEW, "VIEW_PLANE", 0, "View Plane", ""},
      {MTEX_MAP_MODE_TILED, "TILED", 0, "Tiled", ""},
      {MTEX_MAP_MODE_3D, "3D", 0, "3D", ""},
      {MTEX_MAP_MODE_RANDOM, "RANDOM", 0, "Random", ""},
      {MTEX_MAP_MODE_STENCIL, "STENCIL", 0, "Stencil", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* The Image Editor rasterizes Area Plane through the surface->UV path, so the mode has to be
   * selectable there. Without it the enum cannot render its own default (PBR shared mapping
   * starts in Area Plane) and the Mapping field draws blank. Projection painting in the 3D
   * viewport has no such path, so it keeps the list above. */
  static const EnumPropertyItem rna_enum_brush_texture_slot_map_image_mode_items[] = {
      {MTEX_MAP_MODE_VIEW, "VIEW_PLANE", 0, "View Plane", ""},
      {MTEX_MAP_MODE_AREA, "AREA_PLANE", 0, "Area Plane", ""},
      {MTEX_MAP_MODE_TILED, "TILED", 0, "Tiled", ""},
      {MTEX_MAP_MODE_3D, "3D", 0, "3D", ""},
      {MTEX_MAP_MODE_RANDOM, "RANDOM", 0, "Random", ""},
      {MTEX_MAP_MODE_STENCIL, "STENCIL", 0, "Stencil", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  if (C == nullptr) {
    return rna_enum_brush_texture_slot_map_all_mode_items;
  }

#  define rna_enum_brush_texture_slot_map_sculpt_mode_items \
    rna_enum_brush_texture_slot_map_all_mode_items;

  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  if (mode == PaintMode::Sculpt) {
    return rna_enum_brush_texture_slot_map_sculpt_mode_items;
  }
  if (mode == PaintMode::Texture2D) {
    return rna_enum_brush_texture_slot_map_image_mode_items;
  }
  return rna_enum_brush_texture_slot_map_texture_mode_items;

#  undef rna_enum_brush_texture_slot_map_sculpt_mode_items
}

static bool rna_Brush_vertex_paint_channel_r_get(PointerRNA *ptr)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  return (brush->vertex_paint_channel_flag & BRUSH_VPAINT_CHANNEL_R) != 0;
}

static void rna_Brush_vertex_paint_channel_r_set(PointerRNA *ptr, bool value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  if (value) {
    brush->vertex_paint_channel_flag |= BRUSH_VPAINT_CHANNEL_R;
  }
  else {
    /* Prevent disabling all channels - at least one must remain enabled */
    int remaining = brush->vertex_paint_channel_flag & ~BRUSH_VPAINT_CHANNEL_R;
    if (remaining == 0) {
      return;
    }
    brush->vertex_paint_channel_flag &= ~BRUSH_VPAINT_CHANNEL_R;
  }
}

static bool rna_Brush_vertex_paint_channel_g_get(PointerRNA *ptr)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  return (brush->vertex_paint_channel_flag & BRUSH_VPAINT_CHANNEL_G) != 0;
}

static void rna_Brush_vertex_paint_channel_g_set(PointerRNA *ptr, bool value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  if (value) {
    brush->vertex_paint_channel_flag |= BRUSH_VPAINT_CHANNEL_G;
  }
  else {
    int remaining = brush->vertex_paint_channel_flag & ~BRUSH_VPAINT_CHANNEL_G;
    if (remaining == 0) {
      return;
    }
    brush->vertex_paint_channel_flag &= ~BRUSH_VPAINT_CHANNEL_G;
  }
}

static bool rna_Brush_vertex_paint_channel_b_get(PointerRNA *ptr)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  return (brush->vertex_paint_channel_flag & BRUSH_VPAINT_CHANNEL_B) != 0;
}

static void rna_Brush_vertex_paint_channel_b_set(PointerRNA *ptr, bool value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  if (value) {
    brush->vertex_paint_channel_flag |= BRUSH_VPAINT_CHANNEL_B;
  }
  else {
    int remaining = brush->vertex_paint_channel_flag & ~BRUSH_VPAINT_CHANNEL_B;
    if (remaining == 0) {
      return;
    }
    brush->vertex_paint_channel_flag &= ~BRUSH_VPAINT_CHANNEL_B;
  }
}

static bool rna_Brush_vertex_paint_channel_a_get(PointerRNA *ptr)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  return (brush->vertex_paint_channel_flag & BRUSH_VPAINT_CHANNEL_A) != 0;
}

static void rna_Brush_vertex_paint_channel_a_set(PointerRNA *ptr, bool value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);

  if (value) {
    brush->vertex_paint_channel_flag |= BRUSH_VPAINT_CHANNEL_A;
  }
  else {
    int remaining = brush->vertex_paint_channel_flag & ~BRUSH_VPAINT_CHANNEL_A;
    if (remaining == 0) {
      return;
    }
    brush->vertex_paint_channel_flag &= ~BRUSH_VPAINT_CHANNEL_A;
  }
}

static std::optional<std::string> rna_BrushCurvesSculptSettings_path(const PointerRNA * /*ptr*/)
{
  return "curves_sculpt_settings";
}

static std::optional<std::string> rna_BrushMaterialPaint_path(const PointerRNA * /*ptr*/)
{
  return "material_paint";
}

static void rna_BrushMaterialPaint_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

/** The #BrushMaterialPaintChannel index owning \a data (a channel or its correction), or -1. */
static int rna_BrushMaterialPaintCorrection_channel_find(const Brush *brush, const void *data)
{
  if (brush == nullptr || brush->material_paint == nullptr) {
    return -1;
  }
  for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
    const BrushMaterialPaintChannel &channel = brush->material_paint->channels[i];
    if (data == channel.correction || data == &channel) {
      return i;
    }
  }
  return -1;
}

/** Correction edits restart the screen-space preview window, preferring the Material channel
 * system; the other brush/texture settings must not open it. */
static void rna_BrushMaterialPaintCorrection_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  const int channel = rna_BrushMaterialPaintCorrection_channel_find(br, ptr->data);
  BKE_paint_correction_preview_touch(*br, /*prefer_material=*/true, channel);
  rna_BrushMaterialPaint_update(bmain, scene, ptr);
}

/* Changing the Mask Source invert changes the coverage the cursor overlay previews, so the
 * overlay's cached texture has to be rebuilt before the usual panel update. */
static void rna_BrushMaterialPaint_mask_source_invert_update(Main *bmain,
                                                             Scene *scene,
                                                             PointerRNA *ptr)
{
  BKE_paint_invalidate_overlay_all();
  rna_BrushMaterialPaint_update(bmain, scene, ptr);
}

/* Switching the Mask slot texture out changes what the material preview clips, so the overlay
 * cache has to be rebuilt like a change of the texture itself. */
static void rna_BrushMaterialPaint_use_mask_texture_update(Main *bmain,
                                                           Scene *scene,
                                                           PointerRNA *ptr)
{
  BKE_paint_invalidate_overlay_all();
  rna_BrushMaterialPaint_update(bmain, scene, ptr);
}

/* Picking an erase mode applies its stock stroke parameters (falloff, antialiasing)
 * as a one-shot preset; tweaks made afterwards are kept until the mode is picked again. */
static void rna_Brush_material_paint_erase_mode_update(Main * /*bmain*/,
                                                       Scene * /*scene*/,
                                                       PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  if (br->material_paint == nullptr) {
    return;
  }
  BKE_brush_material_erase_mode_apply(br, ePaintMaterialEraseMode(br->material_paint->erase_mode));
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

/**
 * Update for the properties that select what gets baked: the source material, the source mode and
 * the bake size.
 *
 * Each of them changes which bake the brush will ask for, so each has to kick that bake off. Doing
 * it here rather than leaving it to the next paint cursor redraw matters because the redraw only
 * happens once the mouse is over the viewport -- by which point the user may already be painting,
 * and a stroke never waits for a bake. Idempotent: #material_source_bake_ensure returns
 * immediately when the bake is already cached or already running.
 */
static void rna_BrushMaterialPaint_source_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  rna_BrushMaterialPaint_update(bmain, scene, ptr);

  const Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  if (bmain == nullptr || br->material_paint == nullptr ||
      br->material_paint->source_mode != BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL ||
      BKE_paint_material_source_is_layer(*br->material_paint) ||
      br->material_paint->source_material == nullptr)
  {
    return;
  }
  ed::material_bake::material_source_bake_ensure(
      *bmain, *br->material_paint->source_material, br->material_paint->source_bake_size);
}

/** Update for the properties that select the Layer source. Also starts the Default material bake
 * when the kind still is Default, so every source-selection property shares one callback. */
static void rna_BrushMaterialPaint_layer_source_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  rna_BrushMaterialPaint_source_update(bmain, scene, ptr);

  const Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  if (bmain == nullptr || br->material_paint == nullptr ||
      !BKE_paint_material_source_is_layer(*br->material_paint))
  {
    return;
  }
  ed::brush_layer_source::brush_layer_source_bake_ensure(*bmain, *br);
}

static bool rna_BrushMaterialPaint_source_is_stale_get(PointerRNA *ptr)
{
  const Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  if (br == nullptr || br->material_paint == nullptr) {
    return false;
  }
  return ed::brush_layer_source::brush_layer_source_is_stale(*br->material_paint);
}

static bool rna_BrushMaterialPaint_source_is_baking_get(PointerRNA *ptr)
{
  const Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  if (br == nullptr || br->material_paint == nullptr) {
    return false;
  }
  return ed::brush_layer_source::brush_layer_source_is_baking(*br);
}

/** Only a layered material has a stack or rows to read; a plain material stays a Default-kind
 * source. */
static bool rna_BrushMaterialPaint_source_layer_owner_poll(PointerRNA * /*ptr*/, PointerRNA value)
{
  const Material *ma = static_cast<const Material *>(value.data);
  return ma == nullptr || BKE_paint_layers_is_layered(*ma);
}

/* Changing the owner either drops the row with it, or keeps a marker that still resolves in the
 * new owner: an isolated row belongs to exactly one stack. */
static void rna_BrushMaterialPaint_source_layer_owner_update(Main *bmain,
                                                             Scene *scene,
                                                             PointerRNA *ptr)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  if (brush_paint->source_layer_owner == nullptr ||
      (!BLI_uuid_is_nil(brush_paint->source_layer_marker) &&
       BKE_paint_layers_find(*brush_paint->source_layer_owner, brush_paint->source_layer_marker) ==
           nullptr))
  {
    brush_paint->source_layer_marker = {};
  }
  rna_BrushMaterialPaint_layer_source_update(bmain, scene, ptr);
}

static void rna_BrushMaterialPaint_source_layer_marker_get(PointerRNA *ptr, char *value)
{
  const BrushMaterialPaint *brush_paint = static_cast<const BrushMaterialPaint *>(ptr->data);
  if (BLI_uuid_is_nil(brush_paint->source_layer_marker)) {
    value[0] = '\0';
    return;
  }
  BLI_uuid_format(value, brush_paint->source_layer_marker);
}

static int rna_BrushMaterialPaint_source_layer_marker_length(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<const BrushMaterialPaint *>(ptr->data);
  return BLI_uuid_is_nil(brush_paint->source_layer_marker) ? 0 : UUID_STRING_SIZE - 1;
}

static void rna_BrushMaterialPaint_source_layer_marker_set(PointerRNA *ptr, const char *value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  if (value == nullptr || value[0] == '\0') {
    brush_paint->source_layer_marker = {};
    return;
  }
  bUUID marker;
  /* Malformed text keeps the current marker rather than silently clearing it; an empty string is
   * the explicit way to clear. */
  if (BLI_uuid_parse_string(&marker, value)) {
    brush_paint->source_layer_marker = marker;
  }
}

static std::optional<std::string> rna_BrushCurvePatchSettings_path(const PointerRNA * /*ptr*/)
{
  return "curve_patch";
}

/* The brush comes from `owner_id`, NOT `ptr->data`: for a property on this sub-struct `ptr->data`
 * is the settings block, and a cast of it to `Brush` would reinterpret unrelated bytes. Mirrors
 * #rna_BrushCurvePatchTextureSlot_update. */
static void rna_BrushCurvePatchSettings_update(Main * /*bmain*/,
                                               Scene * /*scene*/,
                                               PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

static std::optional<std::string> rna_BrushCloneStampMeshSettings_path(const PointerRNA * /*ptr*/)
{
  return "clone_stamp_mesh";
}

static void rna_BrushCloneStampMeshSettings_update(Main * /*bmain*/,
                                                   Scene * /*scene*/,
                                                   PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

static void rna_BrushMaterialPaint_base_color_update(bContext *C, PointerRNA *ptr)
{
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);
  Paint *paint = BKE_paint_get_active_from_context(C);
  BKE_brush_material_paint_base_color_sync_to_brush(paint, brush, CTX_data_scene(C));
  rna_BrushMaterialPaint_update(CTX_data_main(C), CTX_data_scene(C), ptr);
}

/* #MTex (and so #BrushMaterialPaint, which embeds one) is not standard-layout because of
 * #DNA_DEFINE_CXX_METHODS, so `offsetof(BrushMaterialPaint, shared_source_mapping.size[0])`
 * cannot be generated for a plain sdna-bound property (MSVC rejects it in the generated RNA
 * struct initializer). Read/write the field through explicit accessors instead. */
static float rna_BrushMaterialPaint_shared_mapping_size_x_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  return brush_paint->shared_source_mapping.size[0];
}

static void rna_BrushMaterialPaint_shared_mapping_size_x_set(PointerRNA *ptr, float value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->shared_source_mapping.size[0] = value;
  if (brush_paint->shared_mapping_scale_lock) {
    brush_paint->shared_source_mapping.size[1] = value;
  }
}

static float rna_BrushMaterialPaint_shared_mapping_size_y_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  return brush_paint->shared_source_mapping.size[1];
}

static void rna_BrushMaterialPaint_shared_mapping_size_y_set(PointerRNA *ptr, float value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->shared_source_mapping.size[1] = value;
  if (brush_paint->shared_mapping_scale_lock) {
    brush_paint->shared_source_mapping.size[0] = value;
  }
}

static bool rna_BrushMaterialPaint_shared_mapping_scale_lock_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  return brush_paint->shared_mapping_scale_lock != 0;
}

static void rna_BrushMaterialPaint_shared_mapping_scale_lock_set(PointerRNA *ptr, bool value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->shared_mapping_scale_lock = value ? 1 : 0;
  if (value) {
    /* Locking joins the axes at X, like the layer mapping's lock does, so the value the user
     * already sees on the first axis is the one that stays. */
    brush_paint->shared_source_mapping.size[1] = brush_paint->shared_source_mapping.size[0];
  }
}

/* Preserve Aspect is stored in #shared_source_mapping's mapping_flags (the same bit the ordinary
 * BrushTextureSlot option uses), so it travels with the shared mapping through files, presets and
 * brush assets without a DNA field of its own. */
static bool rna_BrushMaterialPaint_shared_mapping_preserve_aspect_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  return (brush_paint->shared_source_mapping.mapping_flags & MTEX_MAPPING_PRESERVE_ASPECT) != 0;
}

static void rna_BrushMaterialPaint_shared_mapping_preserve_aspect_set(PointerRNA *ptr, bool value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  if (value) {
    brush_paint->shared_source_mapping.mapping_flags |= MTEX_MAPPING_PRESERVE_ASPECT;
  }
  else {
    brush_paint->shared_source_mapping.mapping_flags &= ~MTEX_MAPPING_PRESERVE_ASPECT;
  }
}

/* The shared mapping's #MTex.tex is always null (see #BrushMaterialPaint.shared_source_mapping),
 * so #BKE_paint_invalidate_overlay_tex's tex-identity match against the brush's own mtex/mask_mtex
 * cannot be relied on here; force the cursor overlay's cached preview texture to rebuild instead
 * of leaving it stale until something unrelated (e.g. a viewport resize) happens to invalidate it. */
static void rna_BrushMaterialPaint_shared_mapping_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  BKE_paint_invalidate_overlay_all();
  rna_BrushMaterialPaint_update(bmain, scene, ptr);
}

static void rna_BrushMaterialPaint_sync_base_color_update(bContext *C, PointerRNA *ptr)
{
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);
  Paint *paint = BKE_paint_get_active_from_context(C);
  /* Sync enable 0→1: align brush → channel (brush is source). Sync off: leave values. */
  BKE_brush_material_paint_base_color_sync_to_channel(paint, brush);
  rna_BrushMaterialPaint_update(CTX_data_main(C), CTX_data_scene(C), ptr);
}

static void rna_BrushMaterialPaint_use_alpha_map_set(PointerRNA *ptr, bool value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->use_alpha_map = value ? 1 : 0;
  if (brush_paint->use_alpha_map == 0 && brush_paint->use_alpha_stroke_mask == 0) {
    brush_paint->use_alpha_stroke_mask = 1;
  }
}

static void rna_BrushMaterialPaint_use_alpha_stroke_mask_set(PointerRNA *ptr, bool value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->use_alpha_stroke_mask = value ? 1 : 0;
  if (brush_paint->use_alpha_map == 0 && brush_paint->use_alpha_stroke_mask == 0) {
    brush_paint->use_alpha_map = 1;
  }
}

static void rna_BrushMaterialPaint_alpha_mode_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  rna_BrushMaterialPaint_update(bmain, scene, ptr);
}

static bool rna_BrushMaterialPaint_is_mask_default_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<const BrushMaterialPaint *>(ptr->data);
  return (brush_paint->mask_flag & BRUSH_MATERIAL_PAINT_MASK_DEFAULT_BRUSH) != 0;
}

/** The stroke-side answer the PBR Paint panel's #material_paint_writable_channels mirrors
 * (properties_paint_common.py), exposed per channel: whether this brush's configuration writes
 * \a channel to a Material image canvas for a stroke with \a paint_mode and the visible
 * channels of \a paint. */
static bool rna_BrushMaterialPaint_writes_to_target(BrushMaterialPaint *brush_paint,
                                                    Paint *paint,
                                                    PaintModeSettings *paint_mode,
                                                    int channel)
{
  if (paint == nullptr || paint_mode == nullptr) {
    return false;
  }
  return BKE_paint_material_channel_writes_to_target(*brush_paint,
                                                     *paint_mode,
                                                     paint->visible_material_channels,
                                                     eMaterialPaintChannel(channel));
}

static void rna_BrushMaterialPaint_channels_begin(CollectionPropertyIterator *iter,
                                                  PointerRNA *ptr)
{
  BrushMaterialPaint *settings = static_cast<BrushMaterialPaint *>(ptr->data);
  rna_iterator_array_begin(iter,
                           ptr,
                           settings->channels,
                           sizeof(BrushMaterialPaintChannel),
                           ARRAY_SIZE(settings->channels),
                           0,
                           nullptr);
}

static int rna_BrushMaterialPaint_channels_length(PointerRNA * /*ptr*/)
{
  return ARRAY_SIZE((static_cast<BrushMaterialPaint *>(nullptr))->channels);
}

/**
 * The channels are a fixed DNA array, so a channel's own index — and with it its descriptor range
 * — can only be recovered from where `ptr` points inside #Brush.material_paint.
 */
static std::optional<eMaterialPaintChannel> rna_BrushMaterialPaintChannel_channel_get(
    const PointerRNA *ptr)
{
  const Brush *brush = reinterpret_cast<const Brush *>(ptr->owner_id);
  if (brush == nullptr || brush->material_paint == nullptr) {
    return std::nullopt;
  }
  const BrushMaterialPaintChannel *channels = brush->material_paint->channels;
  const BrushMaterialPaintChannel *channel = static_cast<const BrushMaterialPaintChannel *>(
      ptr->data);
  const int index = int(channel - channels);
  if (index < 0 || index >= PAINT_MATERIAL_CHANNEL_NUM) {
    return std::nullopt;
  }
  return eMaterialPaintChannel(index);
}

/**
 * The generic ID-to-property path walk cannot address collection elements reached through a
 * fixed-array iterator (#rna_BrushMaterialPaint_channels_begin) on its own, so every property on
 * a #BrushMaterialPaintChannel needs this explicit path func — otherwise `path_from_id()` (and
 * anything else that resolves a full RNA path, such as the color eyedropper operator) raises
 * "found, but does not support path creation" for any property on a channel entry.
 */
static std::optional<std::string> rna_BrushMaterialPaintChannel_path(const PointerRNA *ptr)
{
  const std::optional<eMaterialPaintChannel> channel = rna_BrushMaterialPaintChannel_channel_get(
      ptr);
  if (!channel) {
    return std::nullopt;
  }
  return fmt::format("material_paint.channels[{}]", int(*channel));
}

/**
 * Path of a channel's correction, resolved by finding the channel that owns it.
 *
 * A correction is a standalone allocation reachable only through its channel, so it has no index
 * of its own to report: the index comes from the owning brush, which is also what makes
 * `path_from_id()` work for drivers, keyframes, Copy Data Path and presets. A correction that
 * belongs to a scene preset instead is not addressable from RNA and reports no path, exactly as
 * before this function existed.
 */
static std::optional<std::string> rna_BrushMaterialPaintCorrection_path(const PointerRNA *ptr)
{
  const Brush *brush = reinterpret_cast<const Brush *>(ptr->owner_id);
  if (brush == nullptr || brush->material_paint == nullptr) {
    return std::nullopt;
  }
  const BrushMaterialPaintCorrection *correction =
      static_cast<const BrushMaterialPaintCorrection *>(ptr->data);
  for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
    if (brush->material_paint->channels[i].correction == correction) {
      return fmt::format("material_paint.channels[{}].correction", i);
    }
  }
  return std::nullopt;
}

static std::optional<std::string> rna_BrushMaskCorrection_path(const PointerRNA *ptr)
{
  const Brush *brush = reinterpret_cast<const Brush *>(ptr->owner_id);
  if (brush == nullptr || brush->mask_correction == nullptr ||
      brush->mask_correction != ptr->data)
  {
    return std::nullopt;
  }
  return "mask_correction";
}

/** Update for the Mask correction's own parameters: \a ptr points at the correction, so the brush
 * has to come from `owner_id` (mirrors #rna_BrushMaterialPaint_update). */
static void rna_BrushMaskCorrection_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  /* The cursor overlay previews the corrected coverage, so its cached texture has to be released
   * before the usual brush notifier. */
  BKE_paint_invalidate_overlay_all();
  /* Each Mask correction edit restarts the preview window, preferring the Mask system over the
   * Material channels while both are live. */
  BKE_paint_correction_preview_touch(*br, /*prefer_material=*/false, /*material_channel=*/-1);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

/** Turning a spatial stage on must make it visible at once: a radius that quantizes to zero texels
 * would run a no-op filter and read as a broken toggle. The RNA default is already one; this covers
 * a value the user had zeroed before re-enabling. */
static void rna_BrushMaskCorrection_spatial_set(PointerRNA *ptr,
                                                const bool value,
                                                const short flag,
                                                float &radius)
{
  BrushMaskCorrection *correction = static_cast<BrushMaskCorrection *>(ptr->data);
  if (value) {
    correction->flag |= flag;
    if (radius <= 0.0f) {
      radius = 1.0f;
    }
  }
  else {
    correction->flag &= short(~flag);
  }
}

static bool rna_BrushMaskCorrection_use_sharpen_get(PointerRNA *ptr)
{
  return (static_cast<BrushMaskCorrection *>(ptr->data)->flag & BRUSH_MASK_CORRECTION_SHARPEN) != 0;
}
static void rna_BrushMaskCorrection_use_sharpen_set(PointerRNA *ptr, const bool value)
{
  BrushMaskCorrection *correction = static_cast<BrushMaskCorrection *>(ptr->data);
  rna_BrushMaskCorrection_spatial_set(
      ptr, value, BRUSH_MASK_CORRECTION_SHARPEN, correction->sharpen_radius);
}

static bool rna_BrushMaskCorrection_use_blur_get(PointerRNA *ptr)
{
  return (static_cast<BrushMaskCorrection *>(ptr->data)->flag & BRUSH_MASK_CORRECTION_BLUR) != 0;
}
static void rna_BrushMaskCorrection_use_blur_set(PointerRNA *ptr, const bool value)
{
  BrushMaskCorrection *correction = static_cast<BrushMaskCorrection *>(ptr->data);
  rna_BrushMaskCorrection_spatial_set(
      ptr, value, BRUSH_MASK_CORRECTION_BLUR, correction->blur_radius);
}
static bool rna_BrushMaskCorrection_use_morph_get(PointerRNA *ptr)
{
  return (static_cast<BrushMaskCorrection *>(ptr->data)->flag & BRUSH_MASK_CORRECTION_MORPH) != 0;
}
static void rna_BrushMaskCorrection_use_morph_set(PointerRNA *ptr, const bool value)
{
  BrushMaskCorrection *correction = static_cast<BrushMaskCorrection *>(ptr->data);
  rna_BrushMaskCorrection_spatial_set(
      ptr, value, BRUSH_MASK_CORRECTION_MORPH, correction->morph_radius);
}
static bool rna_BrushMaskCorrection_use_median_get(PointerRNA *ptr)
{
  return (static_cast<BrushMaskCorrection *>(ptr->data)->flag & BRUSH_MASK_CORRECTION_MEDIAN) != 0;
}
static void rna_BrushMaskCorrection_use_median_set(PointerRNA *ptr, const bool value)
{
  BrushMaskCorrection *correction = static_cast<BrushMaskCorrection *>(ptr->data);
  rna_BrushMaskCorrection_spatial_set(
      ptr, value, BRUSH_MASK_CORRECTION_MEDIAN, correction->median_radius);
}

static int rna_BrushMaterialPaintChannel_channel_get_rna(PointerRNA *ptr)
{
  if (const std::optional<eMaterialPaintChannel> channel =
          rna_BrushMaterialPaintChannel_channel_get(ptr))
  {
    return int(*channel);
  }
  return PAINT_MATERIAL_CHANNEL_METALLIC;
}

static void rna_BrushMaterialPaintChannel_name_get(PointerRNA *ptr, char *value)
{
  if (const std::optional<eMaterialPaintChannel> channel =
          rna_BrushMaterialPaintChannel_channel_get(ptr))
  {
    strcpy(value, BKE_paint_material_channel_info(*channel).ui_name);
    return;
  }
  value[0] = '\0';
}

static int rna_BrushMaterialPaintChannel_name_length(PointerRNA *ptr)
{
  if (const std::optional<eMaterialPaintChannel> channel =
          rna_BrushMaterialPaintChannel_channel_get(ptr))
  {
    return int(strlen(BKE_paint_material_channel_info(*channel).ui_name));
  }
  return 0;
}

/**
 * What the brush's source material supplies to \a channel of \a brush_paint, without a
 * #PointerRNA to go through: the same resolution #rna_BrushMaterialPaintChannel_resolve reports
 * for the channel's own properties, shared with callers that already know the channel (the Mask
 * Source's textured flag below) so the two cannot disagree.
 */
static bool rna_BrushMaterialPaintChannel_resolve_data(const Brush *brush,
                                                       const BrushMaterialPaint &brush_paint,
                                                       const eMaterialPaintChannel channel,
                                                       ChannelResolution &r_resolution,
                                                       ChannelUnavailableReason &r_reason)
{
  if (BKE_paint_material_source_is_layer(brush_paint)) {
    const Material *owner = brush_paint.source_layer_owner;
    if (brush_paint.layer_source_scope == BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_ROW) {
      /* A row is one baked result; availability is decided by the bake, not by the owner's
       * Principled inputs. Until it lands the row reads as usable, so the panel does not report
       * the owner's unrelated channels as errors. */
      MaterialPaintLayer *row =
          owner != nullptr && !BLI_uuid_is_nil(brush_paint.source_layer_marker) ?
              BKE_paint_layers_find(const_cast<Material &>(*owner),
                                    brush_paint.source_layer_marker) :
              nullptr;
      const bool valid = owner != nullptr && BKE_paint_layers_is_layered(*owner) &&
                         row != nullptr &&
                         BKE_paint_layers_owner_list(const_cast<Material &>(*owner), *row) !=
                             nullptr;
      r_resolution = valid ? ChannelResolution::Baked : ChannelResolution::Unavailable;
      r_reason = valid ? ChannelUnavailableReason::None : ChannelUnavailableReason::NoMaterial;
      return true;
    }
    const MaterialSourceResolve resolve = BKE_paint_material_source_resolve(owner);
    r_resolution = resolve.channels[channel];
    r_reason = resolve.reasons[channel];
    return true;
  }
  const MaterialSourceResolve resolve = BKE_paint_material_source_resolve(
      brush_paint.source_material);
  r_resolution = resolve.channels[channel];
  r_reason = resolve.reasons[channel];
  return true;
}

/**
 * What the brush's source material supplies to the channel \a ptr points at.
 *
 * The whole material is resolved to answer for one channel because
 * #BKE_paint_material_source_resolve allocates nothing, and the panel only asks for the channels it
 * is already drawing. Returns false when there is nothing to resolve against, which the callers
 * report as #ChannelUnavailableReason::NoMaterial.
 */
static bool rna_BrushMaterialPaintChannel_resolve(PointerRNA *ptr,
                                                  ChannelResolution &r_resolution,
                                                  ChannelUnavailableReason &r_reason)
{
  const std::optional<eMaterialPaintChannel> channel = rna_BrushMaterialPaintChannel_channel_get(
      ptr);
  if (!channel) {
    return false;
  }
  const Brush *brush = reinterpret_cast<const Brush *>(ptr->owner_id);
  if (brush == nullptr || brush->material_paint == nullptr) {
    return false;
  }
  return rna_BrushMaterialPaintChannel_resolve_data(
      brush, *brush->material_paint, *channel, r_resolution, r_reason);
}

/**
 * Whether the Mask Source's channel carries texels for #use_mask_source_invert to mirror, the
 * stroke-side answer #mask_source_channel_get resolves once per stroke: a flat value - Coverage,
 * an unresolvable material, a constant, or an empty texture slot - is one grey everywhere and
 * has nothing to mirror, so the UI hides the toggle for it. Kept beside the channel resolution
 * above, which reads the same material, so the toggle and the panel cannot disagree.
 */
static bool rna_BrushMaterialPaint_mask_source_has_texture_get(PointerRNA *ptr)
{
  const Brush *brush = reinterpret_cast<const Brush *>(ptr->owner_id);
  if (brush == nullptr || brush->material_paint == nullptr) {
    return false;
  }
  const BrushMaterialPaint &brush_paint = *brush->material_paint;
  /* The channel selection is BKE's rule, not this layer's: the panel must show exactly what the
   * stroke's #mask_source_channel_get resolves. */
  const std::optional<eMaterialPaintChannel> mask_channel =
      BKE_paint_material_mask_source_channel(brush_paint);
  if (!mask_channel) {
    return false;
  }
  const BrushMaterialPaintChannel &channel = brush_paint.channels[*mask_channel];
  if (brush_paint.source_mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
    /* A material-backed source carries texels when it resolves to an image or a bake; a constant
     * is one grey everywhere. */
    ChannelResolution resolution = ChannelResolution::Unavailable;
    ChannelUnavailableReason reason = ChannelUnavailableReason::NoMaterial;
    rna_BrushMaterialPaintChannel_resolve_data(
        brush, brush_paint, *mask_channel, resolution, reason);
    return ELEM(resolution, ChannelResolution::Image, ChannelResolution::Baked);
  }
  return channel.source_mtex.tex != nullptr;
}

/* The Mask grid's collapse flag is stored inverted (#hide_mask_source_grid), so files that predate
 * the field read 0 = shown without a doversion; the UI speaks in `show_`. */
static bool rna_BrushMaterialPaint_show_mask_source_grid_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<const BrushMaterialPaint *>(ptr->data);
  return brush_paint->hide_mask_source_grid == 0;
}

static void rna_BrushMaterialPaint_show_mask_source_grid_set(PointerRNA *ptr, bool value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->hide_mask_source_grid = value ? 0 : 1;
}

/* The Mask texture application toggle is stored inverted (#mask_texture_disabled), so files that
 * predate the field read 0 = applied without a doversion; the UI speaks in `use_`. */
static bool rna_BrushMaterialPaint_use_mask_texture_get(PointerRNA *ptr)
{
  const BrushMaterialPaint *brush_paint = static_cast<const BrushMaterialPaint *>(ptr->data);
  return brush_paint->mask_texture_disabled == 0;
}

static void rna_BrushMaterialPaint_use_mask_texture_set(PointerRNA *ptr, bool value)
{
  BrushMaterialPaint *brush_paint = static_cast<BrushMaterialPaint *>(ptr->data);
  brush_paint->mask_texture_disabled = value ? 0 : 1;
}

static int rna_BrushMaterialPaintChannel_material_source_resolution_get(PointerRNA *ptr)
{
  ChannelResolution resolution = ChannelResolution::Unavailable;
  ChannelUnavailableReason reason = ChannelUnavailableReason::NoMaterial;
  rna_BrushMaterialPaintChannel_resolve(ptr, resolution, reason);
  return int(resolution);
}

static int rna_BrushMaterialPaintChannel_material_source_reason_get(PointerRNA *ptr)
{
  ChannelResolution resolution = ChannelResolution::Unavailable;
  ChannelUnavailableReason reason = ChannelUnavailableReason::NoMaterial;
  rna_BrushMaterialPaintChannel_resolve(ptr, resolution, reason);
  return int(reason);
}

static void rna_BrushMaterialPaintChannel_value_range(
    PointerRNA *ptr, float *min, float *max, float *softmin, float *softmax)
{
  /* Fall back to the widest fixed-channel range when the owning channel cannot be identified. */
  float range_min = -1.0f;
  float range_max = 1.0f;
  if (const std::optional<eMaterialPaintChannel> channel =
          rna_BrushMaterialPaintChannel_channel_get(ptr))
  {
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(*channel);
    range_min = info.value_min;
    range_max = info.value_max;
  }
  *min = *softmin = range_min;
  *max = *softmax = range_max;
}

/**
 * Normal tangent XYZ is stored in [-1, 1] per component; the UI color picker uses the usual
 * normal-map encoding in [0, 1] (flat tangent +Z is #8080FF).
 *
 * Declared on #BrushMaterialPaintChannel so it is reachable from the Normal channel's entry in
 * #BrushMaterialPaint.channels; every other channel's entry shares the same RNA struct but reads
 * back zero and ignores writes, since \a values is never meaningful for a scalar channel.
 */
static void rna_BrushMaterialPaintChannel_normal_color_get(PointerRNA *ptr, float *values)
{
  const BrushMaterialPaintChannel *channel = static_cast<const BrushMaterialPaintChannel *>(
      ptr->data);
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (!channel_id || *channel_id != PAINT_MATERIAL_CHANNEL_NORMAL) {
    zero_v3(values);
    return;
  }
  for (int i = 0; i < 3; i++) {
    values[i] = (channel->value[i] + 1.0f) * 0.5f;
  }
}

static void rna_BrushMaterialPaintChannel_normal_color_set(PointerRNA *ptr, const float *values)
{
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (!channel_id || *channel_id != PAINT_MATERIAL_CHANNEL_NORMAL) {
    return;
  }
  for (int i = 0; i < 3; i++) {
    channel->value[i] = values[i] * 2.0f - 1.0f;
  }
}

/**
 * The RGB of a color channel's brush value, named for the channel that had it first. Base Color is
 * left out: its color is #BrushMaterialPaint::base_color, not the entry's own value.
 */
static bool rna_BrushMaterialPaintChannel_is_rgb_value_channel(
    const std::optional<eMaterialPaintChannel> &channel_id)
{
  return channel_id && BKE_paint_material_channel_info(*channel_id).is_color &&
         *channel_id != PAINT_MATERIAL_CHANNEL_BASE_COLOR;
}

/* The RGB value of a non-Normal colour channel (Emission, Specular Tint), kept in the channel's
 * own `value` array. Serves both RNA names -- the historical `emission_color` and the
 * channel-agnostic `channel_color` -- so neither public name breaks. */
static void rna_BrushMaterialPaintChannel_rgb_value_get(PointerRNA *ptr, float *values)
{
  const BrushMaterialPaintChannel *channel = static_cast<const BrushMaterialPaintChannel *>(
      ptr->data);
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (!rna_BrushMaterialPaintChannel_is_rgb_value_channel(channel_id)) {
    zero_v3(values);
    return;
  }
  copy_v3_v3(values, channel->value);
}

static void rna_BrushMaterialPaintChannel_rgb_value_set(PointerRNA *ptr, const float *values)
{
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (!rna_BrushMaterialPaintChannel_is_rgb_value_channel(channel_id)) {
    return;
  }
  copy_v3_v3(channel->value, values);
}

static bool rna_BrushMaterialPaintChannel_is_scalar_channel(const eMaterialPaintChannel channel)
{
  /* The descriptor table is the authority on which channels carry one number rather than a colour;
   * Normal is the exception that has its own RGB accessor. */
  return !BKE_paint_material_channel_info(channel).is_color &&
         channel != PAINT_MATERIAL_CHANNEL_NORMAL;
}

static void rna_BrushMaterialPaintChannel_scalar_value_range(const eMaterialPaintChannel channel,
                                                             float *r_min,
                                                             float *r_max)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  *r_min = info.value_min;
  *r_max = info.value_max;
}

static float rna_BrushMaterialPaintChannel_t_from_value_color(const float value_min,
                                                              const float value_max,
                                                              const float gray)
{
  if (BKE_paint_material_value_gradient_mode(value_min, value_max) ==
      MaterialPaintValueGradientMode::Unipolar)
  {
    return gray;
  }
  float t_best = 0.0f;
  float err_best = FLT_MAX;
  for (int i = 0; i <= 64; i++) {
    const float t = float(i) / 64.0f;
    float rgb[3];
    BKE_paint_material_value_gradient_color(value_min, value_max, t, rgb);
    const float err = fabsf(rgb[0] - gray);
    if (err < err_best) {
      err_best = err;
      t_best = t;
    }
  }
  return t_best;
}

/**
 * UI-only grayscale views of the brush color, used by non-color Fill. They have no DNA storage;
 * the value lives in the regular RGB color so the fill and the color picker cannot disagree.
 */
static float rna_Brush_fill_value_get(PointerRNA *ptr)
{
  const Brush *brush = static_cast<const Brush *>(ptr->data);
  return (brush->color[0] + brush->color[1] + brush->color[2]) / 3.0f;
}

static void rna_Brush_fill_value_set(PointerRNA *ptr, const float value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  copy_v3_fl(brush->color, value);
  BKE_brush_color_sync_legacy(brush);
  BKE_brush_tag_unsaved_changes(brush);
}

static float rna_Brush_fill_value_secondary_get(PointerRNA *ptr)
{
  const Brush *brush = static_cast<const Brush *>(ptr->data);
  return (brush->secondary_color[0] + brush->secondary_color[1] + brush->secondary_color[2]) /
         3.0f;
}

static void rna_Brush_fill_value_secondary_set(PointerRNA *ptr, const float value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  copy_v3_fl(brush->secondary_color, value);
  BKE_brush_color_sync_legacy(brush);
  BKE_brush_tag_unsaved_changes(brush);
}

/**
 * Scalar ramp channels expose their paint value as a grayscale color matching the value-gradient
 * widget (black→white, or white→black→white for bipolar ranges such as Height).
 *
 * Declared on #BrushMaterialPaintChannel for scalar entries in #BrushMaterialPaint.channels;
 * color channels (Base Color, Normal, Emission) read as black and ignore writes.
 */
static void rna_BrushMaterialPaintChannel_scalar_color_get(PointerRNA *ptr,
                                                           const float value,
                                                           float *values)
{
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (!channel_id || !rna_BrushMaterialPaintChannel_is_scalar_channel(*channel_id)) {
    zero_v3(values);
    return;
  }
  float value_min;
  float value_max;
  rna_BrushMaterialPaintChannel_scalar_value_range(*channel_id, &value_min, &value_max);
  const float t = BKE_paint_material_t_from_value(value_min, value_max, value);
  BKE_paint_material_value_gradient_color(value_min, value_max, t, values);
}

static void rna_BrushMaterialPaintChannel_scalar_color_set(PointerRNA *ptr,
                                                           const float *values,
                                                           float &r_value)
{
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (!channel_id || !rna_BrushMaterialPaintChannel_is_scalar_channel(*channel_id)) {
    return;
  }
  float value_min;
  float value_max;
  rna_BrushMaterialPaintChannel_scalar_value_range(*channel_id, &value_min, &value_max);
  const float gray = (values[0] + values[1] + values[2]) / 3.0f;
  const float t = rna_BrushMaterialPaintChannel_t_from_value_color(value_min, value_max, gray);
  r_value = BKE_paint_material_value_from_t(value_min, value_max, t);
}

static void rna_BrushMaterialPaintChannel_value_color_get(PointerRNA *ptr, float *values)
{
  const BrushMaterialPaintChannel *channel = static_cast<const BrushMaterialPaintChannel *>(
      ptr->data);
  rna_BrushMaterialPaintChannel_scalar_color_get(ptr, channel->value[0], values);
}

static void rna_BrushMaterialPaintChannel_value_color_set(PointerRNA *ptr, const float *values)
{
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  rna_BrushMaterialPaintChannel_scalar_color_set(ptr, values, channel->value[0]);
}

static void rna_BrushMaterialPaintChannel_value_secondary_color_get(PointerRNA *ptr,
                                                                    float *values)
{
  const BrushMaterialPaintChannel *channel = static_cast<const BrushMaterialPaintChannel *>(
      ptr->data);
  rna_BrushMaterialPaintChannel_scalar_color_get(ptr, channel->value_secondary, values);
}

static void rna_BrushMaterialPaintChannel_value_secondary_color_set(PointerRNA *ptr,
                                                                    const float *values)
{
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  rna_BrushMaterialPaintChannel_scalar_color_set(ptr, values, channel->value_secondary);
}

static PointerRNA rna_BrushMaterialPaintChannel_source_image_get(PointerRNA *ptr)
{
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  Tex *tex = channel->source_mtex.tex;
  /* A procedural texture assigned through `source_texture_slot` has no image to report. */
  if (tex == nullptr || tex->type != TEX_IMAGE) {
    return PointerRNA_NULL;
  }
  return RNA_id_pointer_create(reinterpret_cast<ID *>(tex->ima));
}

static void rna_BrushMaterialPaintChannel_source_mtex_reset_mapping(MTex &mtex)
{
  /* A freshly attached Tex should start from sane default mapping rather than inheriting
   * whatever the slot's previous (possibly procedural) texture left behind. */
  Tex *tex = mtex.tex;
  mtex = dna::shallow_copy(MTex());
  mtex.tex = tex;
}

/**
 * Every material paint channel that is not a colour samples its source image as raw data, so an
 * sRGB-tagged file would be silently gamma-decoded into wrong roughness / metallic / normal values.
 * Force the assigned image to the Non-Color space to prevent that.
 */
static void rna_BrushMaterialPaintChannel_source_image_apply_non_color_default(
    Main *bmain, const std::optional<eMaterialPaintChannel> channel_id, Image *image)
{
  if (!channel_id || BKE_paint_material_channel_info(*channel_id).is_color) {
    return;
  }
  const char *data_name = IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA);
  if (data_name == nullptr || data_name[0] == '\0' ||
      STREQ(image->colorspace_settings.name, data_name))
  {
    return;
  }
  STRNCPY(image->colorspace_settings.name, data_name);
  DEG_id_tag_update(&image->id, 0);
  DEG_id_tag_update(&image->id, ID_RECALC_SOURCE);
  BKE_image_signal(bmain, image, nullptr, IMA_SIGNAL_COLORMANAGE);
  WM_main_add_notifier(NC_IMAGE | ND_DISPLAY, &image->id);
}

static void rna_BrushMaterialPaintChannel_source_image_set(PointerRNA *ptr,
                                                           PointerRNA value,
                                                           ReportList * /*reports*/)
{
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  MTex &mtex = channel->source_mtex;
  Image *image = static_cast<Image *>(value.data);

  if (image == nullptr) {
    /* Drop the whole Tex, not just its image: an empty Tex would leave the source nominally
     * active and make the paint engine sample zeros instead of using the slider value. */
    if (mtex.tex != nullptr) {
      /* The Tex's own refcount (below) is independent from the Image user-count this property
       * reports; drop the image reference explicitly, matching the id_us_plus() done wherever
       * this property assigns one, or RNA's user-count consistency check asserts. Clear the
       * field too so freeing the now-orphaned Tex later does not decrement it a second time.
       * A Tex shared with another brush (a copied brush or a Curve Patch snapshot shares it) keeps
       * its image: it belongs to the remaining owners, only this brush lets go of it. */
      if (ID_REAL_USERS(&mtex.tex->id) <= 1 && mtex.tex->type == TEX_IMAGE &&
          mtex.tex->ima != nullptr)
      {
        id_us_min(&mtex.tex->ima->id);
        mtex.tex->ima = nullptr;
      }
      id_us_min(&mtex.tex->id);
      mtex.tex = nullptr;
    }
    BKE_brush_tag_unsaved_changes(brush);
    return;
  }

  const std::optional<eMaterialPaintChannel> channel_id = rna_BrushMaterialPaintChannel_channel_get(
      ptr);

  /* A Tex shared with another owner must never be mutated here: the other owner (another brush,
   * another channel, a copied brush or a Curve Patch snapshot) still reads it. Only a Tex this
   * slot is the sole real user of is safe to edit in place. */
  const bool tex_is_shared = mtex.tex != nullptr && ID_REAL_USERS(&mtex.tex->id) > 1;

  /* Each channel owns its own Tex so the same image can carry different mapping per channel. */
  if (!tex_is_shared && mtex.tex != nullptr && mtex.tex->type == TEX_IMAGE) {
    if (mtex.tex->ima != image) {
      id_us_min(reinterpret_cast<ID *>(mtex.tex->ima));
      mtex.tex->ima = image;
      id_us_plus(&image->id);
    }
    /* The slot already carries a valid image mapping; swapping the image alone must not touch
     * the user's mapping settings (including an intentional zero scale). */
    rna_BrushMaterialPaintChannel_source_image_apply_non_color_default(G_MAIN, channel_id, image);
    BKE_brush_tag_unsaved_changes(brush);
    return;
  }

  /* Either there is no Tex yet, or it is procedural and belongs to the user; replace the slot
   * rather than mutating a texture that may be shared elsewhere. The shared case still exists
   * besides the Curve Patch snapshots (which unshare on creation): an ordinary duplicated brush
   * shares its channels' Tex with the original, and its owner edits through this setter.
   *
   * The old Tex's mapping still describes this slot, not the other owners: kept aside when the Tex
   * is shared and restored on the new Tex below, instead of resetting what the user configured
   * before sharing. */
  const MTex old_mtex = dna::shallow_copy(mtex);

  Main *bmain = G_MAIN;
  Tex *tex = BKE_texture_add(bmain, image->id.name + 2);
  tex->type = TEX_IMAGE;
  tex->ima = image;
  id_us_plus(&image->id);

  if (mtex.tex != nullptr) {
    id_us_min(&mtex.tex->id);
  }
  mtex.tex = tex;
  rna_BrushMaterialPaintChannel_source_mtex_reset_mapping(mtex);
  if (tex_is_shared) {
    mtex = dna::shallow_copy(old_mtex);
    mtex.tex = tex;
  }
  rna_BrushMaterialPaintChannel_source_image_apply_non_color_default(bmain, channel_id, image);
  /* BKE_texture_add returns the texture with one user already; the MTex slot is that user. */
  BKE_brush_tag_unsaved_changes(brush);
}

/* Whether the channel carries a "Correction Image" block at all, which is what the panel and the
 * socket menu's switch are about. Whether it is *applied* is the correction's own #enabled. */
static bool rna_BrushMaterialPaintChannel_use_correction_image_get(PointerRNA *ptr)
{
  const BrushMaterialPaintChannel *channel =
      static_cast<const BrushMaterialPaintChannel *>(ptr->data);
  return channel->correction != nullptr;
}

/* Read-only facts of the channel itself, so the UI (and any Python consumer) asks them instead of
 * hard-coding channel lists that would silently drift from the engine. Both come from the channel
 * table the stroke reads (#BKE_paint_material_channel_info), so what the panel offers can never
 * disagree with what a stroke applies. */
static bool rna_BrushMaterialPaintChannel_supports_correction_image_get(PointerRNA *ptr)
{
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  return channel_id && *channel_id != PAINT_MATERIAL_CHANNEL_NORMAL;
}

static bool rna_BrushMaterialPaintChannel_supports_hsv_correction_get(PointerRNA *ptr)
{
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  return channel_id && BKE_paint_material_channel_info(*channel_id).is_color;
}

static bool rna_BrushMaterialPaintChannel_supports_scalar_correction_get(PointerRNA *ptr)
{
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  return channel_id && !BKE_paint_material_channel_info(*channel_id).is_color;
}

/* The Levels input range is only meaningful ordered: a zero span is handled (the stage reads it as
 * zero), but an inverted one would silently remap through a mirrored range and give a result the
 * user cannot predict from the sliders. The setters keep black <= white by clamping the incoming
 * value against the other end, the way a paired slider behaves. */
static void rna_BrushMaterialPaintCorrection_levels_in_black_set(PointerRNA *ptr, float value)
{
  BrushMaterialPaintCorrection *correction = static_cast<BrushMaterialPaintCorrection *>(
      ptr->data);
  correction->levels_in_black = std::clamp(value, 0.0f, correction->levels_in_white);
}

static void rna_BrushMaterialPaintCorrection_levels_in_white_set(PointerRNA *ptr, float value)
{
  BrushMaterialPaintCorrection *correction = static_cast<BrushMaterialPaintCorrection *>(
      ptr->data);
  correction->levels_in_white = std::clamp(value, correction->levels_in_black, 1.0f);
}

static void rna_BrushMaterialPaintChannel_use_correction_image_set(PointerRNA *ptr,
                                                                   const bool value)
{
  BrushMaterialPaintChannel *channel = static_cast<BrushMaterialPaintChannel *>(ptr->data);
  /* The tangent-space Normal map has no levels or hue to shift; its green-flip toggle is the
   * dedicated correction. Refuse enabling from Python as well as hiding it in the UI. */
  const std::optional<eMaterialPaintChannel> channel_id =
      rna_BrushMaterialPaintChannel_channel_get(ptr);
  if (value && channel_id && *channel_id == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return;
  }
  if (value) {
    if (channel->correction == nullptr) {
      /* Showing the block switches it on: a block visible but doing nothing reads as broken.
       * Switching just the effect off is the block's own button, which leaves it in place. */
      BKE_brush_material_paint_correction_ensure(*channel)->flag |=
          BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
    }
    return;
  }
  /* Hiding the block releases it, parameters included: they describe nothing without it. */
  BKE_brush_material_paint_correction_delete(*channel);
}

/* Whether the brush carries a Mask "Correction Image" block at all, which is what the Mask panel's
 * switch is about. Whether it is *applied* is the correction's own #enabled. */
static bool rna_Brush_use_mask_correction_image_get(PointerRNA *ptr)
{
  return static_cast<const Brush *>(ptr->data)->mask_correction != nullptr;
}

static void rna_Brush_use_mask_correction_image_set(PointerRNA *ptr, const bool value)
{
  Brush *brush = static_cast<Brush *>(ptr->data);
  if (value) {
    if (brush->mask_correction == nullptr) {
      /* The switch owns the block, and a freshly created block starts applied: the user asked for
       * Correction Image, so showing it switched off would read as broken. The header's Apply
       * Correction toggle can still switch the effects off afterwards without removing it. */
      BKE_brush_mask_correction_ensure(*brush)->flag |= BRUSH_MASK_CORRECTION_ENABLED;
    }
  }
  else {
    /* Hiding the block releases it, parameters included: they describe nothing without it. */
    BKE_brush_mask_correction_delete(*brush);
  }
  BKE_paint_invalidate_overlay_all();
}

static void rna_BrushCurvePatchSettings_texture_active_index_range(
    PointerRNA *ptr, int *min, int *max, int * /*softmin*/, int * /*softmax*/)
{
  const Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  *min = 0;
  *max = max_ii(0, br->curve_patch.texture_slots.count() - 1);
}

static int rna_BrushCurvePatchTextureSlot_name_length(PointerRNA *ptr)
{
  const BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(ptr->data);
  return int(BKE_brush_curve_patch_slot_display_name(*slot).size());
}

static void rna_BrushCurvePatchTextureSlot_update(Main * /*bmain*/,
                                                  Scene * /*scene*/,
                                                  PointerRNA *ptr)
{
  /* The brush comes from `owner_id`, NOT `ptr->data`: for a property on this sub-struct
   * `ptr->data` is the slot itself, and `rna_Brush_update()`'s cast would reinterpret 32 bytes of
   * slot as a `Brush`. Mirrors #rna_BrushCurvesSculptSettings_update. */
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

/** Update for the properties that select a MATERIAL slot's source. Starts the bake right away, for
 * the same reason #rna_BrushMaterialPaint_source_update does: a stamp never waits for a bake, so
 * waiting for the next redraw would leave the patch on its placeholder meanwhile. Idempotent. */
static void rna_BrushCurvePatchTextureSlot_material_update(Main *bmain,
                                                           Scene *scene,
                                                           PointerRNA *ptr)
{
  rna_BrushCurvePatchTextureSlot_update(bmain, scene, ptr);

  const BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(ptr->data);
  if (bmain == nullptr || slot->kind != BRUSH_CURVE_PATCH_SLOT_MATERIAL ||
      slot->material == nullptr)
  {
    return;
  }
  ed::material_bake::material_source_bake_ensure(
      *bmain, *slot->material, BKE_brush_curve_patch_slot_bake_size(*slot));
}

static std::optional<std::string> rna_BrushCurvePatchTextureSlot_path(const PointerRNA *ptr)
{
  const Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  const BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(ptr->data);
  const int index = BLI_findindex(&br->curve_patch.texture_slots, slot);
  if (index == -1) {
    return std::nullopt;
  }
  return fmt::format("curve_patch.texture_slots[{}]", index);
}

/* `self` is the settings block the collection lives on, but everything below needs the owning
 * brush: the user count on a slot's texture and the unsaved-changes tag both belong to it. */
static BrushCurvePatchTextureSlot *rna_BrushCurvePatchSettings_texture_slot_new(
    ID *id, BrushCurvePatchSettings * /*settings*/)
{
  Brush *br = reinterpret_cast<Brush *>(id);
  if (!ID_IS_EDITABLE(br) || ID_IS_OVERRIDE_LIBRARY(br)) {
    return nullptr;
  }

  BrushCurvePatchTextureSlot *slot = BKE_brush_curve_patch_texture_slot_add(*br);
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
  return slot;
}

static void rna_BrushCurvePatchSettings_texture_slot_remove(ID *id,
                                                            BrushCurvePatchSettings * /*settings*/,
                                                            ReportList *reports,
                                                            PointerRNA *slot_ptr)
{
  Brush *br = reinterpret_cast<Brush *>(id);
  if (!ID_IS_EDITABLE(br) || ID_IS_OVERRIDE_LIBRARY(br)) {
    return;
  }

  BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(slot_ptr->data);
  if (!BKE_brush_curve_patch_texture_slot_remove(*br, *slot)) {
    BKE_reportf(reports,
                RPT_ERROR,
                "Brush '%s' does not contain the given Curve Patch texture slot",
                br->id.name + 2);
    return;
  }

  slot_ptr->invalidate();
  BKE_brush_tag_unsaved_changes(br);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, br);
}

static PointerRNA rna_BrushCurvePatchSettings_texture_active_get(PointerRNA *ptr)
{
  BrushCurvePatchSettings *settings = static_cast<BrushCurvePatchSettings *>(ptr->data);
  BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(
      BLI_findlink(&settings->texture_slots, settings->texture_active_index));
  if (slot == nullptr) {
    return PointerRNA_NULL;
  }
  return RNA_pointer_create_with_parent(*ptr, RNA_BrushCurvePatchTextureSlot, slot);
}

static void rna_BrushCurvePatchSettings_texture_active_set(PointerRNA *ptr,
                                                           PointerRNA value,
                                                           ReportList * /*reports*/)
{
  BrushCurvePatchSettings *settings = static_cast<BrushCurvePatchSettings *>(ptr->data);
  const BrushCurvePatchTextureSlot *slot = static_cast<const BrushCurvePatchTextureSlot *>(
      value.data);
  /* Unlike #Palette::active_color, the index is a UIList index and never negative, so an unset
   * pointer falls back to the first slot rather than to "none". */
  settings->texture_active_index = slot == nullptr ? 0 :
                                                     BLI_findindex(&settings->texture_slots, slot);
}

static void rna_BrushCurvePatchTextureSlot_name_get(PointerRNA *ptr, char *value)
{
  const BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(ptr->data);
  const StringRefNull name = BKE_brush_curve_patch_slot_display_name(*slot);
  BLI_strncpy(value, name.c_str(), name.size() + 1);
}

/* The per-point browse target lives inside an editor session the RNA layer cannot reach, so the
 * two callbacks forward through #bke::BKE_curve_patch_point_texture_hooks -- registered by the
 * sculpt/paint module, null (and the property effectively unset / read-only) when it is not. */
static PointerRNA rna_BrushCurvePatchSettings_point_image_get(PointerRNA *ptr)
{
  using namespace blender::bke;
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  const CurvePatchPointTextureHooks *hooks = BKE_curve_patch_point_texture_hooks;
  Image *image = (hooks != nullptr && hooks->get != nullptr && br != nullptr) ? hooks->get(*br) :
                                                                                nullptr;
  if (image == nullptr) {
    return PointerRNA_NULL;
  }
  return RNA_pointer_create_with_parent(*ptr, RNA_Image, image);
}

static void rna_BrushCurvePatchSettings_point_image_set(PointerRNA *ptr,
                                                        const PointerRNA value,
                                                        ReportList * /*reports*/)
{
  using namespace blender::bke;
  Brush *br = reinterpret_cast<Brush *>(ptr->owner_id);
  const CurvePatchPointTextureHooks *hooks = BKE_curve_patch_point_texture_hooks;
  Image *image = static_cast<Image *>(value.data);
  if (hooks == nullptr || hooks->set == nullptr || br == nullptr || image == nullptr ||
      G_MAIN == nullptr)
  {
    return;
  }
  hooks->set(*G_MAIN, *br, *image);
}

/* -------------------------------------------------------------------- */
/** \name Curve Patch PBR slot channels
 *
 * A PBR-kind slot (`#BRUSH_CURVE_PATCH_SLOT_PBR`) declares the material paint channels it covers
 * through the fixed #BrushCurvePatchSlotChannel array on the slot node, indexed by
 * #eMaterialPaintChannel. The collection exposes that array the same way
 * #rna_BrushMaterialPaint_channels_begin exposes the material paint ones, and a channel's own
 * index is recovered from where it sits inside the owning slot -- which, unlike the material paint
 * case, is not reachable by pointer arithmetic against a single base: the slot has to be FOUND
 * first.
 * \{ */

/** The owning slot and the channel's index inside it, resolved in one pass. A fixed-array
 * collection exposes raw element pointers with no back-pointer, so the BKE lookup
 * `BKE_brush_curve_patch_slot_from_channel` is the single place that recovers both. */
struct RnaCurvePatchSlotChannelRef {
  BrushCurvePatchTextureSlot *slot = nullptr;
  int index = -1;
};

static RnaCurvePatchSlotChannelRef rna_BrushCurvePatchSlotChannel_ref(const PointerRNA *ptr)
{
  RnaCurvePatchSlotChannelRef ref;
  Brush *brush = reinterpret_cast<Brush *>(ptr->owner_id);
  BrushCurvePatchSlotChannel *channel = static_cast<BrushCurvePatchSlotChannel *>(ptr->data);
  if (brush == nullptr || channel == nullptr) {
    return ref;
  }
  ref.slot = BKE_brush_curve_patch_slot_from_channel(*brush, *channel, &ref.index);
  return ref;
}

static int rna_BrushCurvePatchSlotChannel_channel_get_rna(PointerRNA *ptr)
{
  const RnaCurvePatchSlotChannelRef ref = rna_BrushCurvePatchSlotChannel_ref(ptr);
  /* An unresolved channel (a stale pointer to a removed slot) reads as the first channel; the
   * value is only a read-only label then, nothing branches on it. */
  return ref.slot != nullptr ? ref.index : PAINT_MATERIAL_CHANNEL_BASE_COLOR;
}

static void rna_BrushCurvePatchSlotChannel_name_get(PointerRNA *ptr, char *value)
{
  const RnaCurvePatchSlotChannelRef ref = rna_BrushCurvePatchSlotChannel_ref(ptr);
  if (ref.slot == nullptr) {
    value[0] = '\0';
    return;
  }
  const char *ui_name = BKE_paint_material_channel_info(eMaterialPaintChannel(ref.index)).ui_name;
  BLI_strncpy(value, ui_name, strlen(ui_name) + 1);
}

static int rna_BrushCurvePatchSlotChannel_name_length(PointerRNA *ptr)
{
  const RnaCurvePatchSlotChannelRef ref = rna_BrushCurvePatchSlotChannel_ref(ptr);
  if (ref.slot == nullptr) {
    return 0;
  }
  return int(strlen(BKE_paint_material_channel_info(eMaterialPaintChannel(ref.index)).ui_name));
}

/* The generic ID-to-property path walk cannot address collection elements reached through a
 * fixed-array iterator on its own (see #rna_BrushMaterialPaintChannel_path for the same reason).
 */
static std::optional<std::string> rna_BrushCurvePatchSlotChannel_path(const PointerRNA *ptr)
{
  const Brush *brush = reinterpret_cast<const Brush *>(ptr->owner_id);
  const BrushCurvePatchSlotChannel *channel = static_cast<const BrushCurvePatchSlotChannel *>(
      ptr->data);
  if (brush == nullptr || channel == nullptr) {
    return std::nullopt;
  }
  int channel_index = -1;
  if (BKE_brush_curve_patch_slot_from_channel(*brush, *channel, &channel_index) == nullptr) {
    return std::nullopt;
  }
  const int slot_index = BKE_brush_curve_patch_slot_index_from_channel(*brush, *channel);
  if (slot_index == -1) {
    return std::nullopt;
  }
  return fmt::format("curve_patch.texture_slots[{}].channels[{}]", slot_index, channel_index);
}

static void rna_BrushCurvePatchSlotChannel_enabled_set(PointerRNA *ptr, bool value)
{
  const RnaCurvePatchSlotChannelRef ref = rna_BrushCurvePatchSlotChannel_ref(ptr);
  if (ref.slot == nullptr) {
    return;
  }
  BKE_brush_curve_patch_slot_channel_enable(*ref.slot, ref.index, value);
  /* The property's update callback tags the brush and sends the notifier; doing it here as well
   * would notify twice for one assignment. */
}

static PointerRNA rna_BrushCurvePatchSlotChannel_image_get(PointerRNA *ptr)
{
  const RnaCurvePatchSlotChannelRef ref = rna_BrushCurvePatchSlotChannel_ref(ptr);
  if (ref.slot == nullptr) {
    return PointerRNA_NULL;
  }
  Image *image = BKE_brush_curve_patch_slot_image_get(*ref.slot, ref.index);
  if (image == nullptr) {
    return PointerRNA_NULL;
  }
  return RNA_id_pointer_create(&image->id);
}

static void rna_BrushCurvePatchSlotChannel_image_set(PointerRNA *ptr,
                                                     PointerRNA value,
                                                     ReportList * /*reports*/)
{
  const RnaCurvePatchSlotChannelRef ref = rna_BrushCurvePatchSlotChannel_ref(ptr);
  if (ref.slot == nullptr) {
    return;
  }
  Image *image = static_cast<Image *>(value.data);
  BKE_brush_curve_patch_slot_image_set(*ref.slot, ref.index, image);
  /* Same data-space rule the PBR Paint channels apply: a scalar channel's stamp image is raw
   * data, so an sRGB-tagged file must not be silently gamma-decoded into wrong values. Color
   * channels (Base Color, Emission, ...) keep their own space. `G_MAIN` matches the existing
   * `BrushMaterialPaintChannel.source_image` setter, which has no Main to thread through RNA
   * property assignment either. */
  rna_BrushMaterialPaintChannel_source_image_apply_non_color_default(
      G_MAIN, eMaterialPaintChannel(ref.index), image);
  /* Tagging and the notifier come from the property's update callback. */
}

static void rna_BrushCurvePatchTextureSlot_channels_begin(CollectionPropertyIterator *iter,
                                                          PointerRNA *ptr)
{
  BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(ptr->data);
  rna_iterator_array_begin(iter,
                           ptr,
                           slot->channels,
                           sizeof(BrushCurvePatchSlotChannel),
                           ARRAY_SIZE(slot->channels),
                           0,
                           nullptr);
}

static int rna_BrushCurvePatchTextureSlot_channels_length(PointerRNA * /*ptr*/)
{
  return ARRAY_SIZE((static_cast<BrushCurvePatchTextureSlot *>(nullptr))->channels);
}

/** \} */

}  // namespace blender

#else

namespace blender {

static const EnumPropertyItem brush_texture_data_mode_items[] = {
    {BRUSH_TEXTURE_DATA_MODE_NONE,
     "NONE",
     0,
     "Texture as Multiplier",
     "Use texture as intensity modifier (default behavior)"},
    {BRUSH_TEXTURE_DATA_MODE_FACE_SETS_FROM_TEXTURE,
     "FACE_SETS_FROM_TEXTURE",
     0,
     "Face Sets from Texture",
     "Sample texture alpha to determine Face Set ID assignment (binary threshold mode)"},
    {BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE,
     "FACE_SETS_COLOR_FROM_TEXTURE",
     0,
     "Face Sets from Color Texture",
     "Sample RGB texture per face to assign Face Set IDs; alpha texture remains the stroke mask"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem brush_write_color_channel_items[] = {
    {BRUSH_VCOL_CHANNEL_RGB,
     "RGB",
     0,
     "RGB",
     "Write sampled color to Red, Green, and Blue channels"},
    {BRUSH_VCOL_CHANNEL_R, "R", 0, "Red", "Write texture value to Red channel"},
    {BRUSH_VCOL_CHANNEL_G, "G", 0, "Green", "Write texture value to Green channel"},
    {BRUSH_VCOL_CHANNEL_B, "B", 0, "Blue", "Write texture value to Blue channel"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem brush_write_color_mode_items[] = {
    {BRUSH_VCOL_MODE_GRAYSCALE,
     "GRAYSCALE",
     0,
     "Continuous",
     "Blend with mask strength; edges may darken toward the background"},
    {BRUSH_VCOL_MODE_BINARY,
     "BINARY",
     0,
     "Binary",
     "Write full color above threshold; write black below threshold"},
    {BRUSH_VCOL_MODE_MASK,
     "MASK",
     0,
     "Masked",
     "Write full color above threshold; leave existing vertex color below threshold"},
    {BRUSH_VCOL_MODE_DUAL,
     "DUAL",
     0,
     "Dual",
     "Primary Face Set color above threshold; secondary Face Set color below threshold"},
    {0, nullptr, 0, nullptr, nullptr},
};
/* Every kind offered here is read by the stamps: an enum item a user can set but nothing reads
 * would silently stamp nothing. */
static const EnumPropertyItem prop_curve_patch_slot_kind_items[] = {
    {BRUSH_CURVE_PATCH_SLOT_TEXTURE, "TEXTURE", ICON_TEXTURE_DATA, "Texture", "Stamp one texture"},
    {BRUSH_CURVE_PATCH_SLOT_PBR,
     "PBR",
     ICON_IMAGE_DATA,
     "PBR Set",
     "Stamp a set of per-channel images (Base Color, Roughness, Normal, ...) the slot stores"},
    {BRUSH_CURVE_PATCH_SLOT_MATERIAL,
     "MATERIAL",
     ICON_MATERIAL,
     "Material",
     "Stamp the images linked to a material's Principled BSDF inputs, read live from the material"},
    {0, nullptr, 0, nullptr, nullptr},
};

/* Same sizes as #BrushMaterialPaint.source_bake_size. */
static const EnumPropertyItem prop_curve_patch_slot_bake_size_items[] = {
    {256, "SIZE_256", 0, "256", ""},
    {512, "SIZE_512", 0, "512", ""},
    {1024, "SIZE_1024", 0, "1024", ""},
    {2048, "SIZE_2048", 0, "2048", ""},
    {4096, "SIZE_4096", 0, "4096", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

static void rna_def_brush_curve_patch_slot_channel(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCurvePatchSlotChannel", nullptr);
  RNA_def_struct_sdna(srna, "BrushCurvePatchSlotChannel");
  RNA_def_struct_path_func(srna, "rna_BrushCurvePatchSlotChannel_path");
  RNA_def_struct_ui_text(srna,
                         "Curve Patch Slot Channel",
                         "One material paint channel of a PBR-kind Curve Patch texture slot");

  /* Read-only: which row of the channel table this entry configures, so Python can iterate
   * #channels and branch on it instead of hard-coding indices (see the same property on
   * #BrushMaterialPaintChannel). */
  prop = RNA_def_property(srna, "channel", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_material_paint_channel_items);
  RNA_def_property_enum_funcs(
      prop, "rna_BrushCurvePatchSlotChannel_channel_get_rna", nullptr, nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Channel", "Which material paint channel this entry configures");

  prop = RNA_def_property(srna, "name", PROP_STRING, PROP_NONE);
  RNA_def_property_string_funcs(prop,
                                "rna_BrushCurvePatchSlotChannel_name_get",
                                "rna_BrushCurvePatchSlotChannel_name_length",
                                nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Name", "UI name of this material paint channel");
  RNA_def_struct_name_property(srna, prop);

  /* Whether the slot declares this channel. Declaring is intent: an enabled channel without an
   * image is skipped by the stamps and shown as "missing" in the UI, so a half-filled set never
   * paints the brush's own sources by surprise. */
  prop = RNA_def_property(srna, "enabled", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "enabled", 1);
  RNA_def_property_boolean_funcs(prop, nullptr, "rna_BrushCurvePatchSlotChannel_enabled_set");
  RNA_def_property_ui_text(prop, "Enabled", "Stamp this channel from the slot's set");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchTextureSlot_update");

  /* The user picks an #Image; the list's user-count is kept by the setter through the BKE helper,
   * so the drop rows and the Image Browser both assign through here. */
  prop = RNA_def_property(srna, "image", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Image");
  /* Virtual properties (get+set funcs) never get PROP_ID_REFCOUNT auto-set from Image's
   * STRUCT_ID_REFCOUNT; the setter does its own id_us_plus()/id_us_min(), so this must be set
   * explicitly or RNA_property_pointer_set's user-count consistency check asserts. */
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_REFCOUNT);
  RNA_def_property_pointer_funcs(prop,
                                 "rna_BrushCurvePatchSlotChannel_image_get",
                                 "rna_BrushCurvePatchSlotChannel_image_set",
                                 nullptr,
                                 nullptr);
  RNA_def_property_ui_text(prop,
                           "Image",
                           "Image stamped into this channel by every stamp that drew the slot; "
                           "assigning one to a scalar channel also switches it to the Non-Color "
                           "colorspace, as the PBR Paint channel sources do");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchTextureSlot_update");
}

static void rna_def_brush_curve_patch_texture_slot(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCurvePatchTextureSlot", nullptr);
  RNA_def_struct_sdna(srna, "BrushCurvePatchTextureSlot");
  RNA_def_struct_path_func(srna, "rna_BrushCurvePatchTextureSlot_path");
  RNA_def_struct_ui_text(
      srna,
      "Curve Patch Texture Slot",
      "One entry in a brush's Curve Patch texture list: a texture or a PBR set");

  /* What the slot holds. */
  prop = RNA_def_property(srna, "kind", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "kind");
  RNA_def_property_enum_items(prop, prop_curve_patch_slot_kind_items);
  RNA_def_property_ui_text(prop,
                           "Kind",
                           "What this slot stamps: a single texture, or a set of per-channel "
                           "images (a PBR set)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchTextureSlot_material_update");

  prop = RNA_def_property(srna, "material", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "material");
  RNA_def_property_struct_type(prop, "Material");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Material",
                           "Material whose Principled BSDF image inputs are stamped by a Material "
                           "slot; read on every re-stamp");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchTextureSlot_material_update");

  prop = RNA_def_property(srna, "bake_size", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "bake_size");
  RNA_def_property_enum_items(prop, prop_curve_patch_slot_bake_size_items);
  RNA_def_property_ui_text(prop,
                           "Bake Size",
                           "Resolution of the cached bake of the slot's material, used for the "
                           "inputs driven by a node graph rather than a plain image");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchTextureSlot_material_update");

  prop = RNA_def_property(srna, "texture", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "tex");
  RNA_def_property_struct_type(prop, "Texture");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Texture",
                           "Texture stamped for this slot; for a PBR set it doubles as the "
                           "stamp's coverage mask");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchTextureSlot_update");

  /* Fixed DNA array exposed as a collection, same pattern as the material paint channels. */
  prop = RNA_def_property(srna, "channels", PROP_COLLECTION, PROP_NONE);
  RNA_def_property_collection_sdna(prop, nullptr, "channels", "");
  RNA_def_property_struct_type(prop, "BrushCurvePatchSlotChannel");
  RNA_def_property_collection_funcs(prop,
                                    "rna_BrushCurvePatchTextureSlot_channels_begin",
                                    "rna_iterator_array_next",
                                    "rna_iterator_array_end",
                                    "rna_iterator_array_get",
                                    "rna_BrushCurvePatchTextureSlot_channels_length",
                                    nullptr,
                                    nullptr,
                                    nullptr);
  RNA_def_property_ui_text(
      prop, "Channels", "Per-channel images of a PBR set, indexed by material paint channel");

  prop = RNA_def_property(srna, "weight", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "weight");
  RNA_def_property_range(prop, 0.0f, 1000.0f);
  RNA_def_property_ui_range(prop, 0.0f, 10.0f, 0.1f, 3);
  RNA_def_property_ui_text(
      prop, "Weight", "How often this texture is picked, relative to the other slots");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchTextureSlot_update");

  prop = RNA_def_property(srna, "name", PROP_STRING, PROP_NONE);
  RNA_def_property_string_funcs(prop,
                                "rna_BrushCurvePatchTextureSlot_name_get",
                                "rna_BrushCurvePatchTextureSlot_name_length",
                                nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Name", "Name of the slot's texture");
  RNA_def_struct_name_property(srna, prop);
}

/* `brush.curve_patch.texture_slots` -- modelled on `rna_def_palettecolors()`. Without this an
 * add-on can only reach the list through the operators, which act on the brush the CONTEXT makes
 * active and are therefore useless headless or against any other brush. */
static void rna_def_brush_curve_patch_texture_slots(BlenderRNA *brna, PropertyRNA *cprop)
{
  StructRNA *srna;
  PropertyRNA *prop;

  FunctionRNA *func;
  PropertyRNA *parm;

  RNA_def_property_srna(cprop, "BrushCurvePatchTextureSlots");
  srna = RNA_def_struct(brna, "BrushCurvePatchTextureSlots", nullptr);
  /* The functions take the owning #Brush rather than the settings block, because both the user
   * count on a slot's texture and the unsaved-changes tag live on the brush. */
  RNA_def_struct_sdna(srna, "BrushCurvePatchSettings");
  RNA_def_struct_ui_text(
      srna, "Curve Patch Texture Slots", "Collection of Curve Patch texture slots");

  func = RNA_def_function(srna, "new", "rna_BrushCurvePatchSettings_texture_slot_new");
  RNA_def_function_ui_description(func, "Add a texture slot to the Curve Patch texture list");
  RNA_def_function_flag(func, FUNC_USE_SELF_ID);
  parm = RNA_def_pointer(
      func, "slot", "BrushCurvePatchTextureSlot", "", "The newly created texture slot");
  RNA_def_function_return(func, parm);

  func = RNA_def_function(srna, "remove", "rna_BrushCurvePatchSettings_texture_slot_remove");
  RNA_def_function_ui_description(func, "Remove a texture slot from the Curve Patch texture list");
  RNA_def_function_flag(func, FUNC_USE_SELF_ID | FUNC_USE_REPORTS);
  parm = RNA_def_pointer(
      func, "slot", "BrushCurvePatchTextureSlot", "", "The texture slot to remove");
  RNA_def_parameter_flags(parm, PROP_NEVER_NULL, PARM_REQUIRED | PARM_RNAPTR);
  RNA_def_parameter_clear_flags(parm, PROP_THICK_WRAP, ParameterFlag(0));

  prop = RNA_def_property(srna, "active", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushCurvePatchTextureSlot");
  RNA_def_property_pointer_funcs(prop,
                                 "rna_BrushCurvePatchSettings_texture_active_get",
                                 "rna_BrushCurvePatchSettings_texture_active_set",
                                 nullptr,
                                 nullptr);
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Active Texture Slot", "");
}

static void rna_def_brush_curve_patch_settings(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCurvePatchSettings", nullptr);
  RNA_def_struct_sdna(srna, "BrushCurvePatchSettings");
  RNA_def_struct_path_func(srna, "rna_BrushCurvePatchSettings_path");
  RNA_def_struct_ui_text(srna, "Curve Patch Settings", "Curve Patch settings of a brush");

  prop = RNA_def_property(srna, "stamp_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "stamp_mode");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_stamp_mode_items);
  RNA_def_property_ui_text(
      prop, "Stamp Mode", "Whether the patch is one stretched texture or discrete stamps");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "use_swap_axis", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "swap_axis", 1);
  RNA_def_property_ui_text(
      prop, "Swap Axis", "Run the texture's U axis along the control curve's length instead of V");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "stamp_spacing_random", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "stamp_spacing_random");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_range(prop, 0, 100, 1, -1);
  RNA_def_property_ui_text(prop,
                           "Random Spacing",
                           "Randomly shift each stamp along the curve by up to this fraction of "
                           "the stamp spacing (Fill layout only)");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "stamp_flip_x_random", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "stamp_flip_x_random");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_range(prop, 0, 100, 1, -1);
  RNA_def_property_ui_text(prop,
                           "Random Flip X",
                           "Chance in percent that a stamp's texture mirrors horizontally");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "stamp_flip_y_random", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "stamp_flip_y_random");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_range(prop, 0, 100, 1, -1);
  RNA_def_property_ui_text(prop,
                           "Random Flip Y",
                           "Chance in percent that a stamp's texture mirrors vertically");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "stamp_projection", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "stamp_projection");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_stamp_projection_items);
  RNA_def_property_ui_text(
      prop, "Projection", "How each stamp's texture frame is built along the curve");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "stamp_layout", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "stamp_layout");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_stamp_layout_items);
  RNA_def_property_ui_text(
      prop,
      "Stamp Layout",
      "Where the Stamps mode places its stamps: spaced along the curve or one per control point");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "show_point_radius_handles", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "show_point_radius_handles", 1);
  RNA_def_property_ui_text(prop,
                           "Show Radius Handles",
                           "Show handles to edit each point's own stamp size (Points layout only)");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "show_point_strength_handles", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "show_point_strength_handles", 1);
  RNA_def_property_ui_text(
      prop,
      "Show Strength Handles",
      "Show handles to edit each point's own stamp strength (Points layout only)");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "stamp_texture_source", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "stamp_texture_source");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_stamp_texture_source_items);
  RNA_def_property_ui_text(
      prop, "Stamp Textures", "Where the Curve Patch Stamps mode takes its textures from");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "ribbon_texture_source", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "ribbon_texture_source");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_ribbon_texture_source_items);
  RNA_def_property_ui_text(
      prop, "Ribbon Textures", "Where the Curve Patch Ribbon mode takes its textures from");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "length_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "length_mode");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_length_mode_items);
  RNA_def_property_ui_text(
      prop, "Length Mode", "How the texture is mapped along the control curve's length");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "length_repeat", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "length_repeat");
  RNA_def_property_range(prop, 1, 64);
  RNA_def_property_ui_range(prop, 1, 64, 1, -1);
  RNA_def_property_ui_text(
      prop, "Repeats", "Number of times the texture repeats along the curve length");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "radius_interp", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "radius_interp");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_radius_interp_items);
  RNA_def_property_ui_text(prop,
                           "Radius Interpolation",
                           "How the per-point radius transitions between control points");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "end_falloff", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "end_falloff");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_end_falloff_items);
  RNA_def_property_ui_text(
      prop, "End Falloff", "How the relief terminates at the control curve's two ends");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "start_point_shape", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "start_point_shape");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_point_shape_items);
  RNA_def_property_ui_text(prop, "Start Point", "Profile of the relief at the start of the curve");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "end_point_shape", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "end_point_shape");
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_patch_point_shape_items);
  RNA_def_property_ui_text(prop, "End Point", "Profile of the relief at the end of the curve");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  /* Named for what it measures. The DNA field, the core parameter and the UI all call this a
   * percentage; only the RNA identifier used to call it a length. */
  prop = RNA_def_property(srna, "end_falloff_percent", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "end_falloff_percent");
  RNA_def_property_range(prop, 0, 50);
  RNA_def_property_ui_range(prop, 0, 50, 1, -1);
  RNA_def_property_ui_text(prop,
                           "Falloff Length",
                           "Length of the fade at each end of the curve, as a percentage of the "
                           "curve's total length");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "texture_slots", PROP_COLLECTION, PROP_NONE);
  RNA_def_property_collection_sdna(prop, nullptr, "texture_slots", nullptr);
  RNA_def_property_struct_type(prop, "BrushCurvePatchTextureSlot");
  RNA_def_property_ui_text(
      prop, "Curve Patch Textures", "Textures the Curve Patch Stamps mode picks from at random");
  rna_def_brush_curve_patch_texture_slots(brna, prop);

  /* Bounded against the list it indexes: without a range, a value set from Python would send the
   * UI list and every reader looking for a slot that is not there. */
  prop = RNA_def_property(srna, "texture_active_index", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "texture_active_index");
  RNA_def_property_int_funcs(
      prop, nullptr, nullptr, "rna_BrushCurvePatchSettings_texture_active_index_range");
  RNA_def_property_ui_text(prop, "Active Curve Patch Texture", "Index of the active texture slot");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "use_face_set", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "face_set", 1);
  RNA_def_property_ui_text(prop,
                           "Create Face Set",
                           "Assign a new face set to the geometry raised by each Curve Patch or "
                           "Roll stroke");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  /* Virtual (no DNA field): the image the point-texture browse flow targets. An Image, not a
   * Texture: the browse popover assigns the picked image directly, and the editor-side hooks
   * translate that into a per-point texture-slot assignment -- see
   * #bke::CurvePatchPointTextureHooks. A Texture target would make the ID browser wrap-and-retarget
   * the point's slot texture, which silently rewrites the shared Texture List entry. */
  prop = RNA_def_property(srna, "point_image", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Image");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_pointer_funcs(prop,
                                 "rna_BrushCurvePatchSettings_point_image_get",
                                 "rna_BrushCurvePatchSettings_point_image_set",
                                 nullptr,
                                 nullptr);
  RNA_def_property_ui_text(
      prop, "Point Image", "Image drawn by the control point being browsed for");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "texture_start", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "tex_start");
  RNA_def_property_struct_type(prop, "Texture");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "Start Texture", "Texture projected at the start of the control curve");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "texture_middle", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "tex_middle");
  RNA_def_property_struct_type(prop, "Texture");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "Middle Texture", "Texture repeated between the start and end textures");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "texture_end", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "tex_end");
  RNA_def_property_struct_type(prop, "Texture");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "End Texture", "Texture projected at the end of the control curve");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "cap_start_length", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "cap_start_length");
  RNA_def_property_range(prop, 0.0f, 100.0f);
  RNA_def_property_ui_range(prop, 0.0f, 4.0f, 0.1f, 2);
  RNA_def_property_ui_text(
      prop, "Start Length", "Arc length the start texture occupies, in brush diameters");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");

  prop = RNA_def_property(srna, "cap_end_length", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "cap_end_length");
  RNA_def_property_range(prop, 0.0f, 100.0f);
  RNA_def_property_ui_range(prop, 0.0f, 4.0f, 0.1f, 2);
  RNA_def_property_ui_text(
      prop, "End Length", "Arc length the end texture occupies, in brush diameters");
  RNA_def_property_update(prop, 0, "rna_BrushCurvePatchSettings_update");
}

static void rna_def_brush_texture_slot(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  static const EnumPropertyItem prop_mask_paint_map_mode_items[] = {
      {MTEX_MAP_MODE_VIEW, "VIEW_PLANE", 0, "View Plane", ""},
      /* Area Plane is what the PBR strokes project with, so the Mask has to offer it too: the
       * slot follows the same mapping list as the main texture, minus Roll (which needs the
       * stroke-path state the mask sampler does not receive). */
      {MTEX_MAP_MODE_AREA, "AREA_PLANE", 0, "Area Plane", ""},
      {MTEX_MAP_MODE_TILED, "TILED", 0, "Tiled", ""},
      {MTEX_MAP_MODE_3D, "3D", 0, "3D", ""},
      {MTEX_MAP_MODE_RANDOM, "RANDOM", 0, "Random", ""},
      {MTEX_MAP_MODE_STENCIL, "STENCIL", 0, "Stencil", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

#  define TEXTURE_CAPABILITY(prop_name_, ui_name_) \
    prop = RNA_def_property(srna, #prop_name_, PROP_BOOLEAN, PROP_NONE); \
    RNA_def_property_clear_flag(prop, PROP_EDITABLE); \
    RNA_def_property_boolean_funcs(prop, "rna_TextureCapabilities_" #prop_name_ "_get", nullptr); \
    RNA_def_property_ui_text(prop, ui_name_, nullptr)

  srna = RNA_def_struct(brna, "BrushTextureSlot", "TextureSlot");
  RNA_def_struct_sdna(srna, "MTex");
  RNA_def_struct_ui_text(
      srna, "Brush Texture Slot", "Texture slot for textures in a Brush data-block");

  prop = RNA_def_property(srna, "angle", PROP_FLOAT, PROP_ANGLE);
  RNA_def_property_float_funcs(
      prop, "rna_BrushTextureSlot_angle_get", "rna_BrushTextureSlot_angle_set", nullptr);
  RNA_def_property_range(prop, 0, M_PI * 2);
  RNA_def_property_ui_text(prop, "Angle", "Brush texture rotation");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_brush_angle_update");

  prop = RNA_def_property(srna, "map_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "brush_map_mode");
  RNA_def_property_enum_items(prop, rna_enum_brush_texture_slot_map_all_mode_items);
  RNA_def_property_enum_funcs(prop, nullptr, nullptr, "rna_BrushTextureSlot_map_mode_itemf");
  RNA_def_property_ui_text(prop, "Mode", "");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "mask_map_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "brush_map_mode");
  RNA_def_property_enum_items(prop, prop_mask_paint_map_mode_items);
  RNA_def_property_ui_text(prop, "Mode", "");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_rake", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "brush_angle_mode", MTEX_ANGLE_RAKE);
  RNA_def_property_ui_text(prop, "Rake", "");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_random", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "brush_angle_mode", MTEX_ANGLE_RANDOM);
  RNA_def_property_ui_text(prop, "Random", "");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "random_angle", PROP_FLOAT, PROP_ANGLE);
  RNA_def_property_range(prop, 0, M_PI * 2);
  RNA_def_property_ui_text(prop, "Random Angle", "Brush texture random angle");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_preserve_aspect", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_PRESERVE_ASPECT);
  RNA_def_property_ui_text(prop,
                           "Preserve Aspect",
                           "Preserve image aspect ratio for image textures "
                           "in non-stencil mapping modes");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_flip_x", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_FLIP_X);
  RNA_def_property_ui_text(prop, "Flip X", "Mirror the texture horizontally on every stamp");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_flip_y", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_FLIP_Y);
  RNA_def_property_ui_text(prop, "Flip Y", "Mirror the texture vertically on every stamp");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_random_flip_x", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_FLIP_X_RANDOM);
  RNA_def_property_ui_text(prop,
                           "Random Flip X",
                           "Randomly mirror the texture horizontally per stamp, 50% chance");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_random_flip_y", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_FLIP_Y_RANDOM);
  RNA_def_property_ui_text(prop,
                           "Random Flip Y",
                           "Randomly mirror the texture vertically per stamp, 50% chance");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_stencil_tile_x", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_STENCIL_TILE_X);
  RNA_def_property_ui_text(prop,
                           "Stencil Tile X",
                           "Repeat the stencil horizontally past its bounds instead of cutting "
                           "off (Substance Painter-like Stencil Tiling)");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  prop = RNA_def_property(srna, "use_stencil_tile_y", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mapping_flags", MTEX_MAPPING_STENCIL_TILE_Y);
  RNA_def_property_ui_text(prop,
                           "Stencil Tile Y",
                           "Repeat the stencil vertically past its bounds instead of cutting off");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_TextureSlot_update");

  TEXTURE_CAPABILITY(has_texture_angle_source, "Has Texture Angle Source");
  TEXTURE_CAPABILITY(has_random_texture_angle, "Has Random Texture Angle");
  TEXTURE_CAPABILITY(has_texture_angle, "Has Texture Angle Source");

#  undef TEXTURE_CAPABILITY
}

static void rna_def_sculpt_capabilities(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCapabilitiesSculpt", nullptr);
  RNA_def_struct_sdna(srna, "Brush");
  RNA_def_struct_nested(brna, srna, "Brush");
  RNA_def_struct_ui_text(srna,
                         "Sculpt Capabilities",
                         "Read-only indications of which brush operations "
                         "are supported by the current sculpt tool");

#  define SCULPT_BRUSH_CAPABILITY(prop_name_, ui_name_) \
    prop = RNA_def_property(srna, #prop_name_, PROP_BOOLEAN, PROP_NONE); \
    RNA_def_property_clear_flag(prop, PROP_EDITABLE); \
    RNA_def_property_boolean_funcs( \
        prop, "rna_BrushCapabilitiesSculpt_" #prop_name_ "_get", nullptr); \
    RNA_def_property_ui_text(prop, ui_name_, nullptr)

  SCULPT_BRUSH_CAPABILITY(has_accumulate, "Has Accumulate");
  SCULPT_BRUSH_CAPABILITY(has_auto_smooth, "Has Auto Smooth");
  SCULPT_BRUSH_CAPABILITY(has_normal_radius, "Has Normal Radius");
  SCULPT_BRUSH_CAPABILITY(has_hardness, "Has Hardness");
  SCULPT_BRUSH_CAPABILITY(has_topology_rake, "Has Topology Rake");
  SCULPT_BRUSH_CAPABILITY(has_height, "Has Height");
  SCULPT_BRUSH_CAPABILITY(has_plane_depth, "Has Plane Depth");
  SCULPT_BRUSH_CAPABILITY(has_plane_height, "Has Plane Height");
  SCULPT_BRUSH_CAPABILITY(has_jitter, "Has Jitter");
  SCULPT_BRUSH_CAPABILITY(has_normal_weight, "Has Crease/Pinch Factor");
  SCULPT_BRUSH_CAPABILITY(has_rake_factor, "Has Rake Factor");
  SCULPT_BRUSH_CAPABILITY(has_persistence, "Has Persistence");
  SCULPT_BRUSH_CAPABILITY(has_pinch_factor, "Has Pinch Factor");
  SCULPT_BRUSH_CAPABILITY(has_plane_offset, "Has Plane Offset");
  SCULPT_BRUSH_CAPABILITY(has_random_texture_angle, "Has Random Texture Angle");
  SCULPT_BRUSH_CAPABILITY(has_sculpt_plane, "Has Sculpt Plane");
  SCULPT_BRUSH_CAPABILITY(has_color, "Has Color");
  SCULPT_BRUSH_CAPABILITY(has_secondary_color, "Has Secondary Color");
  SCULPT_BRUSH_CAPABILITY(has_face_set_texture, "Has Face Sets From Texture");
  SCULPT_BRUSH_CAPABILITY(has_smooth_stroke, "Has Smooth Stroke");
  SCULPT_BRUSH_CAPABILITY(has_space_attenuation, "Has Space Attenuation");
  SCULPT_BRUSH_CAPABILITY(has_strength_pressure, "Has Strength Pressure");
  SCULPT_BRUSH_CAPABILITY(has_size_pressure, "Has Size Pressure");
  SCULPT_BRUSH_CAPABILITY(has_auto_smooth_pressure, "Has Auto-Smooth Pressure");
  SCULPT_BRUSH_CAPABILITY(has_hardness_pressure, "Has Hardness Pressure");
  SCULPT_BRUSH_CAPABILITY(has_direction, "Has Direction");
  SCULPT_BRUSH_CAPABILITY(has_gravity, "Has Gravity");
  SCULPT_BRUSH_CAPABILITY(has_tilt, "Has Tilt");
  SCULPT_BRUSH_CAPABILITY(has_dyntopo, "Has Dyntopo");

#  undef SCULPT_CAPABILITY
}

static void rna_def_brush_capabilities(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCapabilities", nullptr);
  RNA_def_struct_sdna(srna, "Brush");
  RNA_def_struct_nested(brna, srna, "Brush");
  RNA_def_struct_ui_text(
      srna, "Brush Capabilities", "Read-only indications of supported operations");

#  define BRUSH_CAPABILITY(prop_name_, ui_name_) \
    prop = RNA_def_property(srna, #prop_name_, PROP_BOOLEAN, PROP_NONE); \
    RNA_def_property_clear_flag(prop, PROP_EDITABLE); \
    RNA_def_property_boolean_funcs(prop, "rna_BrushCapabilities_" #prop_name_ "_get", nullptr); \
    RNA_def_property_ui_text(prop, ui_name_, nullptr)

  BRUSH_CAPABILITY(has_overlay, "Has Overlay");
  BRUSH_CAPABILITY(has_random_texture_angle, "Has Random Texture Angle");
  BRUSH_CAPABILITY(has_spacing, "Has Spacing");
  BRUSH_CAPABILITY(has_smooth_stroke, "Has Smooth Stroke");

#  undef BRUSH_CAPABILITY
}

static void rna_def_image_paint_capabilities(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCapabilitiesImagePaint", nullptr);
  RNA_def_struct_sdna(srna, "Brush");
  RNA_def_struct_nested(brna, srna, "Brush");
  RNA_def_struct_ui_text(
      srna, "Image Paint Capabilities", "Read-only indications of supported operations");

#  define IMAPAINT_BRUSH_CAPABILITY(prop_name_, ui_name_) \
    prop = RNA_def_property(srna, #prop_name_, PROP_BOOLEAN, PROP_NONE); \
    RNA_def_property_clear_flag(prop, PROP_EDITABLE); \
    RNA_def_property_boolean_funcs( \
        prop, "rna_BrushCapabilitiesImagePaint_" #prop_name_ "_get", nullptr); \
    RNA_def_property_ui_text(prop, ui_name_, nullptr)

  IMAPAINT_BRUSH_CAPABILITY(has_accumulate, "Has Accumulate");
  IMAPAINT_BRUSH_CAPABILITY(has_space_attenuation, "Has Space Attenuation");
  IMAPAINT_BRUSH_CAPABILITY(has_radius, "Has Radius");
  IMAPAINT_BRUSH_CAPABILITY(has_color, "Has Color");

#  undef IMAPAINT_BRUSH_CAPABILITY
}

static void rna_def_vertex_paint_capabilities(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCapabilitiesVertexPaint", nullptr);
  RNA_def_struct_sdna(srna, "Brush");
  RNA_def_struct_nested(brna, srna, "Brush");
  RNA_def_struct_ui_text(
      srna, "Vertex Paint Capabilities", "Read-only indications of supported operations");

#  define VPAINT_BRUSH_CAPABILITY(prop_name_, ui_name_) \
    prop = RNA_def_property(srna, #prop_name_, PROP_BOOLEAN, PROP_NONE); \
    RNA_def_property_clear_flag(prop, PROP_EDITABLE); \
    RNA_def_property_boolean_funcs( \
        prop, "rna_BrushCapabilitiesVertexPaint_" #prop_name_ "_get", nullptr); \
    RNA_def_property_ui_text(prop, ui_name_, nullptr)

  VPAINT_BRUSH_CAPABILITY(has_color, "Has Color");

#  undef VPAINT_BRUSH_CAPABILITY
}

static void rna_def_weight_paint_capabilities(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCapabilitiesWeightPaint", nullptr);
  RNA_def_struct_sdna(srna, "Brush");
  RNA_def_struct_nested(brna, srna, "Brush");
  RNA_def_struct_ui_text(
      srna, "Weight Paint Capabilities", "Read-only indications of supported operations");

#  define WPAINT_BRUSH_CAPABILITY(prop_name_, ui_name_) \
    prop = RNA_def_property(srna, #prop_name_, PROP_BOOLEAN, PROP_NONE); \
    RNA_def_property_clear_flag(prop, PROP_EDITABLE); \
    RNA_def_property_boolean_funcs( \
        prop, "rna_BrushCapabilitiesWeightPaint_" #prop_name_ "_get", nullptr); \
    RNA_def_property_ui_text(prop, ui_name_, nullptr)

  WPAINT_BRUSH_CAPABILITY(has_weight, "Has Weight");

#  undef WPAINT_BRUSH_CAPABILITY
}

static void rna_def_gpencil_options(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  /* modes */
  static const EnumPropertyItem gppaint_mode_types_items[] = {
      {GPPAINT_MODE_STROKE,
       "STROKE",
       ICON_GP_DRAW_STROKE,
       "Stroke",
       "Painting affects only strokes, not fills"},
      {GPPAINT_MODE_FILL,
       "FILL",
       ICON_GP_DRAW_FILL,
       "Fill",
       "Painting affects only fills, not strokes"},
      {GPPAINT_MODE_BOTH,
       "BOTH",
       ICON_GP_DRAW_BOTH,
       "Both",
       "Painting affects both strokes and fills"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem rna_enum_gpencil_brush_caps_types_items[] = {
      {GP_STROKE_CAP_ROUND, "ROUND", ICON_GP_CAPS_ROUND, "Round", ""},
      {GP_STROKE_CAP_FLAT, "FLAT", ICON_GP_CAPS_FLAT, "Flat", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem rna_enum_gpencil_brush_stroke_type_items[] = {
      {GP_BRUSH_USE_STROKE, "STROKE", ICON_GP_DRAW_STROKE, "Stroke", ""},
      {GP_BRUSH_USE_FILL, "FILL", ICON_GP_DRAW_FILL, "Fill", ""},
      {GP_BRUSH_USE_FILL | GP_BRUSH_USE_STROKE, "BOTH", ICON_GP_DRAW_BOTH, "Both", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  srna = RNA_def_struct(brna, "BrushGpencilSettings", nullptr);
  RNA_def_struct_sdna(srna, "BrushGpencilSettings");
  RNA_def_struct_path_func(srna, "rna_BrushGpencilSettings_path");
  RNA_def_struct_ui_text(srna, "Grease Pencil Brush Settings", "Settings for Grease Pencil brush");

  /* Strength factor for new strokes */
  prop = RNA_def_property(srna, "pen_strength", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "draw_strength");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop, "Strength", "Color strength for new strokes (affect alpha factor of color)");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Jitter factor for new strokes */
  prop = RNA_def_property(srna, "pen_jitter", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "draw_jitter");
  RNA_def_property_range(prop, 0.0f, 100.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop, "Jitter", "Jitter factor of brush radius for new strokes");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Randomness factor for pressure */
  prop = RNA_def_property(srna, "random_pressure", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "draw_random_press");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Pressure Randomness", "Randomness factor for pressure in new strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Randomness factor for strength */
  prop = RNA_def_property(srna, "random_strength", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "draw_random_strength");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Strength Randomness", "Randomness factor strength in new strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Angle when brush is full size */
  prop = RNA_def_property(srna, "angle", PROP_FLOAT, PROP_ANGLE);
  RNA_def_property_float_sdna(prop, nullptr, "draw_angle");
  RNA_def_property_range(prop, -M_PI_2, M_PI_2);
  RNA_def_property_ui_text(prop,
                           "Angle",
                           "Direction of the stroke at which brush gives maximal thickness "
                           "(0" BLI_STR_UTF8_DEGREE_SIGN " for horizontal)");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Factor to change brush size depending of angle */
  prop = RNA_def_property(srna, "angle_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "draw_angle_factor");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Angle Factor",
      "Reduce brush thickness by this factor when stroke is perpendicular to 'Angle' direction");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Smoothing factor for new strokes */
  prop = RNA_def_property(srna, "pen_smooth_factor", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "draw_smoothfac");
  RNA_def_property_range(prop, 0.0, 2.0);
  RNA_def_property_ui_range(prop, 0.0, 1.0, 10, 3);
  RNA_def_property_ui_text(
      prop,
      "Smooth",
      "Amount of smoothing to apply after finish newly created strokes, to reduce jitter/noise");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_AMOUNT);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Iterations of the Smoothing factor */
  prop = RNA_def_property(srna, "pen_smooth_steps", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "draw_smoothlvl");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_text(prop, "Iterations", "Number of times to smooth newly created strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Subdivision level for new strokes */
  prop = RNA_def_property(srna, "pen_subdivision_steps", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "draw_subdivide");
  RNA_def_property_range(prop, 0, 3);
  RNA_def_property_ui_text(
      prop,
      "Subdivision Steps",
      "Number of times to subdivide newly created strokes, for less jagged strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Simplify factor */
  prop = RNA_def_property(srna, "simplify_factor", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "simplify_f");
  RNA_def_property_range(prop, 0, 100.0);
  RNA_def_property_ui_range(prop, 0, 100.0, 1.0f, 3);
  RNA_def_property_ui_text(prop, "Simplify", "Factor of Simplify using adaptive algorithm");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "simplify_pixel_threshold", PROP_FLOAT, PROP_PIXEL);
  RNA_def_property_float_sdna(prop, nullptr, "simplify_px");
  RNA_def_property_range(prop, 0, 10.0);
  RNA_def_property_ui_range(prop, 0, 10.0, 1.0f, 1);
  RNA_def_property_ui_text(
      prop,
      "Simplify",
      "Threshold in screen space used for the simplify algorithm. Points within this threshold "
      "are treated as if they were in a straight line.");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Curves for pressure */
  prop = RNA_def_property(srna, "curve_sensitivity", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_sensitivity");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Curve Sensitivity", "Curve used for the sensitivity");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_strength", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_strength");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Curve Strength", "Curve used for the strength");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_jitter", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_jitter");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Curve Jitter", "Curve used for the jitter effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_random_pressure", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_pressure");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_random_strength", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_strength");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_random_uv", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_uv");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_random_hue", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_hue");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_random_saturation", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_saturation");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_random_value", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_value");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Fill threshold for transparency. */
  prop = RNA_def_property(srna, "fill_threshold", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "fill_threshold");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Threshold", "Threshold to consider color transparent for filling");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* fill factor size */
  prop = RNA_def_property(srna, "fill_factor", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "fill_factor");
  RNA_def_property_range(prop, GPENCIL_MIN_FILL_FAC, GPENCIL_MAX_FILL_FAC);
  RNA_def_property_ui_text(
      prop,
      "Precision",
      "Factor for fill boundary accuracy, higher values are more accurate but slower");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* fill simplify steps */
  prop = RNA_def_property(srna, "fill_simplify_level", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "fill_simplylvl");
  RNA_def_property_range(prop, 0, 10);
  RNA_def_property_ui_text(
      prop, "Simplify", "Number of simplify steps (large values reduce fill accuracy)");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "uv_random", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "uv_random");
  RNA_def_property_range(prop, 0.0, 1.0);
  RNA_def_property_ui_text(prop, "UV Random", "Random factor for auto-generated UV rotation");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* gradient control */
  prop = RNA_def_property(srna, "hardness", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "hardness");
  RNA_def_property_range(prop, 0.001f, 1.0f);
  RNA_def_property_float_default(prop, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Hardness",
      "Gradient from the center of Dot and Box strokes (set to 1 for a solid stroke)");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* gradient shape ratio */
  prop = RNA_def_property(srna, "aspect", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_float_sdna(prop, nullptr, "aspect_ratio");
  RNA_def_property_array(prop, 2);
  RNA_def_property_range(prop, 0.01f, 1.0f);
  RNA_def_property_float_default(prop, 1.0f);
  RNA_def_property_ui_text(prop, "Aspect", "");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "input_samples", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "input_samples");
  RNA_def_property_range(prop, 0, GP_MAX_INPUT_SAMPLES);
  RNA_def_property_ui_text(
      prop,
      "Input Samples",
      "Generated intermediate points for very fast mouse movements (Set to 0 to disable)");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* active smooth factor while drawing */
  prop = RNA_def_property(srna, "active_smooth_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "active_smooth");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop, "Active Smooth", "Amount of smoothing while drawing");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "eraser_strength_factor", PROP_FLOAT, PROP_PERCENTAGE);
  RNA_def_property_float_sdna(prop, nullptr, "era_strength_f");
  RNA_def_property_range(prop, 0.0, 100.0);
  RNA_def_property_ui_range(prop, 0.0, 100.0, 10, 1);
  RNA_def_property_ui_text(prop, "Affect Stroke Strength", "Amount of erasing for strength");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "eraser_thickness_factor", PROP_FLOAT, PROP_PERCENTAGE);
  RNA_def_property_float_sdna(prop, nullptr, "era_thickness_f");
  RNA_def_property_range(prop, 0.0, 100.0);
  RNA_def_property_ui_range(prop, 0.0, 100.0, 10, 1);
  RNA_def_property_ui_text(prop, "Affect Stroke Thickness", "Amount of erasing for thickness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Mode type. */
  prop = RNA_def_property(srna, "vertex_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "vertex_mode");
  RNA_def_property_enum_items(prop, gppaint_mode_types_items);
  RNA_def_property_ui_text(prop, "Mode Type", "Defines how vertex color affect to the strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Vertex Color mix factor. */
  prop = RNA_def_property(srna, "vertex_color_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "vertex_factor");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_ui_text(
      prop, "Vertex Color Factor", "Factor used to mix vertex color to get final color");
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Hue randomness. */
  prop = RNA_def_property(srna, "random_hue_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "random_hue");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_ui_text(prop, "Hue", "Random factor to modify original hue");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));

  /* Saturation randomness. */
  prop = RNA_def_property(srna, "random_saturation_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "random_saturation");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_ui_text(prop, "Saturation", "Random factor to modify original saturation");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Value randomness. */
  prop = RNA_def_property(srna, "random_value_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "random_value");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_ui_text(prop, "Value", "Random factor to modify original value");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Factor to extend stroke extremes in Fill brush. */
  prop = RNA_def_property(srna, "extend_stroke_factor", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "fill_extend_fac");
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.0, 10.0f, 0.1, 2);
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_ui_text(
      prop, "Closure Size", "Strokes end extension for closing gaps, use zero to disable");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_extend_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "fill_extend_mode");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_fill_extend_modes_items);
  RNA_def_property_ui_text(
      prop, "Closure Mode", "Types of stroke extensions used for closing gaps");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Number of pixels to dilate fill area. Negative values contract the filled area. */
  prop = RNA_def_property(srna, "dilate", PROP_INT, PROP_PIXEL);
  RNA_def_property_int_sdna(prop, nullptr, "dilate_pixels");
  RNA_def_property_range(prop, -40, 40);
  RNA_def_property_int_default(prop, 1);
  RNA_def_property_ui_text(
      prop, "Dilate/Contract", "Number of pixels to expand or contract fill area");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  /* Factor to determine outline external perimeter thickness. */
  prop = RNA_def_property(srna, "outline_thickness_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "outline_fac");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_ui_text(
      prop, "Thickness", "Thickness of the outline stroke relative to current brush thickness");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Threshold distance for converting curve types. */
  prop = RNA_def_property(srna, "conversion_threshold", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "conversion_threshold");
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_float_default(prop, 0.001f);
  RNA_def_property_ui_text(prop, "Threshold", "Threshold distance between points for conversion");
  RNA_def_parameter_clear_flags(prop, PROP_ANIMATABLE, ParameterFlag(0));
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  /* Flags */
  prop = RNA_def_property(srna, "use_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_USE_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use tablet pressure");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_strength_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_USE_STRENGTH_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Use Pressure Strength", "Use tablet pressure for color strength");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_jitter_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_USE_JITTER_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure Jitter", "Use tablet pressure for jitter");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_stroke_random_hue", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_HUE_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_stroke_random_sat", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_SAT_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_stroke_random_val", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_VAL_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_stroke_random_radius", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_PRESS_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_stroke_random_strength", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_STRENGTH_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_stroke_random_uv", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_UV_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_random_press_hue", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_HUE_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_random_press_sat", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_SAT_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_random_press_val", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_VAL_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_random_press_radius", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_PRESSURE_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_random_press_strength", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_STRENGTH_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_random_press_uv", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", GP_BRUSH_USE_UV_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "stroke_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "flag2");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_brush_stroke_type_items);
  RNA_def_property_ui_text(prop, "Stroke Mode", "Mode to use when creating strokes");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_settings_stabilizer", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_STABILIZE_MOUSE);
  RNA_def_property_boolean_default(prop, true);
  RNA_def_property_ui_text(prop,
                           "Use Stabilizer",
                           "Draw lines with a delay to allow smooth strokes (press Shift key to "
                           "override while drawing)");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "eraser_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "eraser_mode");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_brush_eraser_modes_items);
  RNA_def_property_ui_text(prop, "Mode", "Eraser Mode");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "caps_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "caps_type");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_brush_caps_types_items);
  RNA_def_property_ui_text(prop, "Caps Type", "The shape of the start and end of the stroke");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_draw_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "fill_draw_mode");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_fill_draw_modes_items);
  RNA_def_property_ui_text(prop, "Mode", "Mode to draw boundary limits");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_layer_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "fill_layer_mode");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_fill_layers_modes_items);
  RNA_def_property_ui_text(prop, "Layer Mode", "Layers used as boundaries");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_direction", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "fill_direction");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_fill_direction_items);
  RNA_def_property_ui_text(prop, "Direction", "Direction of the fill");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_solver", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "fill_solver");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_fill_solver_items);
  RNA_def_property_ui_text(prop, "Fill Solver", "Method used for when filling");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_gap_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Gap Detection Factor",
                           "The sensitivity of the gap detection. Higher values results in more "
                           "gaps detected and as such can create smaller fills");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "pin_draw_mode", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_GPencilBrush_pin_mode_get", "rna_GPencilBrush_pin_mode_set");
  RNA_def_property_ui_icon(prop, ICON_UNPINNED, 1);
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_GPencilBrush_pin_mode_update");
  RNA_def_property_ui_text(prop, "Pin Mode", "Pin the mode to the brush");

  prop = RNA_def_property(srna, "brush_draw_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "brush_draw_mode");
  RNA_def_property_enum_items(prop, rna_enum_gpencil_brush_modes_items);
  RNA_def_property_ui_text(prop, "Mode", "Preselected mode when using this brush");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_trim", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_TRIM_STROKE);
  RNA_def_property_boolean_default(prop, false);
  RNA_def_property_ui_text(prop, "Trim Stroke Ends", "Trim intersecting stroke ends");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_settings_outline", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_OUTLINE_STROKE);
  RNA_def_property_boolean_default(prop, false);
  RNA_def_property_ui_text(prop, "Outline", "Convert stroke to outline");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_edit_position", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "sculpt_mode_flag", GP_SCULPT_FLAGMODE_APPLY_POSITION);
  RNA_def_property_ui_text(prop, "Affect Position", "The brush affects the position of the point");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_SCENE | ND_TOOLSETTINGS, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_edit_strength", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "sculpt_mode_flag", GP_SCULPT_FLAGMODE_APPLY_STRENGTH);
  RNA_def_property_ui_text(
      prop, "Affect Strength", "The brush affects the color strength of the point");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_SCENE | ND_TOOLSETTINGS, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_edit_thickness", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "sculpt_mode_flag", GP_SCULPT_FLAGMODE_APPLY_THICKNESS);
  RNA_def_property_ui_text(
      prop, "Affect Thickness", "The brush affects the thickness of the point");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_SCENE | ND_TOOLSETTINGS, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_edit_uv", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "sculpt_mode_flag", GP_SCULPT_FLAGMODE_APPLY_UV);
  RNA_def_property_ui_text(prop, "Affect UV", "The brush affects the UV rotation of the point");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_SCENE | ND_TOOLSETTINGS, "rna_BrushGpencilSettings_update");

  /* Material */
  prop = RNA_def_property(srna, "material", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Material");
  RNA_def_property_pointer_funcs(
      prop, nullptr, nullptr, nullptr, "rna_BrushGpencilSettings_material_poll");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_SELF_CHECK | PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(prop, "Material", "Material used for strokes drawn using this brush");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_Brush_material_update");

  /* Secondary Material */
  prop = RNA_def_property(srna, "material_alt", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Material");
  RNA_def_property_pointer_funcs(
      prop, nullptr, nullptr, nullptr, "rna_BrushGpencilSettings_material_poll");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_SELF_CHECK | PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(prop, "Material", "Material used for secondary uses for this brush");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_GPENCIL | ND_DATA, "rna_Brush_material_update");

  prop = RNA_def_property(srna, "show_fill_boundary", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_SHOW_HELPLINES);
  RNA_def_property_boolean_default(prop, true);
  RNA_def_property_ui_text(prop, "Show Lines", "Show help lines for filling to see boundaries");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "show_fill_extend", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_SHOW_EXTENDLINES);
  RNA_def_property_boolean_default(prop, true);
  RNA_def_property_ui_text(prop, "Visual Aids", "Show help lines for stroke extension");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_collide_strokes", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_STROKE_COLLIDE);
  RNA_def_property_boolean_default(prop, false);
  RNA_def_property_ui_text(
      prop, "Strokes Collision", "Check if extend lines collide with strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "show_fill", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_negative_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_HIDE);
  RNA_def_property_ui_text(
      prop, "Show Fill", "Show transparent lines to use as boundary for filling");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_auto_remove_fill_guides", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_AUTO_REMOVE_FILL_GUIDES);
  RNA_def_property_boolean_default(prop, true);
  RNA_def_property_ui_text(prop,
                           "Auto-Remove Fill Guides",
                           "Automatically remove fill guide strokes after fill operation");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "fill_internal_gaps", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_INTERNAL_GAPS);
  RNA_def_property_boolean_default(prop, false);
  RNA_def_property_ui_text(prop, "Internal Gaps", "Stop at internal gaps");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "curve_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_curves_type_items);
  RNA_def_property_ui_text(prop, "Curve Type", "Type of curves");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_OPERATOR_DEFAULT);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_fill_limit", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_FILL_FIT_DISABLE);
  RNA_def_property_boolean_default(prop, true);
  RNA_def_property_ui_text(prop, "Limit to Viewport", "Fill only visible areas in viewport");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_settings_postprocess", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_GROUP_SETTINGS);
  RNA_def_property_ui_text(
      prop, "Use Post-Process Settings", "Additional post processing options for new strokes");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_settings_random", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_GROUP_RANDOM);
  RNA_def_property_ui_text(prop, "Random Settings", "Random brush settings");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_material_pin", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_MATERIAL_PINNED);
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_icon(prop, ICON_UNPINNED, 1);
  RNA_def_property_ui_text(prop, "Pin Material", "Keep material assigned to brush");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(
      prop, NC_GPENCIL | ND_DATA, "rna_BrushGpencilSettings_use_material_pin_update");

  prop = RNA_def_property(srna, "show_lasso", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_negative_sdna(prop, nullptr, "flag", GP_BRUSH_DISSABLE_LASSO);
  RNA_def_property_ui_text(prop, "Show Lasso", "Display fill color while drawing the stroke");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_occlude_eraser", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_OCCLUDE_ERASER);
  RNA_def_property_ui_text(prop, "Occlude Eraser", "Erase only strokes visible and not occluded");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_keep_caps_eraser", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_ERASER_KEEP_CAPS);
  RNA_def_property_ui_text(
      prop, "Keep Caps", "Keep the caps as they are and don't flatten them when erasing");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");

  prop = RNA_def_property(srna, "use_active_layer_only", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", GP_BRUSH_ACTIVE_LAYER_ONLY);
  RNA_def_property_ui_text(prop, "Active Layer", "Only edit the active layer of the object");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_BrushGpencilSettings_update");
}

static void rna_def_curves_sculpt_options(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  static const EnumPropertyItem density_mode_items[] = {
      {BRUSH_CURVES_SCULPT_DENSITY_MODE_AUTO,
       "AUTO",
       ICON_AUTO,
       "Auto",
       "Either add or remove curves depending on the minimum distance of the curves under the "
       "cursor"},
      {BRUSH_CURVES_SCULPT_DENSITY_MODE_ADD,
       "ADD",
       ICON_ADD,
       "Add",
       "Add new curves between existing curves, taking the minimum distance into account"},
      {BRUSH_CURVES_SCULPT_DENSITY_MODE_REMOVE,
       "REMOVE",
       ICON_REMOVE,
       "Remove",
       "Remove curves whose root points are too close"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  srna = RNA_def_struct(brna, "BrushCurvesSculptSettings", nullptr);
  RNA_def_struct_path_func(srna, "rna_BrushCurvesSculptSettings_path");
  RNA_def_struct_sdna(srna, "BrushCurvesSculptSettings");
  RNA_def_struct_ui_text(srna, "Curves Sculpt Brush Settings", "");

  prop = RNA_def_property(srna, "add_amount", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 1, INT32_MAX);
  RNA_def_property_ui_text(prop, "Count", "Number of curves added by the Add brush");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "points_per_curve", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 2, INT32_MAX);
  RNA_def_property_ui_text(
      prop, "Points per Curve", "Number of control points in a newly added curve");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "use_uniform_scale", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_CURVES_SCULPT_FLAG_SCALE_UNIFORM);
  RNA_def_property_ui_text(prop,
                           "Scale Uniform",
                           "Grow or shrink curves by changing their size uniformly instead of "
                           "using trimming or extrapolation");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "minimum_length", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_text(
      prop, "Minimum Length", "Avoid shrinking curves shorter than this length");

  prop = RNA_def_property(srna, "use_length_interpolate", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "flag", BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_LENGTH);
  RNA_def_property_ui_text(
      prop, "Interpolate Length", "Use length of the curves in close proximity");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "use_radius_interpolate", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "flag", BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_RADIUS);
  RNA_def_property_boolean_default(prop, true);
  RNA_def_property_ui_text(
      prop, "Interpolate Radius", "Use radius of the curves in close proximity");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "use_point_count_interpolate", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "flag", BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_POINT_COUNT);
  RNA_def_property_ui_text(prop,
                           "Interpolate Point Count",
                           "Use the number of points from the curves in close proximity");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "use_shape_interpolate", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_SHAPE);
  RNA_def_property_ui_text(
      prop, "Interpolate Shape", "Use shape of the curves in close proximity");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "curve_length", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_range(prop, 0.0, FLT_MAX);
  RNA_def_property_ui_text(
      prop,
      "Curve Length",
      "Length of newly added curves when it is not interpolated from other curves");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "minimum_distance", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.0, 1000.0f, 0.001, 2);
  RNA_def_property_ui_text(
      prop, "Minimum Distance", "Goal distance between curve roots for the Density brush");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "curve_radius", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_range(prop, 0.0, FLT_MAX);
  RNA_def_property_float_default(prop, 0.01f);
  RNA_def_property_ui_range(prop, 0.0, 1000.0f, 0.001, 2);
  RNA_def_property_ui_text(
      prop,
      "Curve Radius",
      "Radius of newly added curves when it is not interpolated from other curves");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "density_add_attempts", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 0, INT32_MAX);
  RNA_def_property_ui_text(
      prop, "Density Add Attempts", "How many times the Density brush tries to add a new curve");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "density_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, density_mode_items);
  RNA_def_property_ui_text(
      prop, "Density Mode", "Determines whether the brush adds or removes curves");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_OPERATOR_DEFAULT);
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");

  prop = RNA_def_property(srna, "curve_parameter_falloff", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop,
                           "Curve Parameter Falloff",
                           "Falloff that is applied from the tip to the root of each curve");
  RNA_def_property_update(prop, 0, "rna_BrushCurvesSculptSettings_update");
}

static void rna_def_brush_mask_correction(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  static const EnumPropertyItem prop_mask_correction_channel_items[] = {
      {BRUSH_MASK_CORRECTION_CHANNEL_LUMINANCE,
       "LUMINANCE",
       0,
       "Luminance",
       "Rec.709 luminance of the sampled texel"},
      {BRUSH_MASK_CORRECTION_CHANNEL_RED, "RED", 0, "Red", "Red component of the sampled texel"},
      {BRUSH_MASK_CORRECTION_CHANNEL_GREEN,
       "GREEN",
       0,
       "Green",
       "Green component of the sampled texel"},
      {BRUSH_MASK_CORRECTION_CHANNEL_BLUE,
       "BLUE",
       0,
       "Blue",
       "Blue component of the sampled texel"},
      {BRUSH_MASK_CORRECTION_CHANNEL_ALPHA,
       "ALPHA",
       0,
       "Alpha",
       "Alpha component of the sampled texel"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_mask_correction_blur_shape_items[] = {
      {BRUSH_MASK_CORRECTION_BLUR_GAUSSIAN, "GAUSSIAN", 0, "Gaussian", "Gaussian blur"},
      {BRUSH_MASK_CORRECTION_BLUR_BOX, "BOX", 0, "Box", "Box blur"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_mask_correction_morph_mode_items[] = {
      {BRUSH_MASK_CORRECTION_MORPH_ERODE,
       "ERODE",
       0,
       "Erode",
       "Shrink the bright areas: the darkest neighbor wins"},
      {BRUSH_MASK_CORRECTION_MORPH_DILATE,
       "DILATE",
       0,
       "Dilate",
       "Grow the bright areas: the brightest neighbor wins"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  srna = RNA_def_struct(brna, "BrushMaskCorrection", nullptr);
  RNA_def_struct_sdna(srna, "BrushMaskCorrection");
  RNA_def_struct_path_func(srna, "rna_BrushMaskCorrection_path");
  RNA_def_struct_ui_text(srna,
                         "Mask Correction",
                         "Extended correction of the Mask slot's scalar coverage");

  prop = RNA_def_property(srna, "enabled", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_ENABLED);
  RNA_def_property_ui_text(prop,
                           "Apply Correction",
                           "Apply this correction to the sampled mask; switching it off keeps "
                           "the block and its parameters");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "channel", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, prop_mask_correction_channel_items);
  RNA_def_property_enum_sdna(prop, nullptr, "channel");
  RNA_def_property_ui_text(prop, "Channel", "Which part of the sampled texture drives the mask");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_levels", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_LEVELS);
  RNA_def_property_ui_text(prop,
                           "Levels",
                           "Remap Input Black..Input White through Gamma onto Output Black.."
                           "Output White");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "levels_in_black", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_in_black");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Input Black", "Input level treated as black");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "levels_in_white", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_in_white");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Input White", "Input level treated as white");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "levels_gamma", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_gamma");
  RNA_def_property_range(prop, 0.01f, 10.0f);
  RNA_def_property_ui_range(prop, 0.01f, 10.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Gamma", "Gamma applied between the input levels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "levels_out_black", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_out_black");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Output Black", "Output level for a black input");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "levels_out_white", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_out_white");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Output White", "Output level for a white input");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_smoothstep", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_SMOOTHSTEP);
  RNA_def_property_ui_text(prop,
                           "Smoothstep",
                           "Compress the range into Min..Max and soften the two ends");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "smoothstep_min", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "smoothstep_min");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Min", "Value mapped to black");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "smoothstep_max", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "smoothstep_max");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Max", "Value mapped to white");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "smoothstep_softness", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "smoothstep_softness");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Softness", "Mix between a linear ramp (0) and a smoothstep (1)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_curve", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_CURVE);
  RNA_def_property_ui_text(prop, "Curve", "Apply a curve to the sampled value");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "curve", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Curve", "Curve applied to the sampled value");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_threshold", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_THRESHOLD);
  RNA_def_property_ui_text(prop, "Threshold", "Turn the coverage into a hard on/off at Threshold");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "threshold", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "threshold");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Threshold", "Values at or above this become full coverage");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_posterize", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_POSTERIZE);
  RNA_def_property_ui_text(
      prop, "Posterize", "Quantize the coverage into a fixed number of levels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "posterize_steps", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "posterize_steps");
  RNA_def_property_range(prop, 1, 64);
  RNA_def_property_ui_text(prop, "Steps", "Number of output levels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_clamp", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MASK_CORRECTION_CLAMP);
  RNA_def_property_ui_text(prop, "Clamp", "Clamp the coverage into Min..Max");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "clamp_min", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "clamp_min");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Minimum", "Lowest value after the clamp");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "clamp_max", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "clamp_max");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Maximum", "Highest value after the clamp");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  /* No Invert stage here on purpose: the Mask slot already carries its own
   * `Brush.use_mask_texture_invert` next to the slot, which is where the texture's direction
   * belongs. A second toggle would only let the two disagree. */

  prop = RNA_def_property(srna, "use_blur", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaskCorrection_use_blur_get",
                                 "rna_BrushMaskCorrection_use_blur_set");
  RNA_def_property_ui_text(prop, "Blur", "Spatial blur of the image texture (image masks only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "blur_radius", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "blur_radius");
  RNA_def_property_range(prop, 0.0f, 256.0f);
  RNA_def_property_ui_range(prop, 0.0f, 64.0f, 0.1, 2);
  RNA_def_property_ui_text(prop, "Blur Radius", "Blur radius in image texels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "blur_shape", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, prop_mask_correction_blur_shape_items);
  RNA_def_property_enum_sdna(prop, nullptr, "blur_shape");
  RNA_def_property_ui_text(prop, "Blur Shape", "Blur kernel");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_sharpen", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaskCorrection_use_sharpen_get",
                                 "rna_BrushMaskCorrection_use_sharpen_set");
  RNA_def_property_ui_text(prop, "Sharpen", "Unsharp mask (image masks only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "sharpen_radius", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "sharpen_radius");
  RNA_def_property_range(prop, 0.0f, 256.0f);
  RNA_def_property_ui_range(prop, 0.0f, 64.0f, 0.1, 2);
  RNA_def_property_ui_text(prop, "Sharpen Radius", "Unsharp mask radius in image texels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "sharpen_amount", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "sharpen_amount");
  RNA_def_property_range(prop, 0.0f, 4.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Sharpen Amount", "Strength of the unsharp mask");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_morph", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaskCorrection_use_morph_get",
                                 "rna_BrushMaskCorrection_use_morph_set");
  RNA_def_property_ui_text(prop, "Erode / Dilate", "Spatial erode or dilate (image masks only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "morph_radius", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "morph_radius");
  RNA_def_property_range(prop, 0.0f, 256.0f);
  RNA_def_property_ui_range(prop, 0.0f, 64.0f, 0.1, 2);
  RNA_def_property_ui_text(prop, "Morph Radius", "Erode/dilate radius in image texels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "morph_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, prop_mask_correction_morph_mode_items);
  RNA_def_property_enum_sdna(prop, nullptr, "morph_mode");
  RNA_def_property_ui_text(prop, "Morph Mode", "Erode or dilate");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "use_median", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaskCorrection_use_median_get",
                                 "rna_BrushMaskCorrection_use_median_set");
  RNA_def_property_ui_text(prop, "Median", "Spatial median filter (image masks only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "median_radius", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "median_radius");
  RNA_def_property_range(prop, 1.0f, 4.0f);
  RNA_def_property_ui_range(prop, 1.0f, 4.0f, 1.0, 0);
  RNA_def_property_ui_text(prop, "Median Radius", "Median filter radius in image texels (1..4)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

}

static void rna_def_brush_material_paint(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;
  FunctionRNA *func;
  PropertyRNA *parm;

  static const EnumPropertyItem prop_blend_items[] = {
      {IMB_BLEND_MIX, "MIX", 0, "Mix", "Use Mix blending mode while painting"},
      {IMB_BLEND_DARKEN, "DARKEN", 0, "Darken", "Use Darken blending mode while painting"},
      {IMB_BLEND_MUL, "MUL", 0, "Multiply", "Use Multiply blending mode while painting"},
      {IMB_BLEND_LIGHTEN, "LIGHTEN", 0, "Lighten", "Use Lighten blending mode while painting"},
      {IMB_BLEND_SCREEN, "SCREEN", 0, "Screen", "Use Screen blending mode while painting"},
      {IMB_BLEND_ADD, "ADD", 0, "Add", "Use Add blending mode while painting"},
      {IMB_BLEND_SUB, "SUB", 0, "Subtract", "Use Subtract blending mode while painting"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* Matches the Shader Editor's Normal Map node convention naming (OpenGL/DirectX differ by
   * whether the green channel points up or down in tangent space). */
  static const EnumPropertyItem prop_normal_source_color_space_items[] = {
      {BRUSH_MATERIAL_PAINT_NORMAL_SPACE_OPENGL,
       "OPENGL",
       0,
       "OpenGL",
       "Green channel points up (+Y); default convention for most texture sources"},
      {BRUSH_MATERIAL_PAINT_NORMAL_SPACE_DIRECTX,
       "DIRECTX",
       0,
       "DirectX",
       "Green channel points down (-Y); flip it back to OpenGL convention while sampling"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_source_mode_items[] = {
      {BRUSH_MATERIAL_PAINT_SOURCE_MAPS,
       "MAPS",
       0,
       "Maps",
       "Take each channel's texture from its own slot"},
      {BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL,
       "MATERIAL",
       0,
       "Material",
       "Take every channel from one material's Principled BSDF inputs"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_source_layout_items[] = {
      {BRUSH_MATERIAL_PAINT_SOURCE_LAYOUT_BRUSH,
       "BRUSH",
       0,
       "Brush Mapping",
       "Lay the source out through the shared brush mapping"},
      {BRUSH_MATERIAL_PAINT_SOURCE_LAYOUT_TARGET_UV,
       "TARGET_UV",
       0,
       "Target UV",
       "Lay the source out one to one with the target's UV"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_source_bake_size_items[] = {
      {256, "SIZE_256", 0, "256", ""},
      {512, "SIZE_512", 0, "512", ""},
      {1024, "SIZE_1024", 0, "1024", ""},
      {2048, "SIZE_2048", 0, "2048", ""},
      {4096, "SIZE_4096", 0, "4096", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_material_source_kind_items[] = {
      {BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_DEFAULT,
       "DEFAULT",
       0,
       "Default",
       "Read every channel from the source material as a whole"},
      {BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_LAYER,
       "LAYER",
       0,
       "Layer",
       "Read a layered material's stack, either in full or one isolated row of it"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_layer_source_scope_items[] = {
      {BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_ROW,
       "ROW",
       0,
       "Row",
       "Bake the isolated result of the selected stack row"},
      {BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_FULL,
       "FULL",
       0,
       "Full Material",
       "Bake the layered material's complete stack output"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_source_refresh_mode_items[] = {
      {BRUSH_MATERIAL_PAINT_SOURCE_REFRESH_AUTO,
       "AUTO",
       0,
       "Auto",
       "Rebake automatically after the source changes"},
      {BRUSH_MATERIAL_PAINT_SOURCE_REFRESH_MANUAL,
       "MANUAL",
       0,
       "Manual",
       "Keep the current bake until Update Now is pressed"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* Mirrors #blender::ChannelResolution. Read-only, so the numbers only ever travel from C++ to
   * the UI. */
  static const EnumPropertyItem prop_material_source_resolution_items[] = {
      {int(ChannelResolution::Unavailable),
       "UNAVAILABLE",
       0,
       "Unavailable",
       "The source material cannot supply this channel; strokes skip it"},
      {int(ChannelResolution::Constant),
       "CONSTANT",
       0,
       "Constant",
       "The Principled input is unlinked, so its value is painted directly"},
      {int(ChannelResolution::Image),
       "IMAGE",
       0,
       "Image",
       "The Principled input is an Image Texture, painted straight from its pixels"},
      {int(ChannelResolution::Baked),
       "BAKED",
       0,
       "Baked",
       "The Principled input is driven by a node graph and has to be baked"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* Mirrors #blender::ChannelUnavailableReason. Only meaningful while the resolution is
   * Unavailable. */
  static const EnumPropertyItem prop_material_source_reason_items[] = {
      {int(ChannelUnavailableReason::None), "NONE", 0, "None", "The channel is usable"},
      {int(ChannelUnavailableReason::NoMaterial),
       "NO_MATERIAL",
       0,
       "No Material",
       "No source material is set"},
      {int(ChannelUnavailableReason::NoNodeTree),
       "NO_NODE_TREE",
       0,
       "No Node Tree",
       "The source material does not use nodes"},
      {int(ChannelUnavailableReason::NoPrincipled),
       "NO_PRINCIPLED",
       0,
       "No Principled BSDF",
       "The material output is not driven by a single Principled BSDF"},
      {int(ChannelUnavailableReason::AmbiguousOutput),
       "AMBIGUOUS_OUTPUT",
       0,
       "No Active Output",
       "The material has no single active Material Output"},
      {int(ChannelUnavailableReason::NoSocketForChannel),
       "NO_SOCKET_FOR_CHANNEL",
       0,
       "No Matching Input",
       "This channel has no Principled BSDF input to read"},
      {int(ChannelUnavailableReason::SocketMissingOnNode),
       "SOCKET_MISSING_ON_NODE",
       0,
       "Input Missing",
       "This Principled BSDF is an older version without that input"},
      {int(ChannelUnavailableReason::NormalNotTangentSpace),
       "NORMAL_NOT_TANGENT_SPACE",
       0,
       "Normal Map Not Tangent Space",
       "Only a tangent-space Normal Map can be painted"},
      {int(ChannelUnavailableReason::NormalStrengthNotOne),
       "NORMAL_STRENGTH_NOT_ONE",
       0,
       "Normal Map Strength Not 1",
       "Strength is not a linear factor on the encoded map, so it must be left at 1"},
      {int(ChannelUnavailableReason::NormalNotThroughNormalMap),
       "NORMAL_NOT_THROUGH_NORMAL_MAP",
       0,
       "No Normal Source",
       "The Normal input of the Principled BSDF has nothing linked into it"},
      {int(ChannelUnavailableReason::GpuCompileFailed),
       "GPU_COMPILE_FAILED",
       0,
       "Bake Failed",
       "The source material could not be rendered for baking"},
      {int(ChannelUnavailableReason::ImageNotSampleable),
       "IMAGE_NOT_SAMPLEABLE",
       0,
       "Image Not Usable",
       "The Image Texture has no image, or is a tiled (UDIM) image a stroke cannot sample"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem prop_source_select_mode_items[] = {
      {BRUSH_MATERIAL_PAINT_SOURCE_SELECT_IMAGE_BROWSER,
       "IMAGE_BROWSER",
       0,
       "Image Browser",
       "Pick the source image from the Image Browser popover"},
      {BRUSH_MATERIAL_PAINT_SOURCE_SELECT_GRID,
       "GRID",
       0,
       "Grid",
       "Pick the source image from a preview grid shown inside the channel's panel"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  srna = RNA_def_struct(brna, "BrushMaterialPaintCorrection", nullptr);
  RNA_def_struct_sdna(srna, "BrushMaterialPaintCorrection");
  RNA_def_struct_path_func(srna, "rna_BrushMaterialPaintCorrection_path");
  RNA_def_struct_ui_text(srna,
                         "Material Paint Source Correction",
                         "Pointwise corrections applied to a channel's source image before the "
                         "stroke samples it");

  /* Whether the block is applied to the sampled source. Kept apart from the channel's
   * `use_correction_image`, which only decides whether the block exists: switching this off leaves
   * the block and its parameters in place, which is what the panel's own button does. */
  prop = RNA_def_property(srna, "enabled", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED);
  RNA_def_property_ui_text(prop,
                           "Apply Correction",
                           "Apply this correction to the sampled source; switching it off keeps "
                           "the block and its parameters");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "invert", PROP_BOOLEAN, PROP_NONE);
  /* The four stage switches share one `flag` word, one bit each: the struct keeps its size, so a
   * new effect costs a free bit and no file-format change. */
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  RNA_def_property_ui_text(prop,
                           "Invert",
                           "Invert the sampled source (1 - v over the channel range; color "
                           "channels invert each component)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "use_levels", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS);
  RNA_def_property_ui_text(prop,
                           "Levels",
                           "Remap Input Black..Input White through Gamma onto Output Black.."
                           "Output White");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "levels_in_black", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_in_black");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_float_funcs(
      prop, nullptr, "rna_BrushMaterialPaintCorrection_levels_in_black_set", nullptr);
  RNA_def_property_ui_text(prop, "Input Black", "Input level treated as black");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "levels_in_white", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_in_white");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_float_funcs(
      prop, nullptr, "rna_BrushMaterialPaintCorrection_levels_in_white_set", nullptr);
  RNA_def_property_ui_text(prop, "Input White", "Input level treated as white");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "levels_gamma", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_gamma");
  RNA_def_property_range(prop, 0.01f, 10.0f);
  RNA_def_property_ui_range(prop, 0.01f, 10.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Gamma", "Gamma applied between the input levels");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "levels_out_black", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_out_black");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Output Black", "Output level for a black input");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "levels_out_white", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "levels_out_white");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Output White", "Output level for a white input");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "use_hsv", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_HSV);
  RNA_def_property_ui_text(prop,
                           "Hue / Saturation / Value",
                           "Shift the sampled color's hue, saturation and value (color channels "
                           "only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "hue", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "hsv_hue");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Hue", "Hue rotation (0.5 leaves the hue unchanged)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "saturation", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "hsv_saturation");
  RNA_def_property_range(prop, 0.0f, 2.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Saturation", "Saturation multiplier (1 leaves it unchanged)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "value", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "hsv_value");
  RNA_def_property_range(prop, 0.0f, 2.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Value", "Value multiplier (1 leaves it unchanged)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "use_smoothstep", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_SMOOTHSTEP);
  RNA_def_property_ui_text(prop,
                           "Smoothstep",
                           "Remap Min..Max with a smoothstep (scalar channels only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "smoothstep_min", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "smoothstep_min");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Smoothstep Min", "Value that maps to the bottom of the range");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "smoothstep_max", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "smoothstep_max");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Smoothstep Max", "Value that maps to the top of the range");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "smoothstep_softness", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "smoothstep_softness");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop,
                           "Smoothstep Softness",
                           "Mix between the linear ramp and the smoothstep");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "use_curve", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_CURVE);
  RNA_def_property_ui_text(prop,
                           "Curve",
                           "Apply a curve to the sampled value (color channels: per component)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "curve", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop,
                           "Curve",
                           "Curve applied to the sampled value (color channels: per component)");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "use_threshold", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_THRESHOLD);
  RNA_def_property_ui_text(prop,
                           "Threshold",
                           "Turn the value into a hard on/off at Threshold (scalar channels only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "threshold", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "threshold");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Threshold", "Values at or above this become 1");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "use_clamp", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_MATERIAL_PAINT_CORRECTION_CLAMP);
  RNA_def_property_ui_text(prop,
                           "Clamp",
                           "Clamp the value into Minimum..Maximum (scalar channels only)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "clamp_min", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "clamp_min");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Clamp Minimum", "Lowest value the clamp allows");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  prop = RNA_def_property(srna, "clamp_max", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "clamp_max");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Clamp Maximum", "Highest value the clamp allows");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  srna = RNA_def_struct(brna, "BrushMaterialPaintChannel", nullptr);
  RNA_def_struct_sdna(srna, "BrushMaterialPaintChannel");
  RNA_def_struct_path_func(srna, "rna_BrushMaterialPaintChannel_path");
  RNA_def_struct_ui_text(srna, "Material Paint Channel", "Per-channel material paint settings");

  /* Read-only: identifies which row of the descriptor table (#BKE_paint_material_channels) this
   * entry mirrors, so Python (and any other RNA consumer) can iterate #channels and branch on
   * \a channel / \a name instead of hard-coding indices that would silently drift from the table
   * if a channel is ever added, removed, or reordered. */
  prop = RNA_def_property(srna, "channel", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_material_paint_channel_items);
  RNA_def_property_enum_funcs(
      prop, "rna_BrushMaterialPaintChannel_channel_get_rna", nullptr, nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Channel", "Which material paint channel this entry configures");

  /* Resolved live rather than stored: the answer is a pure function of the source material's node
   * tree, so caching it in DNA would only create a second copy to keep in sync. */
  prop = RNA_def_property(srna, "material_source_resolution", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, prop_material_source_resolution_items);
  RNA_def_property_enum_funcs(
      prop, "rna_BrushMaterialPaintChannel_material_source_resolution_get", nullptr, nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Material Source Resolution",
                           "What the brush's source material supplies to this channel");

  prop = RNA_def_property(srna, "material_source_reason", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, prop_material_source_reason_items);
  RNA_def_property_enum_funcs(
      prop, "rna_BrushMaterialPaintChannel_material_source_reason_get", nullptr, nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Material Source Reason",
                           "Why the source material cannot supply this channel");

  prop = RNA_def_property(srna, "name", PROP_STRING, PROP_NONE);
  RNA_def_property_string_funcs(prop,
                                "rna_BrushMaterialPaintChannel_name_get",
                                "rna_BrushMaterialPaintChannel_name_length",
                                nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Name", "UI name of this material paint channel");
  RNA_def_struct_name_property(srna, prop);

  prop = RNA_def_property(srna, "use", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "use", 1);
  RNA_def_property_ui_text(prop, "Use", "Paint this material channel");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "value", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "value");
  RNA_def_property_array(prop, 3);
  /* Per-channel: 0..1 for Metallic/Roughness/Specular/Custom, -1..1 for the Normal tangent. */
  RNA_def_property_float_funcs(
      prop, nullptr, nullptr, "rna_BrushMaterialPaintChannel_value_range");
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(
      prop, "Value", "Paint value (scalar channels use X; Normal uses XYZ tangent)");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  /* Only the Alpha channel's entry is read, and only in Mask mode: the second value of the Alpha
   * pair (see #BKE_paint_material_mask_value_get). */
  prop = RNA_def_property(srna, "value_secondary", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "value_secondary");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop,
                           "Secondary Value",
                           "Second paint value of the Alpha channel, used by the Mask brush "
                           "for secondary (inverted) strokes");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  /* Inverts the texture itself, so it applies wherever the Alpha, Height or Roughness texture is
   * sampled. */
  prop = RNA_def_property(srna, "use_source_invert", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "source_invert", 1);
  RNA_def_property_ui_text(prop,
                           "Invert Source",
                           "Invert the sampled source texture value (only used by the Alpha, "
                           "Height and Roughness channels' entries in "
                           "BrushMaterialPaint.channels; Height mirrors the relief around its "
                           "flat neutral, Roughness reads a glossiness texture)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "normal_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaintChannel_normal_color_get",
                               "rna_BrushMaterialPaintChannel_normal_color_set",
                               nullptr);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01f, 3);
  RNA_def_property_ui_text(
      prop,
      "Color",
      "Normal tangent as RGB; flat tangent +Z is #8080FF. Only valid on the Normal channel's "
      "entry in BrushMaterialPaint.channels; reads as black and ignores writes elsewhere");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "emission_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaintChannel_rgb_value_get",
                               "rna_BrushMaterialPaintChannel_rgb_value_set",
                               nullptr);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01f, 3);
  RNA_def_property_ui_text(
      prop,
      "Color",
      "Emission color (Specular Tint's too, under its own accessor). Only valid on a color "
      "channel's entry in BrushMaterialPaint.channels; reads as black and ignores writes "
      "elsewhere");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  /* The same access under a name that does not predate the second color channel: a panel that
   * shows whatever channel it is on takes this one. */
  prop = RNA_def_property(srna, "channel_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaintChannel_rgb_value_get",
                               "rna_BrushMaterialPaintChannel_rgb_value_set",
                               nullptr);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01f, 3);
  RNA_def_property_ui_text(
      prop,
      "Color",
      "The entry's value as a color, for a channel whose value is one (Emission, Specular Tint). "
      "Reads as black and ignores writes on every other channel");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "value_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaintChannel_value_color_get",
                               "rna_BrushMaterialPaintChannel_value_color_set",
                               nullptr);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01f, 3);
  RNA_def_property_ui_text(
      prop,
      "Value Color",
      "Scalar paint value as a grayscale color matching the value-gradient ramp. Only valid on "
      "scalar channel entries in BrushMaterialPaint.channels; reads as black and ignores writes "
      "elsewhere");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "value_secondary_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaintChannel_value_secondary_color_get",
                               "rna_BrushMaterialPaintChannel_value_secondary_color_set",
                               nullptr);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01f, 3);
  RNA_def_property_ui_text(prop,
                           "Secondary Value Color",
                           "Secondary scalar paint value as a grayscale color; the counterpart of "
                           "Value Color for palette swatches");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  /* Stored per channel, but only ever read for Base Color: the blend modes are color operations,
   * and applying them to the scalar channels would compute a photometric result for a quantity
   * that has none. See #BKE_paint_material_channel_blend_mode. */
  prop = RNA_def_property(srna, "blend", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "blend");
  RNA_def_property_enum_items(prop, prop_blend_items);
  RNA_def_property_ui_text(
      prop,
      "Blend",
      "Blending mode for this channel. Only used by the Base Color channel; the scalar channels "
      "always blend with Mix");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_COLOR);
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "source_texture_slot", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushTextureSlot");
  RNA_def_property_pointer_sdna(prop, nullptr, "source_mtex");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "Source Texture Slot", "Mapping settings for this channel's source texture");

  /* The user picks an Image; the Tex wrapper that carries the brush mapping is created and
   * owned behind this property, so the UI never has to expose a Texture data-block. */
  prop = RNA_def_property(srna, "source_image", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Image");
  /* Virtual properties (get+set funcs) never get PROP_ID_REFCOUNT auto-set from Image's
   * STRUCT_ID_REFCOUNT; the setter does its own id_us_plus()/id_us_min(), so this must be set
   * explicitly or RNA_property_pointer_set's user-count consistency check asserts. */
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_REFCOUNT);
  RNA_def_property_pointer_funcs(prop,
                                 "rna_BrushMaterialPaintChannel_source_image_get",
                                 "rna_BrushMaterialPaintChannel_source_image_set",
                                 nullptr,
                                 nullptr);
  RNA_def_property_ui_text(
      prop, "Source Image", "Image sampled for this channel instead of its fixed value");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "normal_source_color_space", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "normal_space");
  RNA_def_property_enum_items(prop, prop_normal_source_color_space_items);
  RNA_def_property_ui_text(
      prop,
      "Color Space",
      "Tangent-space convention of the Normal channel's source image. Only used by the Normal "
      "channel's entry in BrushMaterialPaint.channels");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "source_select_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "source_select_mode");
  RNA_def_property_enum_items(prop, prop_source_select_mode_items);
  RNA_def_property_ui_text(
      prop, "Source Picker", "How this channel's source image is picked in the user interface");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  /* Same field as `source_select_mode`, exposed as a checkbox: the enum only ever holds two
   * values, so the UI draws it as a single toggle (like "Sync with Brush") instead of a menu. */
  prop = RNA_def_property(srna, "use_grid_source_picker", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "source_select_mode", BRUSH_MATERIAL_PAINT_SOURCE_SELECT_GRID);
  RNA_def_property_ui_text(
      prop,
      "Source Picker: Grid",
      "Pick this channel's source image from a preview grid instead of the Image Browser");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "show_source_grid", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "show_source_grid", 1);
  RNA_def_property_ui_text(
      prop,
      "Show Source Grid",
      "Expand the inline preview grid used to pick this channel's source image");

  /* "Correction Image": pointwise adjustments of the sampled source, stored per channel in the
   * brush. The switch owns the whole block: it allocates the correction when turned on and releases
   * it - parameters included - when turned off, which is also what shows or hides the channel's
   * Correction Image panel. Whether the block is *applied* is its own `enabled`. Not offered for the
   * Normal channel, whose green-flip toggle is its own correction. */
  prop = RNA_def_property(srna, "use_correction_image", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop,
      "rna_BrushMaterialPaintChannel_use_correction_image_get",
      "rna_BrushMaterialPaintChannel_use_correction_image_set");
  RNA_def_property_ui_text(
      prop,
      "Correction Image",
      "Show this channel's source-image correction (Levels, Smoothstep, Curve, Threshold, "
      "Clamp, Hue/Saturation/Value, Invert)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaterialPaintCorrection_update");

  /* Read-only: whether this channel can carry a "Correction Image" block at all. The engine
   * corrects every channel but the tangent-space Normal map, whose green-flip toggle is its own
   * dedicated correction; the UI gates its switch on this instead of naming channels. */
  prop = RNA_def_property(srna, "supports_correction_image", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_boolean_funcs(
      prop, "rna_BrushMaterialPaintChannel_supports_correction_image_get", nullptr);
  RNA_def_property_ui_text(
      prop,
      "Supports Correction Image",
      "Whether this channel's source image can carry a Correction Image (every channel but "
      "Normal)");

  /* Read-only: whether the correction's Hue/Saturation/Value stage means anything here. The
   * engine applies it to every color channel (Base Color, Emission, Specular Tint); a scalar
   * channel's texture has no hue to shift. */
  prop = RNA_def_property(srna, "supports_hsv_correction", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_boolean_funcs(
      prop, "rna_BrushMaterialPaintChannel_supports_hsv_correction_get", nullptr);
  RNA_def_property_ui_text(prop,
                           "Supports Hue/Saturation/Value",
                           "Whether this channel's Correction Image has a Hue/Saturation/Value "
                           "stage (the color channels)");

  /* Read-only: whether the scalar-only correction stages (Smoothstep, Threshold, Clamp) apply
   * here. The engine skips them on color channels, so the UI gates them on this instead of
   * naming channels. */
  prop = RNA_def_property(srna, "supports_scalar_correction", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_boolean_funcs(
      prop, "rna_BrushMaterialPaintChannel_supports_scalar_correction_get", nullptr);
  RNA_def_property_ui_text(prop,
                           "Supports Scalar Correction",
                           "Whether the scalar-only correction stages apply to this channel");

  prop = RNA_def_property(srna, "correction", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushMaterialPaintCorrection");
  RNA_def_property_pointer_sdna(prop, nullptr, "correction");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "Source Correction", "This channel's source-image correction settings");

  srna = RNA_def_struct(brna, "BrushMaterialPaint", nullptr);
  RNA_def_struct_sdna(srna, "BrushMaterialPaint");
  RNA_def_struct_path_func(srna, "rna_BrushMaterialPaint_path");
  RNA_def_struct_ui_text(srna, "Material Paint", "Per-brush material paint channel settings");

  prop = RNA_def_property(srna, "channels", PROP_COLLECTION, PROP_NONE);
  /* Empty length name: fixed DNA array (same pattern as UserDef studiolight solid_lights). */
  RNA_def_property_collection_sdna(prop, nullptr, "channels", "");
  RNA_def_property_struct_type(prop, "BrushMaterialPaintChannel");
  RNA_def_property_collection_funcs(prop,
                                    "rna_BrushMaterialPaint_channels_begin",
                                    "rna_iterator_array_next",
                                    "rna_iterator_array_end",
                                    "rna_iterator_array_get",
                                    "rna_BrushMaterialPaint_channels_length",
                                    nullptr,
                                    nullptr,
                                    nullptr);
  RNA_def_property_ui_text(prop, "Channels", "Per-channel enable, value, and blend settings");

  /* Shared by every channel's source texture (see #BrushMaterialPaint.shared_source_mapping),
   * so this is the only mapping control the UI needs to draw once instead of once per channel. */
  prop = RNA_def_property(srna, "shared_texture_slot", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushTextureSlot");
  RNA_def_property_pointer_sdna(prop, nullptr, "shared_source_mapping");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop,
      "Shared Texture Mapping",
      "Mapping settings shared by every channel's source texture, so multi-channel patterns "
      "stay aligned");

  prop = RNA_def_property(srna, "source_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "source_mode");
  RNA_def_property_enum_items(prop, prop_source_mode_items);
  RNA_def_property_ui_text(
      prop, "Source Mode", "Where the brush takes its per-channel textures from");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "source_layout", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "source_layout");
  RNA_def_property_enum_items(prop, prop_source_layout_items);
  RNA_def_property_ui_text(
      prop, "Source Layout", "How the source material is laid out onto the paint target");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "source_bake_size", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "source_bake_size");
  RNA_def_property_enum_items(prop, prop_source_bake_size_items);
  RNA_def_property_ui_text(
      prop, "Bake Size", "Resolution of the cached bake of the source material");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "source_material", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "source_material");
  RNA_def_property_struct_type(prop, "Material");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_REFCOUNT);
  RNA_def_property_ui_text(
      prop, "Source Material", "Material whose Principled BSDF inputs drive every paint channel");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_source_update");

  prop = RNA_def_property(srna, "material_source_kind", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "material_source_kind");
  RNA_def_property_enum_items(prop, prop_material_source_kind_items);
  RNA_def_property_ui_text(prop,
                           "Material Source",
                           "Whether the Material source is a whole material or a layered "
                           "material's stack or row");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "layer_source_scope", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "layer_source_scope");
  RNA_def_property_enum_items(prop, prop_layer_source_scope_items);
  RNA_def_property_ui_text(prop,
                           "Layer Scope",
                           "Whether the Layer source bakes one isolated stack row or the whole "
                           "layered material");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "source_layer_owner", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "source_layer_owner");
  RNA_def_property_struct_type(prop, "Material");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_REFCOUNT);
  RNA_def_property_pointer_funcs(
      prop, nullptr, nullptr, nullptr, "rna_BrushMaterialPaint_source_layer_owner_poll");
  RNA_def_property_ui_text(
      prop, "Layer Material", "Layered material whose stack the brush reads from");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_source_layer_owner_update");

  prop = RNA_def_property(srna, "source_layer_marker", PROP_STRING, PROP_NONE);
  RNA_def_property_string_funcs(prop,
                                "rna_BrushMaterialPaint_source_layer_marker_get",
                                "rna_BrushMaterialPaint_source_layer_marker_length",
                                "rna_BrushMaterialPaint_source_layer_marker_set");
  RNA_def_property_ui_text(prop,
                           "Layer Row",
                           "Marker of the isolated stack row; empty means no row is selected");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "source_refresh_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "source_refresh_mode");
  RNA_def_property_enum_items(prop, prop_source_refresh_mode_items);
  RNA_def_property_ui_text(
      prop, "Source Update", "When edits to the Layer source are picked up by the brush");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "source_refresh_delay", PROP_FLOAT, PROP_TIME);
  RNA_def_property_float_sdna(prop, nullptr, "source_refresh_delay");
  RNA_def_property_range(prop, 0.0f, 60.0f);
  RNA_def_property_ui_text(prop,
                           "Refresh Delay",
                           "Seconds an automatic refresh waits after the last source edit");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_layer_source_update");

  prop = RNA_def_property(srna, "source_is_stale", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop, "rna_BrushMaterialPaint_source_is_stale_get", nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Source Is Stale",
                           "The Layer source differs from the pixels the last bake holds");

  prop = RNA_def_property(srna, "source_is_baking", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop, "rna_BrushMaterialPaint_source_is_baking_get", nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "Source Is Baking", "A bake of the Layer source is running or waiting to start");

  /* #shared_texture_slot exposes the generic Brush Texture Slot "scale" (soft range -100..100,
   * meant for stencils/procedurals); the Transform panel wants a plain 0..1 slider instead, so
   * these two narrow scalar properties read/write the same underlying size[0]/size[1] fields. */
  prop = RNA_def_property(srna, "shared_mapping_size_x", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaint_shared_mapping_size_x_get",
                               "rna_BrushMaterialPaint_shared_mapping_size_x_set",
                               nullptr);
  /* Above 1 enlarges the texture: a shape crops it to the part inside its frame. */
  RNA_def_property_range(prop, 0.0f, 10.0f);
  RNA_def_property_ui_range(prop, 0.0f, 10.0f, 0.1f, 3);
  RNA_def_property_ui_text(
      prop, "Size X", "Horizontal scale of every channel's shared source-texture mapping");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_shared_mapping_update");

  prop = RNA_def_property(srna, "shared_mapping_size_y", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_funcs(prop,
                               "rna_BrushMaterialPaint_shared_mapping_size_y_get",
                               "rna_BrushMaterialPaint_shared_mapping_size_y_set",
                               nullptr);
  RNA_def_property_range(prop, 0.0f, 10.0f);
  RNA_def_property_ui_range(prop, 0.0f, 10.0f, 0.1f, 3);
  RNA_def_property_ui_text(
      prop, "Size Y", "Vertical scale of every channel's shared source-texture mapping");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_shared_mapping_update");

  prop = RNA_def_property(srna, "shared_mapping_scale_lock", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaterialPaint_shared_mapping_scale_lock_get",
                                 "rna_BrushMaterialPaint_shared_mapping_scale_lock_set");
  RNA_def_property_ui_text(
      prop, "Lock Scale", "Edit both scale axes together, keeping them equal");
  RNA_def_property_ui_icon(prop, ICON_UNLOCKED, 1);
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_shared_mapping_update");

  prop = RNA_def_property(srna, "shared_mapping_preserve_aspect", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop,
      "rna_BrushMaterialPaint_shared_mapping_preserve_aspect_get",
      "rna_BrushMaterialPaint_shared_mapping_preserve_aspect_set");
  RNA_def_property_ui_text(
      prop,
      "Preserve Aspect",
      "Render every channel's image source at its own aspect ratio instead of stretching it to "
      "fill the square brush footprint");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_shared_mapping_update");

  prop = RNA_def_property(srna, "base_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_float_sdna(prop, nullptr, "base_color");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.01, 3);
  RNA_def_property_ui_text(prop, "Base Color", "Color to paint for the base color channel");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_base_color_update");

  prop = RNA_def_property(srna, "use_sync_base_color_with_brush", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "use_sync_base_color_with_brush", 1);
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(
      prop, "Sync with Brush", "Keep the base color channel synchronized with the brush color");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_sync_base_color_update");

  prop = RNA_def_property(srna, "use_alpha_map", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "use_alpha_map", 1);
  RNA_def_property_boolean_funcs(prop, nullptr, "rna_BrushMaterialPaint_use_alpha_map_set");
  RNA_def_property_ui_text(
      prop,
      "Alpha Map",
      "Write stroke values into the material's Alpha map when the Alpha channel is enabled");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_alpha_mode_update");

  prop = RNA_def_property(srna, "use_alpha_stroke_mask", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "use_alpha_stroke_mask", 1);
  RNA_def_property_boolean_funcs(prop, nullptr, "rna_BrushMaterialPaint_use_alpha_stroke_mask_set");
  RNA_def_property_ui_text(
      prop,
      "Brush Mask (Legacy)",
      "Deprecated: the stroke mask is the brush's Mask texture; this toggle no longer affects the "
      "stroke and is kept for compatibility");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_alpha_mode_update");

  static const EnumPropertyItem prop_erase_mode_items[] = {
      {BRUSH_MATERIAL_PAINT_ERASE_HARD,
       "HARD",
       0,
       "Hard",
       "Constant falloff with a short edge ramp, like the stock Erase Hard brush"},
      {BRUSH_MATERIAL_PAINT_ERASE_SOFT,
       "SOFT",
       0,
       "Soft",
       "Smooth falloff, like the stock Erase Soft brush"},
      {BRUSH_MATERIAL_PAINT_ERASE_PIXEL_ART,
       "PIXEL_ART",
       0,
       "Pixel Art",
       "Constant falloff without antialiasing, like the stock Erase Pixel Art brush"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  prop = RNA_def_property(srna, "erase_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "erase_mode");
  RNA_def_property_enum_items(prop, prop_erase_mode_items);
  RNA_def_property_ui_text(
      prop,
      "Erase Mode",
      "Stroke parameter preset (falloff and antialiasing) applied when the mode is picked; "
      "user tweaks made afterwards are kept");
  RNA_def_property_update(prop, 0, "rna_Brush_material_paint_erase_mode_update");

  static const EnumPropertyItem prop_mask_source_items[] = {
      {BRUSH_MATERIAL_PAINT_MASK_SOURCE_ALPHA,
       "ALPHA",
       0,
       "Alpha",
       "Use the brush's Alpha channel; falls back to Coverage while Alpha is off"},
      {BRUSH_MATERIAL_PAINT_MASK_SOURCE_BASE_COLOR,
       "BASE_COLOR",
       0,
       "Base Color",
       "Use the luminance of the brush's Base Color"},
      {BRUSH_MATERIAL_PAINT_MASK_SOURCE_COVERAGE,
       "COVERAGE",
       0,
       "Coverage",
       "Use the grey level of the brush's primary color, or secondary when inverted"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  prop = RNA_def_property(srna, "mask_source", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "mask_source");
  RNA_def_property_enum_items(prop, prop_mask_source_items);
  RNA_def_property_ui_text(
      prop, "Mask Source", "Channel that sets the mask value while painting in Mask mode");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  /* Inverts the Mask Source texture's coverage, whatever channel it selects (Alpha and Base
   * Color alike). Independent of the channels' own #use_source_invert, so it is never read by an
   * ordinary - non-Mask - stroke. */
  prop = RNA_def_property(srna, "use_mask_source_invert", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mask_source_invert", 1);
  RNA_def_property_ui_text(prop,
                           "Invert Source",
                           "Invert the Mask Source texture's coverage: black covers fully, white "
                           "not at all");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_mask_source_invert_update");

  /* Read-only resolution of whether the Mask Source has texels to mirror, resolved through the
   * same material the channel panel reads, so the Invert Source toggle does not re-derive the
   * source on the Python side. */
  prop = RNA_def_property(srna, "mask_source_has_texture", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_BrushMaterialPaint_mask_source_has_texture_get", nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop,
      "Mask Source Has Texture",
      "The Mask Source resolves to texels, so its coverage can be inverted");

  /* UI-only: how the Mask panel picks the Mask texture. Same field and checkbox pattern as the
   * channels' #source_select_mode / #use_grid_source_picker, but on the brush's material paint,
   * since the Mask slot belongs to the brush rather than to one channel. */
  prop = RNA_def_property(srna, "use_mask_grid_source_picker", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "mask_source_select_mode", BRUSH_MATERIAL_PAINT_SOURCE_SELECT_GRID);
  RNA_def_property_ui_text(prop,
                           "Source Picker: Grid",
                           "Pick the Mask texture from a preview grid shown inside the Mask "
                           "panel instead of the Image Browser popover");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_update");

  prop = RNA_def_property(srna, "show_mask_source_grid", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaterialPaint_show_mask_source_grid_get",
                                 "rna_BrushMaterialPaint_show_mask_source_grid_set");
  RNA_def_property_ui_text(
      prop, "Show Mask Source Grid", "Expand the inline preview grid used to pick the Mask texture");

  /* Applies the Mask slot's texture to this brush's strokes. The texture stays assigned while this
   * is off; only its influence on the stroke, its coords and the material-preview clipping is
   * dropped. Stored inverted (#mask_texture_disabled) so old files read the applied state. */
  prop = RNA_def_property(srna, "use_mask_texture", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_BrushMaterialPaint_use_mask_texture_get",
                                 "rna_BrushMaterialPaint_use_mask_texture_set");
  RNA_def_property_ui_text(prop,
                           "Use Mask Texture",
                           "Clip strokes with the Mask slot's texture; the texture stays assigned "
                           "when off");
  RNA_def_property_update(prop, 0, "rna_BrushMaterialPaint_use_mask_texture_update");

  prop = RNA_def_property(srna, "is_mask_default", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop, "rna_BrushMaterialPaint_is_mask_default_get", nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop, "Default Mask Brush", "Whether this is the default brush used for the Mask");

  /* A bool per channel rather than a bitmask, so which channels are asked about (the UI order,
   * without Custom and Height) stays the Python side's own vocabulary. */
  func = RNA_def_function(srna, "writes_to_target", "rna_BrushMaterialPaint_writes_to_target");
  RNA_def_function_ui_description(
      func, "Whether this brush writes the channel to a Material image canvas this stroke");
  parm = RNA_def_pointer(
      func, "paint", "Paint", "", "The paint-mode settings whose visible channels apply");
  RNA_def_parameter_flags(parm, PROP_NEVER_NULL, PARM_REQUIRED);
  parm = RNA_def_pointer(
      func, "paint_mode", "PaintModeSettings", "", "The paint mode settings a stroke would use");
  RNA_def_parameter_flags(parm, PROP_NEVER_NULL, PARM_REQUIRED);
  parm = RNA_def_enum(func,
                      "channel",
                      rna_enum_material_paint_channel_items,
                      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                      "Channel",
                      "The channel to ask about");
  RNA_def_parameter_flags(parm, PropertyFlag(0), PARM_REQUIRED);
  parm = RNA_def_boolean(func, "result", false, "", "");
  RNA_def_function_return(func, parm);
}

static void rna_def_brush_clone_stamp_mesh_settings(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "BrushCloneStampMeshSettings", nullptr);
  RNA_def_struct_sdna(srna, "BrushCloneStampMeshSettings");
  RNA_def_struct_path_func(srna, "rna_BrushCloneStampMeshSettings_path");
  RNA_def_struct_ui_text(srna, "Clone Stamp Mesh Settings", "Clone Stamp Mesh brush settings");

  prop = RNA_def_property(srna, "apply_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "apply_mode");
  RNA_def_property_enum_items(prop, rna_enum_brush_clone_stamp_mesh_apply_mode_items);
  RNA_def_property_ui_text(prop,
                           "Apply Mode",
                           "How the sampled source form is applied to the surface: converge "
                           "onto the stamp (Imprint) or build it up (Additive)");
  RNA_def_property_update(prop, 0, "rna_BrushCloneStampMeshSettings_update");

  prop = RNA_def_property(srna, "missing_source", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "missing_source");
  RNA_def_property_enum_items(prop, rna_enum_brush_clone_stamp_mesh_missing_source_items);
  RNA_def_property_ui_text(
      prop,
      "Missing Source",
      "What happens to a vertex whose probe found no source surface (a hole or an open edge "
      "in the source): leave it alone, or flatten it onto the stamp plane in Imprint mode");
  RNA_def_property_update(prop, 0, "rna_BrushCloneStampMeshSettings_update");

  prop = RNA_def_property(srna, "sample_scale", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "sample_scale");
  RNA_def_property_range(prop, 0.001f, 100.0f);
  RNA_def_property_ui_text(
      prop,
      "Sample Scale",
      "Unused by the brush: the source patch is always sampled 1:1 with the brush footprint. "
      "The property is kept so brushes saved with older files still load; it has no effect");
  RNA_def_property_update(prop, 0, "rna_BrushCloneStampMeshSettings_update");
}

static void rna_def_brush(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  static const EnumPropertyItem prop_blend_items[] = {
      {IMB_BLEND_MIX, "MIX", 0, "Mix", "Use Mix blending mode while painting"},
      RNA_ENUM_ITEM_SEPR,
      {IMB_BLEND_DARKEN, "DARKEN", 0, "Darken", "Use Darken blending mode while painting"},
      {IMB_BLEND_MUL, "MUL", 0, "Multiply", "Use Multiply blending mode while painting"},
      {IMB_BLEND_COLORBURN,
       "COLORBURN",
       0,
       "Color Burn",
       "Use Color Burn blending mode while painting"},
      {IMB_BLEND_LINEARBURN,
       "LINEARBURN",
       0,
       "Linear Burn",
       "Use Linear Burn blending mode while painting"},
      RNA_ENUM_ITEM_SEPR,
      {IMB_BLEND_LIGHTEN, "LIGHTEN", 0, "Lighten", "Use Lighten blending mode while painting"},
      {IMB_BLEND_SCREEN, "SCREEN", 0, "Screen", "Use Screen blending mode while painting"},
      {IMB_BLEND_COLORDODGE,
       "COLORDODGE",
       0,
       "Color Dodge",
       "Use Color Dodge blending mode while painting"},
      {IMB_BLEND_ADD, "ADD", 0, "Add", "Use Add blending mode while painting"},
      RNA_ENUM_ITEM_SEPR,
      {IMB_BLEND_OVERLAY, "OVERLAY", 0, "Overlay", "Use Overlay blending mode while painting"},
      {IMB_BLEND_SOFTLIGHT,
       "SOFTLIGHT",
       0,
       "Soft Light",
       "Use Soft Light blending mode while painting"},
      {IMB_BLEND_HARDLIGHT,
       "HARDLIGHT",
       0,
       "Hard Light",
       "Use Hard Light blending mode while painting"},
      {IMB_BLEND_VIVIDLIGHT,
       "VIVIDLIGHT",
       0,
       "Vivid Light",
       "Use Vivid Light blending mode while painting"},
      {IMB_BLEND_LINEARLIGHT,
       "LINEARLIGHT",
       0,
       "Linear Light",
       "Use Linear Light blending mode while painting"},
      {IMB_BLEND_PINLIGHT,
       "PINLIGHT",
       0,
       "Pin Light",
       "Use Pin Light blending mode while painting"},
      RNA_ENUM_ITEM_SEPR,
      {IMB_BLEND_DIFFERENCE,
       "DIFFERENCE",
       0,
       "Difference",
       "Use Difference blending mode while painting"},
      {IMB_BLEND_EXCLUSION,
       "EXCLUSION",
       0,
       "Exclusion",
       "Use Exclusion blending mode while painting"},
      {IMB_BLEND_SUB, "SUB", 0, "Subtract", "Use Subtract blending mode while painting"},
      RNA_ENUM_ITEM_SEPR,
      {IMB_BLEND_HUE, "HUE", 0, "Hue", "Use Hue blending mode while painting"},
      {IMB_BLEND_SATURATION,
       "SATURATION",
       0,
       "Saturation",
       "Use Saturation blending mode while painting"},
      {IMB_BLEND_COLOR, "COLOR", 0, "Color", "Use Color blending mode while painting"},
      {IMB_BLEND_LUMINOSITY, "LUMINOSITY", 0, "Value", "Use Value blending mode while painting"},
      RNA_ENUM_ITEM_SEPR,
      {IMB_BLEND_ERASE_ALPHA, "ERASE_ALPHA", 0, "Erase Alpha", "Erase alpha while painting"},
      {IMB_BLEND_ADD_ALPHA, "ADD_ALPHA", 0, "Add Alpha", "Add alpha while painting"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_sculpt_plane_items[] = {
      {SCULPT_DISP_DIR_AREA, "AREA", 0, "Area Plane", ""},
      {SCULPT_DISP_DIR_VIEW, "VIEW", 0, "View Plane", ""},
      {SCULPT_DISP_DIR_X, "X", 0, "X Plane", ""},
      {SCULPT_DISP_DIR_Y, "Y", 0, "Y Plane", ""},
      {SCULPT_DISP_DIR_Z, "Z", 0, "Z Plane", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_mask_tool_items[] = {
      {BRUSH_MASK_DRAW, "DRAW", 0, "Draw", ""},
      {BRUSH_MASK_SMOOTH, "SMOOTH", 0, "Smooth", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_blur_mode_items[] = {
      {KERNEL_BOX, "BOX", 0, "Box", ""},
      {KERNEL_GAUSSIAN, "GAUSSIAN", 0, "Gaussian", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem vdm_insert_quality_items[] = {
      {BRUSH_VDM_INSERT_QUALITY_LOW,
       "LOW",
       0,
       "Low",
       "Half of the resolution derived from the target mesh density"},
      {BRUSH_VDM_INSERT_QUALITY_MEDIUM,
       "MEDIUM",
       0,
       "Medium",
       "Resolution matching the polygon density of the target mesh at the brush footprint"},
      {BRUSH_VDM_INSERT_QUALITY_HIGH,
       "HIGH",
       0,
       "High",
       "Twice the resolution derived from the target mesh density"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem vdm_insert_method_items[] = {
      {BRUSH_VDM_INSERT_METHOD_CONFORM,
       "CONFORM",
       0,
       "Conform to Surface",
       "Base follows the target mesh's surface under the brush footprint, and black texels are "
       "cropped by how black they are"},
      {BRUSH_VDM_INSERT_METHOD_FLAT,
       "FLAT",
       0,
       "Flat",
       "Base sits on the flat brush plane, and black texels are cropped by a plain border average "
       "with no per-texel detection"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_fill_expand_items[] = {
      {IMAGE_PAINT_SELECT_EXPAND_FACE,
       "FACE",
       ICON_UV_FACESEL,
       "Face",
       "Fill the entire face under the cursor"},
      {IMAGE_PAINT_SELECT_EXPAND_ISLAND,
       "ISLAND",
       ICON_UV_ISLANDSEL,
       "Island",
       "Fill the entire UV island under the cursor"},
      {IMAGE_PAINT_SELECT_EXPAND_MESH,
       "MESH",
       ICON_MESH_DATA,
       "Mesh",
       "Fill all faces of the vertex-connected mesh under the cursor"},
      {IMAGE_PAINT_SELECT_EXPAND_PIXELS,
       "PIXELS",
       ICON_IMAGE,
       "Pixels",
       "Current color / view fill"},
      {IMAGE_PAINT_SELECT_EXPAND_LOOP,
       "LOOP",
       ICON_EDGESEL,
       "Loop",
       "Click an edge to fill the face loop across it; drag to add the loops of parallel edges"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_gradient_items[] = {
      {BRUSH_GRADIENT_PRESSURE, "PRESSURE", 0, "Pressure", ""},
      {BRUSH_GRADIENT_SPACING_REPEAT, "SPACING_REPEAT", 0, "Repeat", ""},
      {BRUSH_GRADIENT_SPACING_CLAMP, "SPACING_CLAMP", 0, "Clamp", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_gradient_fill_items[] = {
      {BRUSH_GRADIENT_LINEAR, "LINEAR", 0, "Linear", ""},
      {BRUSH_GRADIENT_RADIAL, "RADIAL", 0, "Radial", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_mask_pressure_items[] = {
      {0, "NONE", 0, "Off", ""},
      {BRUSH_MASK_PRESSURE_RAMP, "RAMP", ICON_STYLUS_PRESSURE, "Ramp", ""},
      {BRUSH_MASK_PRESSURE_CUTOFF, "CUTOFF", ICON_STYLUS_PRESSURE, "Cutoff", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_size_unit_items[] = {
      {0, "VIEW", 0, "View", "Measure brush size relative to the view"},
      {BRUSH_LOCK_SIZE, "SCENE", 0, "Scene", "Measure brush size relative to the scene"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem color_gradient_items[] = {
      {0, "COLOR", 0, "Color", "Paint with a single color"},
      {BRUSH_USE_GRADIENT, "GRADIENT", 0, "Gradient", "Paint with a gradient"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_spacing_unit_items[] = {
      {0, "VIEW", 0, "View", "Calculate brush spacing relative to the view"},
      {BRUSH_SCENE_SPACING,
       "SCENE",
       0,
       "Scene",
       "Calculate brush spacing relative to the scene using the stroke location"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_jitter_unit_items[] = {
      {BRUSH_ABSOLUTE_JITTER, "VIEW", 0, "View", "Jittering happens in screen space, in pixels"},
      {0, "BRUSH", 0, "Brush", "Jittering happens relative to the brush size"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem texture_clip_shape_items[] = {
      {BRUSH_TEXTURE_CLIP_SPHERE,
       "SPHERE",
       0,
       "Sphere",
       "Clip the brush texture using a circular boundary"},
      {BRUSH_TEXTURE_CLIP_RECTANGLE,
       "RECTANGLE",
       0,
       "Rectangle",
       "Clip the brush texture using a rectangular boundary"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem falloff_shape_unit_items[] = {
      {0, "SPHERE", 0, "Sphere", "Apply brush influence in a Sphere, outwards from the center"},
      {PAINT_FALLOFF_SHAPE_TUBE,
       "PROJECTED",
       0,
       "Projected",
       "Apply brush influence in a 2D circle, projected from the view"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_deformation_target_items[] = {
      {BRUSH_DEFORM_TARGET_GEOMETRY,
       "GEOMETRY",
       0,
       "Geometry",
       "Brush deformation displaces the vertices of the mesh"},
      {BRUSH_DEFORM_TARGET_CLOTH_SIM,
       "CLOTH_SIM",
       0,
       "Cloth Simulation",
       "Brush deforms the mesh by deforming the constraints of a cloth simulation"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_elastic_deform_type_items[] = {
      {BRUSH_ELASTIC_DEFORM_GRAB, "GRAB", 0, "Grab", ""},
      {BRUSH_ELASTIC_DEFORM_GRAB_BISCALE, "GRAB_BISCALE", 0, "Bi-Scale Grab", ""},
      {BRUSH_ELASTIC_DEFORM_GRAB_TRISCALE, "GRAB_TRISCALE", 0, "Tri-Scale Grab", ""},
      {BRUSH_ELASTIC_DEFORM_SCALE, "SCALE", 0, "Scale", ""},
      {BRUSH_ELASTIC_DEFORM_TWIST, "TWIST", 0, "Twist", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_snake_hook_deform_type_items[] = {
      {BRUSH_SNAKE_HOOK_DEFORM_FALLOFF,
       "FALLOFF",
       0,
       "Radius Falloff",
       "Applies the brush falloff in the tip of the brush"},
      {BRUSH_SNAKE_HOOK_DEFORM_ELASTIC,
       "ELASTIC",
       0,
       "Elastic",
       "Modifies the entire mesh using elastic deform"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_plane_inversion_mode_items[] = {
      {BRUSH_PLANE_INVERT_DISPLACEMENT,
       "INVERT_DISPLACEMENT",
       0,
       "Invert Displacement",
       "Displace the vertices away from the plane."},
      {BRUSH_PLANE_SWAP_HEIGHT_AND_DEPTH,
       "SWAP_DEPTH_AND_HEIGHT",
       0,
       "Swap Height and Depth",
       "Swap the roles of Height and Depth."},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_project_ray_direction_type_items[] = {
      {BRUSH_PROJECT_RAY_DIRECTION_VIEW_NORMAL,
       "VIEW_NORMAL",
       0,
       "View Normal",
       "Project the vertices along the view normal."},
      {BRUSH_PROJECT_RAY_DIRECTION_PLANE_NORMAL,
       "PLANE_NORMAL",
       0,
       "Plane Normal",
       "Project the vertices along the plane normal."},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_cloth_deform_type_items[] = {
      {BRUSH_CLOTH_DEFORM_DRAG, "DRAG", 0, "Drag", ""},
      {BRUSH_CLOTH_DEFORM_PUSH, "PUSH", 0, "Push", ""},
      {BRUSH_CLOTH_DEFORM_PINCH_POINT, "PINCH_POINT", 0, "Pinch Point", ""},
      {BRUSH_CLOTH_DEFORM_PINCH_PERPENDICULAR,
       "PINCH_PERPENDICULAR",
       0,
       "Pinch Perpendicular",
       ""},
      {BRUSH_CLOTH_DEFORM_INFLATE, "INFLATE", 0, "Inflate", ""},
      {BRUSH_CLOTH_DEFORM_GRAB, "GRAB", 0, "Grab", ""},
      {BRUSH_CLOTH_DEFORM_EXPAND, "EXPAND", 0, "Expand", ""},
      {BRUSH_CLOTH_DEFORM_SNAKE_HOOK, "SNAKE_HOOK", 0, "Snake Hook", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_cloth_force_falloff_type_items[] = {
      {BRUSH_CLOTH_FORCE_FALLOFF_RADIAL, "RADIAL", 0, "Radial", ""},
      {BRUSH_CLOTH_FORCE_FALLOFF_PLANE, "PLANE", 0, "Plane", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_boundary_falloff_type_items[] = {
      {BRUSH_BOUNDARY_FALLOFF_CONSTANT,
       "CONSTANT",
       0,
       "Constant",
       "Applies the same deformation in the entire boundary"},
      {BRUSH_BOUNDARY_FALLOFF_RADIUS,
       "RADIUS",
       0,
       "Brush Radius",
       "Applies the deformation in a localized area limited by the brush radius"},
      {BRUSH_BOUNDARY_FALLOFF_LOOP,
       "LOOP",
       0,
       "Loop",
       "Applies the brush falloff in a loop pattern"},
      {BRUSH_BOUNDARY_FALLOFF_LOOP_INVERT,
       "LOOP_INVERT",
       0,
       "Loop and Invert",
       "Applies the falloff radius in a loop pattern, inverting the displacement direction in "
       "each pattern repetition"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_cloth_simulation_area_type_items[] = {
      {BRUSH_CLOTH_SIMULATION_AREA_LOCAL,
       "LOCAL",
       0,
       "Local",
       "Simulates only a specific area around the brush limited by a fixed radius"},
      {BRUSH_CLOTH_SIMULATION_AREA_GLOBAL, "GLOBAL", 0, "Global", "Simulates the entire mesh"},
      {BRUSH_CLOTH_SIMULATION_AREA_DYNAMIC,
       "DYNAMIC",
       0,
       "Dynamic",
       "The active simulation area moves with the brush"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_smooth_deform_type_items[] = {
      {BRUSH_SMOOTH_DEFORM_LAPLACIAN,
       "LAPLACIAN",
       0,
       "Laplacian",
       "Smooths the surface and the volume"},
      {BRUSH_SMOOTH_DEFORM_SURFACE,
       "SURFACE",
       0,
       "Surface",
       "Smooths the surface of the mesh, preserving the volume"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_pose_deform_type_items[] = {
      {BRUSH_POSE_DEFORM_ROTATE_TWIST, "ROTATE_TWIST", 0, "Rotate/Twist", ""},
      {BRUSH_POSE_DEFORM_SCALE_TRANSLATE, "SCALE_TRANSLATE", 0, "Scale/Translate", ""},
      {BRUSH_POSE_DEFORM_SQUASH_STRETCH, "SQUASH_STRETCH", 0, "Squash & Stretch", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_pose_origin_type_items[] = {
      {BRUSH_POSE_ORIGIN_TOPOLOGY,
       "TOPOLOGY",
       0,
       "Topology",
       "Sets the rotation origin automatically using the topology and shape of the mesh as a "
       "guide"},
      {BRUSH_POSE_ORIGIN_FACE_SETS,
       "FACE_SETS",
       0,
       "Face Sets",
       "Creates a pose segment per face set, starting from the active face set"},
      {BRUSH_POSE_ORIGIN_FACE_SETS_FK,
       "FACE_SETS_FK",
       0,
       "Face Sets FK",
       "Simulates an FK deformation using the face set under the cursor as control"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_smear_deform_type_items[] = {
      {BRUSH_SMEAR_DEFORM_DRAG, "DRAG", 0, "Drag", ""},
      {BRUSH_SMEAR_DEFORM_PINCH, "PINCH", 0, "Pinch", ""},
      {BRUSH_SMEAR_DEFORM_EXPAND, "EXPAND", 0, "Expand", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_slide_deform_type_items[] = {
      {BRUSH_SLIDE_DEFORM_DRAG, "DRAG", 0, "Drag", ""},
      {BRUSH_SLIDE_DEFORM_PINCH, "PINCH", 0, "Pinch", ""},
      {BRUSH_SLIDE_DEFORM_EXPAND, "EXPAND", 0, "Expand", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem brush_boundary_deform_type_items[] = {
      {BRUSH_BOUNDARY_DEFORM_BEND, "BEND", 0, "Bend", ""},
      {BRUSH_BOUNDARY_DEFORM_EXPAND, "EXPAND", 0, "Expand", ""},
      {BRUSH_BOUNDARY_DEFORM_INFLATE, "INFLATE", 0, "Inflate", ""},
      {BRUSH_BOUNDARY_DEFORM_GRAB, "GRAB", 0, "Grab", ""},
      {BRUSH_BOUNDARY_DEFORM_TWIST, "TWIST", 0, "Twist", ""},
      {BRUSH_BOUNDARY_DEFORM_SMOOTH, "SMOOTH", 0, "Smooth", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  srna = RNA_def_struct(brna, "Brush", "ID");
  RNA_def_struct_ui_text(
      srna, "Brush", "Brush data-block for storing brush settings for painting and sculpting");
  RNA_def_struct_ui_icon(srna, ICON_BRUSH_DATA);

  prop = RNA_def_property(srna, "is_curve_patch_snapshot", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop, "rna_Brush_is_curve_patch_snapshot_get", nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Is Curve Patch Snapshot",
                           "The brush is the private snapshot a Curve Patch effect stamps with, "
                           "not a brush the user manages");

  prop = RNA_def_property(srna, "curve_patch_source_name", PROP_STRING, PROP_NONE);
  RNA_def_property_string_funcs(prop,
                                "rna_Brush_curve_patch_source_name_get",
                                "rna_Brush_curve_patch_source_name_length",
                                nullptr);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Curve Patch Source Name",
                           "For a Curve Patch snapshot, the name of the brush it was duplicated "
                           "from; empty otherwise or when unknown");
  prop = RNA_def_property(srna, "has_unsaved_changes", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop,
                           "Has unsaved changes",
                           "Indicates that there are any user visible changes since the brush has "
                           "been imported or read from the file");

  /* enums */
  prop = RNA_def_property(srna, "blend", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, prop_blend_items);
  RNA_def_property_ui_text(prop, "Blending Mode", "Brush blending mode");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_COLOR);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /**
   * Begin per-mode brush type properties.
   *
   * keep in sync with #BKE_paint_get_tool_prop_id_from_paintmode
   */
  prop = RNA_def_property(srna, "sculpt_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "sculpt_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_sculpt_brush_type_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_drag_kind_update");

  prop = RNA_def_property(srna, "vertex_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "vertex_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_vertex_brush_type_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "weight_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "weight_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_weight_brush_type_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "image_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "image_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_image_brush_type_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, NC_SPACE | ND_SPACE_IMAGE, "rna_Brush_update");

  prop = RNA_def_property(srna, "gpencil_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "gpencil_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_gpencil_types_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "gpencil_vertex_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "gpencil_vertex_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_gpencil_vertex_types_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "gpencil_sculpt_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "gpencil_sculpt_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_gpencil_sculpt_types_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "gpencil_weight_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "gpencil_weight_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_gpencil_weight_types_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curves_sculpt_brush_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "curves_sculpt_brush_type");
  RNA_def_property_enum_items(prop, rna_enum_brush_curves_sculpt_brush_type_items);
  RNA_def_property_ui_text(prop, "Brush Type", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_CURVES);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /** End per mode brush type properties. */

  prop = RNA_def_property(srna, "direction", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "flag");
  RNA_def_property_enum_items(prop, prop_direction_items);
  RNA_def_property_enum_funcs(prop, nullptr, nullptr, "rna_Brush_direction_itemf");
  RNA_def_property_ui_text(prop, "Direction", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "stroke_method", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, sculpt_stroke_method_items);
  RNA_def_property_enum_funcs(prop, nullptr, nullptr, "rna_Brush_stroke_itemf");
  RNA_def_property_ui_text(prop, "Stroke Method", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_GPENCIL);
  RNA_def_property_update(prop, 0, "rna_Brush_stroke_update");

  prop = RNA_def_property(srna, "sculpt_plane", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_sculpt_plane_items);
  RNA_def_property_ui_text(prop, "Sculpt Plane", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "mask_tool", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_mask_tool_items);
  RNA_def_property_ui_text(prop, "Mask Tool", "");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_MASK);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_distance_falloff_preset", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_brush_curve_preset_items);
  RNA_def_property_ui_text(prop, "Falloff Curve Preset", "");
  RNA_def_property_translation_context(prop,
                                       BLT_I18NCONTEXT_ID_CURVE_LEGACY); /* Abusing id_curve :/ */
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "deform_target", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_deformation_target_items);
  RNA_def_property_ui_text(
      prop, "Deformation Target", "How the deformation of the brush will affect the object");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "elastic_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_elastic_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "snake_hook_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_snake_hook_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "plane_inversion_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_plane_inversion_mode_items);
  RNA_def_property_ui_text(prop, "Inversion Mode", "Inversion Mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "project_ray_direction_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_project_ray_direction_type_items);
  RNA_def_property_ui_text(prop, "Ray Direction", "Ray Direction");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "minimum_distance", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "minimum_distance");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, 0.0f, 10.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.1, 3);
  RNA_def_property_ui_text(prop,
                           "Minimum Distance",
                           "Minimum distance to other scene objects after projecting onto them");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_cloth_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_drag_kind_update");

  prop = RNA_def_property(srna, "cloth_force_falloff_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_cloth_force_falloff_type_items);
  RNA_def_property_ui_text(
      prop, "Force Falloff", "Shape used in the brush to apply force to the cloth");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_simulation_area_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_cloth_simulation_area_type_items);
  RNA_def_property_ui_text(
      prop,
      "Simulation Area",
      "Part of the mesh that is going to be simulated when the stroke is active");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "boundary_falloff_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_boundary_falloff_type_items);
  RNA_def_property_ui_text(
      prop, "Boundary Falloff", "How the brush falloff is applied across the boundary");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "smooth_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_smooth_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_smooth_preserve_layers", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "use_smooth_preserve_layers", 1);
  RNA_def_property_ui_text(
      prop,
      "Preserve Layers",
      "Smooth the active sculpt layer's own shape instead of the composed surface, so the layers "
      "below are not flattened into the recorded stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "smear_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_smear_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "slide_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_slide_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "boundary_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_boundary_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "pose_deform_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_pose_deform_type_items);
  RNA_def_property_ui_text(prop, "Deformation", "Deformation type that is used in the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "pose_origin_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_pose_origin_type_items);
  RNA_def_property_ui_text(prop,
                           "Rotation Origins",
                           "Method to set the rotation origins for the segments of the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "jitter_unit", PROP_ENUM, PROP_NONE); /* as an enum */
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "flag");
  RNA_def_property_enum_items(prop, brush_jitter_unit_items);
  RNA_def_property_ui_text(
      prop, "Jitter Unit", "Jitter in screen space or relative to brush size");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "texture_clip_shape", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "texture_clip_shape");
  RNA_def_property_enum_items(prop, texture_clip_shape_items);
  RNA_def_property_ui_text(
      prop, "Texture Clip", "Shape used to clip the brush texture when stamping");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "falloff_shape", PROP_ENUM, PROP_NONE); /* as an enum */
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "falloff_shape");
  RNA_def_property_enum_items(prop, falloff_shape_unit_items);
  RNA_def_property_ui_text(prop, "Falloff Shape", "Use projected or spherical falloff");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* number values */
  prop = RNA_def_property(srna, "size", PROP_INT, PROP_PIXEL_DIAMETER);
  RNA_def_property_int_funcs(prop, nullptr, "rna_Brush_set_size", nullptr);
  RNA_def_property_range(prop, 1, MAX_BRUSH_PIXEL_DIAMETER * 10);
  RNA_def_property_ui_range(prop, 1, MAX_BRUSH_PIXEL_DIAMETER, 1, -1);
  RNA_def_property_ui_text(prop, "Size", "Diameter of the brush in pixels");
  RNA_def_property_update(prop, 0, "rna_Brush_size_update");

  prop = RNA_def_property(srna, "unprojected_size", PROP_FLOAT, PROP_DISTANCE_DIAMETER);
  RNA_def_property_float_funcs(prop, nullptr, "rna_Brush_set_unprojected_size", nullptr);
  RNA_def_property_range(prop, 0.001, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.001, 1, 1, -1);
  RNA_def_property_ui_text(prop, "Unprojected Size", "Diameter of brush in Blender units");
  RNA_def_property_update(prop, 0, "rna_Brush_size_update");

  prop = RNA_def_property(srna, "input_samples", PROP_INT, PROP_UNSIGNED);
  RNA_def_property_int_sdna(prop, nullptr, "input_samples");
  RNA_def_property_range(prop, 1, PAINT_MAX_INPUT_SAMPLES);
  RNA_def_property_ui_range(prop, 1, PAINT_MAX_INPUT_SAMPLES, 1, -1);
  RNA_def_property_ui_text(
      prop,
      "Input Samples",
      "Number of input samples to average together to smooth the brush stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "jitter", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "jitter");
  RNA_def_property_range(prop, 0.0f, 1000.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.1, 4);
  RNA_def_property_ui_text(prop, "Jitter", "Jitter the position of the brush while painting");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "jitter_absolute", PROP_INT, PROP_PIXEL);
  RNA_def_property_int_sdna(prop, nullptr, "jitter_absolute");
  RNA_def_property_range(prop, 0, 1000000);
  RNA_def_property_ui_text(
      prop, "Jitter", "Jitter the position of the brush in pixels while painting");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "jitter_axis", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "jitter_axis");
  RNA_def_property_enum_items(prop, brush_jitter_axis_items);
  RNA_def_property_ui_text(
      prop, "Jitter Axis", "Which axes the position jitter moves the stamp along");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "spacing", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "spacing");
  RNA_def_property_range(prop, 1, 1000);
  RNA_def_property_ui_range(prop, 1, 500, 5, -1);
  RNA_def_property_ui_text(
      prop, "Spacing", "Spacing between brush daubs as a percentage of brush diameter");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "size_random", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "size_random");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Size Random",
                           "Randomly vary the stamp size with every stroke step: dab strokes vary "
                           "it symmetrically by up to half this amount around the base size, "
                           "Curve Patch stamps only shrink by it");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "strength_random", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "strength_random");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Strength Random",
                           "Randomly lower the stamp strength with every stroke step "
                           "by up to this fraction");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "spacing_random", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "spacing_random");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Spacing Random",
                           "Randomly shrink the spacing between stamps with every stroke step by "
                           "up to this fraction; strokes never grow sparser than the base spacing");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "random_seed_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "random_seed_mode");
  RNA_def_property_enum_items(prop, brush_random_seed_mode_items);
  RNA_def_property_ui_text(prop,
                           "Random Seed Mode",
                           "Where the stroke's random sequence comes from (angles, sizes, "
                           "strengths, flips)");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "random_seed", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "random_seed");
  RNA_def_property_range(prop, 0, INT32_MAX);
  RNA_def_property_ui_text(
      prop, "Random Seed", "Base seed used by the Per Stamp and Manual random seed modes");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "grad_spacing", PROP_INT, PROP_PIXEL);
  RNA_def_property_int_sdna(prop, nullptr, "gradient_spacing");
  RNA_def_property_range(prop, 1, 10000);
  RNA_def_property_ui_range(prop, 1, 10000, 5, -1);
  RNA_def_property_ui_text(
      prop, "Gradient Spacing", "Spacing before brush gradient goes full circle");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_color_jitter", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_JITTER_COLOR);
  RNA_def_property_ui_text(prop, "Use Color Jitter", "Jitter brush color");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "hue_jitter", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "hsv_jitter[0]");
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1, 0.05, 2);
  RNA_def_property_ui_text(prop, "Hue Jitter", "Color jitter effect on hue");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "saturation_jitter", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "hsv_jitter[1]");
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1, 0.05, 2);
  RNA_def_property_ui_text(prop, "Saturation Jitter", "Color jitter effect on saturation");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "value_jitter", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "hsv_jitter[2]");
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1, 0.05, 2);
  RNA_def_property_ui_text(prop, "Value Jitter", "Color jitter effect on value");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_stroke_random_hue", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "color_jitter_flag", BRUSH_COLOR_JITTER_USE_HUE_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  prop = RNA_def_property(srna, "use_stroke_random_sat", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "color_jitter_flag", BRUSH_COLOR_JITTER_USE_SAT_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  prop = RNA_def_property(srna, "use_stroke_random_val", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "color_jitter_flag", BRUSH_COLOR_JITTER_USE_VAL_AT_STROKE);
  RNA_def_property_ui_icon(prop, ICON_GP_SELECT_STROKES, 0);
  RNA_def_property_ui_text(prop, "Stroke Random", "Use randomness at stroke level");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  prop = RNA_def_property(srna, "use_random_press_hue", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "color_jitter_flag", BRUSH_COLOR_JITTER_USE_HUE_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  prop = RNA_def_property(srna, "use_random_press_sat", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "color_jitter_flag", BRUSH_COLOR_JITTER_USE_SAT_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  prop = RNA_def_property(srna, "use_random_press_val", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "color_jitter_flag", BRUSH_COLOR_JITTER_USE_VAL_RAND_PRESS);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure", "Use pressure to modulate randomness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  prop = RNA_def_property(srna, "curve_random_hue", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_hue");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_random_saturation", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_saturation");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_random_value", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_rand_value");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(prop, "Random Curve", "Curve used for modulating effect");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_size", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_size");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(
      prop, "Pressure Size Mapping", "Curve used to map pressure to brush size");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_strength", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_strength");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(
      prop, "Pressure Strength Mapping", "Curve used to map pressure to brush strength");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_jitter", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_jitter");
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_ui_text(
      prop, "Pressure Jitter Mapping", "Curve used to map pressure to brush jitter");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "smooth_stroke_radius", PROP_INT, PROP_PIXEL);
  RNA_def_property_range(prop, 10, 200);
  RNA_def_property_ui_text(
      prop, "Smooth Stroke Radius", "Minimum distance from last point before stroke continues");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "smooth_stroke_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_range(prop, 0.5, 0.99);
  RNA_def_property_ui_text(prop, "Smooth Stroke Factor", "Higher values give a smoother stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "rate", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "rate");
  RNA_def_property_range(prop, 0.0001f, 10000.0f);
  RNA_def_property_ui_range(prop, 0.01f, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop, "Rate", "Interval between paints for Airbrush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_float_sdna(prop, nullptr, "color");
  RNA_def_property_ui_text(prop, "Color", "");
  RNA_def_property_update(prop, 0, "rna_Brush_color_update");

  prop = RNA_def_property(srna, "secondary_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_float_sdna(prop, nullptr, "secondary_color");
  RNA_def_property_ui_text(prop, "Secondary Color", "");
  RNA_def_property_update(prop, 0, "rna_Brush_color_update");

  prop = RNA_def_property(srna, "weight", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop, "Weight", "Vertex weight when brush is applied");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "strength", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "alpha");
  RNA_def_property_range(prop, 0.0f, 10.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop, "Strength", "How powerful the effect of the brush is when applied");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "flow", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "flow");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop, "Flow", "Amount of paint that is applied per stroke sample");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "wet_mix", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "wet_mix");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop, "Wet Mix", "Amount of paint that is picked from the surface into the brush color");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "wet_persistence", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "wet_persistence");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop,
      "Wet Persistence",
      "Amount of wet paint that stays in the brush after applying paint to the surface");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "density", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "density");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop, "Density", "Amount of random elements that are going to be affected by the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "tip_scale_x", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "tip_scale_x");
  RNA_def_property_range(prop, 0.0001f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0001f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop, "Tip Scale X", "Scale of the brush tip in the X axis");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_hardness_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_HARDNESS_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure for Hardness", "Use pressure to modulate hardness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "invert_hardness_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "paint_flags", BRUSH_PAINT_HARDNESS_PRESSURE_INVERT);
  RNA_def_property_ui_icon(prop, ICON_ARROW_LEFTRIGHT, 0);
  RNA_def_property_ui_text(
      prop, "Invert Pressure for Hardness", "Invert the modulation of pressure in hardness");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_flow_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_FLOW_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure for Flow", "Use pressure to modulate flow");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_flow_2d", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_USE_FLOW_2D);
  RNA_def_property_ui_text(prop,
                           "Use Flow (2D)",
                           "Apply the Flow value to every dab of the 2D canvas: low Flow builds "
                           "the paint up over overlapping stamps instead of painting at full "
                           "Strength right away");
  RNA_def_property_update(prop, 0, "rna_Brush_use_flow_2d_update");

  prop = RNA_def_property(srna, "invert_flow_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_FLOW_PRESSURE_INVERT);
  RNA_def_property_ui_icon(prop, ICON_ARROW_LEFTRIGHT, 0);
  RNA_def_property_ui_text(
      prop, "Invert Pressure for Flow", "Invert the modulation of pressure in flow");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_wet_mix_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_WET_MIX_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure for Wet Mix", "Use pressure to modulate wet mix");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "invert_wet_mix_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_WET_MIX_PRESSURE_INVERT);
  RNA_def_property_ui_icon(prop, ICON_ARROW_LEFTRIGHT, 0);
  RNA_def_property_ui_text(
      prop, "Invert Pressure for Wet Mix", "Invert the modulation of pressure in wet mix");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_wet_persistence_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "paint_flags", BRUSH_PAINT_WET_PERSISTENCE_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Use Pressure for Wet Persistence", "Use pressure to modulate wet persistence");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "invert_wet_persistence_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "paint_flags", BRUSH_PAINT_WET_PERSISTENCE_PRESSURE_INVERT);
  RNA_def_property_ui_icon(prop, ICON_ARROW_LEFTRIGHT, 0);
  RNA_def_property_ui_text(prop,
                           "Invert Pressure for Wet Persistence",
                           "Invert the modulation of pressure in wet persistence");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_density_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_DENSITY_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Use Pressure for Density", "Use pressure to modulate density");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "invert_density_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "paint_flags", BRUSH_PAINT_DENSITY_PRESSURE_INVERT);
  RNA_def_property_ui_icon(prop, ICON_ARROW_LEFTRIGHT, 0);
  RNA_def_property_ui_text(
      prop, "Invert Pressure for Density", "Invert the modulation of pressure in density");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "dash_ratio", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "dash_ratio");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop, "Dash Ratio", "Ratio of samples in a cycle that the brush is enabled");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "dash_samples", PROP_INT, PROP_UNSIGNED);
  RNA_def_property_int_sdna(prop, nullptr, "dash_samples");
  RNA_def_property_range(prop, 1, 10000);
  RNA_def_property_ui_range(prop, 1, 10000, 5, -1);
  RNA_def_property_ui_text(
      prop, "Dash Length", "Length of a dash cycle measured in stroke samples");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "plane_offset", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "plane_offset");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, -2.0f, 2.0f);
  RNA_def_property_ui_range(prop, -0.5f, 0.5f, 0.001, 3);
  RNA_def_property_ui_text(
      prop,
      "Plane Offset",
      "Adjust plane on which the brush acts towards or away from the object surface");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "plane_trim", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "plane_trim");
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Plane Trim",
      "If a vertex is further away from offset plane than this, then it is not affected");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "height", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "height");
  RNA_def_property_float_default(prop, 0.5f);
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 0.2f, 1, 3);
  RNA_def_property_ui_text(
      prop,
      "Brush Height",
      "Affectable height of brush (i.e. the layer height for the layer tool)");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "plane_depth", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "plane_depth");
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop,
                           "Depth",
                           "The maximum distance below the plane for affected vertices. "
                           "Increasing the depth affects vertices farther below the plane.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "plane_height", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "plane_height");
  RNA_def_property_float_default(prop, 1.0f);
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop,
                           "Height",
                           "The maximum distance above the plane for affected vertices. "
                           "Increasing the height affects vertices farther above the plane.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "stabilize_normal", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "stabilize_normal");
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop,
                           "Stabilize Normal",
                           "How stable the plane normal is over the course of the stroke. "
                           "A value of 0 corresponds to using the current normal, "
                           "and a value of 1 corresponds to using the initial normal.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "stabilize_plane", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "stabilize_plane");
  RNA_def_property_float_default(prop, 0.0f);
  RNA_def_property_range(prop, 0, 1.0f);
  RNA_def_property_ui_range(prop, 0, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop,
                           "Stabilize Center",
                           "How stable the plane center is over the course of the stroke. "
                           "A value of 0 corresponds to using the current center, "
                           "and a value of 1 corresponds to using the initial center.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "texture_sample_bias", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "texture_sample_bias");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, -1, 1);
  RNA_def_property_ui_text(prop, "Texture Sample Bias", "Value added to texture samples");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_enum(srna,
                      "texture_data_mode",
                      brush_texture_data_mode_items,
                      BRUSH_TEXTURE_DATA_MODE_NONE,
                      "Texture Data Mode",
                      "How texture affects brush behavior");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "texture_threshold", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "texture_threshold");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Threshold",
      "Alpha threshold for binary texture mode (faces above threshold receive the Face Set ID)");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_invert_texture_alpha", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_TEXTURE_INVERT_ALPHA);
  RNA_def_property_ui_text(
      prop, "Invert Alpha", "Invert alpha channel (white skips, black receives the Face Set ID)");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "face_set_id", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "face_set_id");
  RNA_def_property_int_default(prop, 0);
  RNA_def_property_range(prop, 0, INT_MAX);
  RNA_def_property_ui_text(
      prop, "Face Set ID", "Face Set ID to assign (0 = auto-generate on first stroke)");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_write_face_sets", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_negative_sdna(prop, nullptr, "flag2", BRUSH_DISABLE_FACE_SET_WRITE);
  RNA_def_property_ui_text(
      prop, "Write to Face Sets", "Assign sampled texture data to Face Sets during the stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_write_color_attribute", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Brush_use_write_color_attribute_get", "rna_Brush_use_write_color_attribute_set");
  RNA_def_property_ui_text(
      prop,
      "Write to Color Attribute",
      "Simultaneously write sampled texture values to the active color attribute");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "write_color_channel", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "vcol_channel");
  RNA_def_property_enum_items(prop, brush_write_color_channel_items);
  RNA_def_property_enum_default(prop, BRUSH_VCOL_CHANNEL_RGB);
  RNA_def_property_ui_text(
      prop, "Color Channel", "Which channel of the color attribute to write to");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "write_color_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "vcol_mode");
  RNA_def_property_enum_items(prop, brush_write_color_mode_items);
  RNA_def_property_enum_default(prop, BRUSH_VCOL_MODE_MASK);
  RNA_def_property_ui_text(
      prop, "Color Mode", "How sampled texture values are written to the color attribute");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_color_as_displacement", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_USE_COLOR_AS_DISPLACEMENT);
  RNA_def_property_ui_text(
      prop,
      "Vector Displacement",
      "Handle each pixel color as individual vector for displacement (area plane mapping only)");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "normal_weight", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "normal_weight");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Normal Weight", "How much grab will pull vertices out of surface during a grab");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "elastic_deform_volume_preservation", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "elastic_deform_volume_preservation");
  RNA_def_property_range(prop, 0.0f, 0.9f);
  RNA_def_property_ui_range(prop, 0.0f, 0.9f, 0.01f, 3);
  RNA_def_property_ui_text(prop,
                           "Volume Preservation",
                           "Poisson ratio for elastic deformation. Higher values preserve volume "
                           "more, but also lead to more bulging.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "rake_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "rake_factor");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, 0.0f, 10.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop, "Rake", "How much grab will follow cursor rotation");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "crease_pinch_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "crease_pinch_factor");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop, "Crease Brush Pinch Factor", "How much the crease brush pinches");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "pose_offset", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "pose_offset");
  RNA_def_property_range(prop, 0.0f, 2.0f);
  RNA_def_property_ui_text(
      prop, "Pose Origin Offset", "Offset of the pose origin in relation to the brush radius");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "disconnected_distance_max", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "disconnected_distance_max");
  RNA_def_property_range(prop, 0.0f, 10.0f);
  RNA_def_property_ui_text(prop,
                           "Max Element Distance",
                           "Maximum distance to search for disconnected loose parts in the mesh");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "boundary_offset", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "boundary_offset");
  RNA_def_property_range(prop, 0.0f, 30.0f);
  RNA_def_property_ui_text(prop,
                           "Boundary Origin Offset",
                           "Offset of the boundary origin in relation to the brush radius");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "surface_smooth_shape_preservation", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "surface_smooth_shape_preservation");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Shape Preservation", "How much of the original shape is preserved when smoothing");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "surface_smooth_current_vertex", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "surface_smooth_current_vertex");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Per Vertex Displacement",
      "How much the position of each individual vertex influences the final result");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "surface_smooth_iterations", PROP_INT, PROP_UNSIGNED);
  RNA_def_property_int_sdna(prop, nullptr, "surface_smooth_iterations");
  RNA_def_property_range(prop, 1, 10);
  RNA_def_property_ui_range(prop, 1, 10, 1, 3);
  RNA_def_property_ui_text(prop, "Iterations", "Number of smoothing iterations per brush step");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "multiplane_scrape_angle", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "multiplane_scrape_angle");
  RNA_def_property_range(prop, 0.0f, 160.0f);
  RNA_def_property_ui_text(prop, "Plane Angle", "Angle between the planes of the crease");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "pose_smooth_iterations", PROP_INT, PROP_UNSIGNED);
  RNA_def_property_int_sdna(prop, nullptr, "pose_smooth_iterations");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_text(
      prop,
      "Smooth Iterations",
      "Smooth iterations applied after calculating the pose factor of each vertex");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "pose_ik_segments", PROP_INT, PROP_UNSIGNED);
  RNA_def_property_int_sdna(prop, nullptr, "pose_ik_segments");
  RNA_def_property_range(prop, 1, 20);
  RNA_def_property_ui_range(prop, 1, 20, 1, 3);
  RNA_def_property_ui_text(
      prop,
      "Pose IK Segments",
      "Number of segments of the inverse kinematics chain that will deform the mesh");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "tip_roundness", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "tip_roundness");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop, "Tip Roundness", "Roundness of the brush tip");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_mass", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "cloth_mass");
  RNA_def_property_range(prop, 0.01f, 2.0f);
  RNA_def_property_ui_text(prop, "Cloth Mass", "Mass of each simulation particle");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_damping", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "cloth_damping");
  RNA_def_property_range(prop, 0.01f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Cloth Damping", "How much the applied forces are propagated through the cloth");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_sim_limit", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "cloth_sim_limit");
  RNA_def_property_range(prop, 0.1f, 10.0f);
  RNA_def_property_ui_text(
      prop,
      "Simulation Limit",
      "Factor added relative to the size of the radius to limit the cloth simulation effects");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_sim_falloff", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "cloth_sim_falloff");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Simulation Falloff",
                           "Area to apply deformation falloff to the effects of the simulation");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cloth_constraint_softbody_strength", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "cloth_constraint_softbody_strength");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Soft Body Plasticity",
      "How much the cloth preserves the original shape, acting as a soft body");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "hardness", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "hardness");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Hardness", "How close the brush falloff starts from the edge of the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "auto_smooth_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "autosmooth_factor");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(
      prop, "Auto-Smooth", "Amount of smoothing to automatically apply to each stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "topology_rake_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "topology_rake_factor");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop,
                           "Topology Rake",
                           "Automatically align edges to the brush direction to "
                           "generate cleaner topology and define sharp features. "
                           "Best used on low-poly meshes as it has a performance impact.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "tilt_strength_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "tilt_strength_factor");
  RNA_def_property_float_default(prop, 0);
  RNA_def_property_range(prop, -1.0f, 1.0f);
  RNA_def_property_ui_range(prop, -1.0f, 1.0f, 0.001, 3);
  RNA_def_property_ui_text(prop,
                           "Tilt Strength",
                           "How much the tilt of the pen will affect the brush. Negative values "
                           "indicate inverting the tilt directions.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "normal_radius_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "normal_radius_factor");
  RNA_def_property_range(prop, 0.0f, 2.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.001, 3);
  RNA_def_property_ui_text(prop,
                           "Normal Radius",
                           "Ratio between the brush radius and the radius that is going to be "
                           "used to sample the normal");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "area_radius_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "area_radius_factor");
  RNA_def_property_range(prop, 0.0f, 2.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.001, 3);
  RNA_def_property_ui_text(prop,
                           "Area Radius",
                           "Ratio between the brush radius and the radius that is going to be "
                           "used to sample the area center");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "wet_paint_radius_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "wet_paint_radius_factor");
  RNA_def_property_range(prop, 0.0f, 2.0f);
  RNA_def_property_ui_range(prop, 0.0f, 2.0f, 0.001, 3);
  RNA_def_property_ui_text(prop,
                           "Wet Paint Radius",
                           "Ratio between the brush radius and the radius that is going to be "
                           "used to sample the color to blend in wet paint");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "stencil_pos", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_float_sdna(prop, nullptr, "stencil_pos");
  RNA_def_property_array(prop, 2);
  RNA_def_property_ui_text(prop, "Stencil Position", "Position of stencil in viewport");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "stencil_dimension", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_float_sdna(prop, nullptr, "stencil_dimension");
  RNA_def_property_array(prop, 2);
  RNA_def_property_ui_text(prop, "Stencil Dimensions", "Dimensions of stencil in viewport");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "mask_stencil_pos", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_float_sdna(prop, nullptr, "mask_stencil_pos");
  RNA_def_property_array(prop, 2);
  RNA_def_property_ui_text(prop, "Mask Stencil Position", "Position of mask stencil in viewport");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "mask_stencil_dimension", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_float_sdna(prop, nullptr, "mask_stencil_dimension");
  RNA_def_property_array(prop, 2);
  RNA_def_property_ui_text(
      prop, "Mask Stencil Dimensions", "Dimensions of mask stencil in viewport");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "sharp_threshold", PROP_FLOAT, PROP_NONE);
  RNA_def_property_range(prop, 0.0, 100.0);
  RNA_def_property_ui_range(prop, 0.0, 1.0, 1, 3);
  RNA_def_property_float_sdna(prop, nullptr, "sharp_threshold");
  RNA_def_property_ui_text(
      prop, "Sharp Threshold", "Threshold below which, no sharpening is done");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "fill_threshold", PROP_FLOAT, PROP_NONE);
  RNA_def_property_range(prop, 0.0, 100.0);
  RNA_def_property_ui_range(prop, 0.0, 1.0, 1, 3);
  RNA_def_property_float_sdna(prop, nullptr, "fill_threshold");
  RNA_def_property_ui_text(
      prop, "Fill Threshold", "Threshold above which filling is not propagated");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "fill_value", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_funcs(
      prop, "rna_Brush_fill_value_get", "rna_Brush_fill_value_set", nullptr);
  RNA_def_property_range(prop, 0.0, 1.0);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  /* Derived from #Brush.color: there is nothing to store or animate. */
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_ui_text(prop,
                           "Fill Value",
                           "Grayscale value written by the Fill brush to non-color images; "
                           "derived from the brush color");
  RNA_def_property_update(prop, 0, "rna_Brush_color_update");

  prop = RNA_def_property(srna, "fill_value_secondary", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_funcs(
      prop, "rna_Brush_fill_value_secondary_get", "rna_Brush_fill_value_secondary_set", nullptr);
  RNA_def_property_range(prop, 0.0, 1.0);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 0.001, 3);
  /* Derived from #Brush.secondary_color: there is nothing to store or animate. */
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_ui_text(prop,
                           "Secondary Fill Value",
                           "Grayscale value written by the Fill brush to non-color images when "
                           "using the secondary color; derived from the secondary color");
  RNA_def_property_update(prop, 0, "rna_Brush_color_update");

  prop = RNA_def_property(srna, "fill_expand", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "fill_expand");
  RNA_def_property_enum_items(prop, brush_fill_expand_items);
  RNA_def_property_ui_text(prop, "Fill Mode", "How a fill click is expanded onto the UV layout");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "fill_show_wire", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "fill_show_wire", 0);
  RNA_def_property_ui_text(prop,
                           "Show Wireframe",
                           "Draw the mesh wireframe while the Fill tool is active, regardless of "
                           "the viewport overlay setting, to show where the faces are");
  RNA_def_property_update(prop, 0, "rna_Brush_fill_show_wire_update");

  prop = RNA_def_property(srna, "blur_kernel_radius", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "blur_kernel_radius");
  RNA_def_property_range(prop, 1, 10000);
  RNA_def_property_ui_range(prop, 1, 50, 1, -1);
  RNA_def_property_ui_text(
      prop, "Kernel Radius", "Radius of kernel used for soften and sharpen in pixels");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "blur_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_blur_mode_items);
  RNA_def_property_ui_text(prop, "Blur Mode", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "falloff_angle", PROP_FLOAT, PROP_ANGLE);
  RNA_def_property_float_sdna(prop, nullptr, "falloff_angle");
  RNA_def_property_range(prop, 0, M_PI_2);
  RNA_def_property_ui_text(
      prop,
      "Falloff Angle",
      "Paint most on faces pointing towards the view according to this angle");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* flag */
  prop = RNA_def_property(srna, "use_original_normal", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_ORIGINAL_NORMAL);
  RNA_def_property_ui_text(prop,
                           "Original Normal",
                           "When locked keep using normal of surface where stroke was initiated");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_original_plane", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_ORIGINAL_PLANE);
  RNA_def_property_ui_text(
      prop,
      "Original Plane",
      "When locked keep using the plane origin of surface where stroke was initiated");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_scene_spacing", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "flag");
  RNA_def_property_enum_items(prop, brush_spacing_unit_items);
  RNA_def_property_ui_text(
      prop, "Spacing Distance", "Calculate the brush spacing using view or scene distance");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_grab_active_vertex", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_GRAB_ACTIVE_VERTEX);
  RNA_def_property_ui_text(
      prop,
      "Grab Active Vertex",
      "Apply the maximum grab strength to the active vertex instead of the cursor location");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_grab_silhouette", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_GRAB_SILHOUETTE);
  RNA_def_property_ui_text(
      prop, "Grab Silhouette", "Grabs trying to automask the silhouette of the object");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_antialiasing", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "sampling_flag", BRUSH_PAINT_ANTIALIASING);
  RNA_def_property_ui_text(prop, "Anti-Aliasing", "Smooths the edges of the strokes");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_multiplane_scrape_dynamic", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_MULTIPLANE_SCRAPE_DYNAMIC);
  RNA_def_property_ui_text(prop,
                           "Dynamic Mode",
                           "The angle between the planes changes during the stroke to fit the "
                           "surface under the cursor");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "show_multiplane_scrape_planes_preview", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_MULTIPLANE_SCRAPE_PLANES_PREVIEW);
  RNA_def_property_ui_text(
      prop, "Show Cursor Preview", "Preview the scrape planes in the cursor during the stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pose_ik_anchored", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_POSE_IK_ANCHORED);
  RNA_def_property_ui_text(
      prop, "Keep Anchor Point", "Keep the position of the last segment in the IK chain fixed");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pose_lock_rotation", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_POSE_USE_LOCK_ROTATION);
  RNA_def_property_ui_text(prop,
                           "Lock Rotation When Scaling",
                           "Do not rotate the segment when using the scale deform mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_connected_only", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_USE_CONNECTED_ONLY);
  RNA_def_property_ui_text(prop, "Connected Only", "Affect only topologically connected elements");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_cloth_pin_simulation_boundary", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_CLOTH_PIN_SIMULATION_BOUNDARY);
  RNA_def_property_ui_text(
      prop,
      "Pin Simulation Boundary",
      "Lock the position of the vertices in the simulation falloff area to avoid artifacts and "
      "create a softer transition with unaffected areas");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_cloth_collision", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_CLOTH_USE_COLLISION);
  RNA_def_property_ui_text(prop, "Enable Collision", "Collide with objects during the simulation");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "invert_to_scrape_fill", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_INVERT_TO_SCRAPE_FILL);
  RNA_def_property_ui_text(prop,
                           "Invert to Scrape or Fill",
                           "Use Scrape or Fill brush when inverting this brush instead of "
                           "inverting its displacement direction");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pressure_strength", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_ALPHA_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Strength Pressure", "Enable tablet pressure sensitivity for strength");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "strength_min", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "strength_min");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Minimum Strength",
                           "Lowest fraction of the pressure response kept for strength "
                           "(Substance Painter-like Minimum Flow). The strength curve output is "
                           "remapped into [Minimum Strength, 1]");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_offset_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_OFFSET_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Plane Offset Pressure", "Enable tablet pressure sensitivity for offset");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pressure_area_radius", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_AREA_RADIUS_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Area Radius Pressure", "Enable tablet pressure sensitivity for area radius");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pressure_size", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_SIZE_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(prop, "Size Pressure", "Enable tablet pressure sensitivity for size");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "size_min", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "size_min");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Minimum Size",
                           "Lowest fraction of the pressure response kept for size "
                           "(Substance Painter-like Minimum Size). The size curve output is "
                           "remapped into [Minimum Size, 1]");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pressure_jitter", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_JITTER_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Jitter Pressure", "Enable tablet pressure sensitivity for jitter");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pressure_spacing", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_SPACING_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Spacing Pressure", "Enable tablet pressure sensitivity for spacing");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_pressure_masking", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "mask_pressure");
  RNA_def_property_enum_items(prop, brush_mask_pressure_items);
  RNA_def_property_ui_text(
      prop, "Mask Pressure Mode", "Pen pressure makes texture influence smaller");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_mask_texture_invert", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_MASK_TEXTURE_INVERT);
  RNA_def_property_ui_text(
      prop,
      "Invert Mask Texture",
      "Invert the Mask Texture coverage (1 - c) after clamping, independent of Mask Source invert");
  RNA_def_property_update(prop, 0, "rna_Brush_mask_texture_invert_update");

  prop = RNA_def_property(srna, "use_texture_invert", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_TEXTURE_INVERT);
  RNA_def_property_ui_text(
      prop,
      "Invert Texture",
      "Invert the brush texture sample: the grayscale value and alpha of every texel are flipped "
      "(1 - v). With a fully opaque RGB texture this leaves an empty stamp, because the invert "
      "acts on the alpha channel; areas outside the texture keep their footprint. The effect "
      "applies once a texture is assigned to the brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "mask_texture_strength_random", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "mask_texture_strength_random");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop,
                           "Mask Influence Random",
                           "Randomly weaken the Mask Texture's clipping with every stroke step by "
                           "up to this fraction");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_inverse_smooth_pressure", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_INVERSE_SMOOTH_PRESSURE);
  RNA_def_property_ui_icon(prop, ICON_STYLUS_PRESSURE, 0);
  RNA_def_property_ui_text(
      prop, "Inverse Smooth Pressure", "Lighter pressure causes more smoothing to be applied");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_plane_trim", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_PLANE_TRIM);
  RNA_def_property_ui_text(
      prop,
      "Use Plane Trim",
      "Limit the distance from the offset plane that a vertex can be affected");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_frontface", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_FRONTFACE);
  RNA_def_property_ui_text(
      prop, "Use Front-Face", "Brush only affects vertices that face the viewer");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_frontface_falloff", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_FRONTFACE_FALLOFF);
  RNA_def_property_ui_text(
      prop, "Use Front-Face Falloff", "Blend brush influence by how much they face the front");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_smooth_stroke", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_SMOOTH_STROKE);
  RNA_def_property_ui_text(
      prop, "Smooth Stroke", "Brush lags behind mouse and follows a smoother path");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "smooth_stroke_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "smooth_stroke_mode");
  RNA_def_property_enum_items(prop, brush_smooth_stroke_mode_items);
  RNA_def_property_ui_text(
      prop,
      "Smoothing Mode",
      "How the painted point follows the raw cursor: Lag steers with a dead-zone radius, "
      "Catch-up always chases the cursor and never lags more than the radius behind");
  RNA_def_property_translation_context(prop, BLT_I18NCONTEXT_ID_BRUSH);
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_persistent", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_PERSISTENT);
  RNA_def_property_ui_text(prop, "Persistent", "Sculpt on a persistent layer of the mesh");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_layer_uniform_depth", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_LAYER_UNIFORM_DEPTH);
  RNA_def_property_ui_text(
      prop,
      "Uniform Depth",
      "Measure each stroke from a snapshot of the surface so overlapping strokes reach the same "
      "depth instead of stacking on top of each other. The snapshot is taken when sculpting with "
      "this option enabled and is kept until the option is disabled or sculpt mode is left");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_bidirectional", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_PROJECT_USE_BIDIRECTIONAL);
  RNA_def_property_ui_text(prop,
                           "Bidirectional",
                           "Project vertices both along the projection direction and its "
                           "inverse, choosing the closest intersection.");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_insert_mesh", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_INSERT_MESH);
  RNA_def_property_ui_text(
      prop,
      "Insert Mesh",
      "Build a watertight mesh from the brush stamp (vector displacement or alpha texture) "
      "instead of deforming the active mesh");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_insert_into_active", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag2", BRUSH_INSERT_INTO_ACTIVE);
  RNA_def_property_ui_text(prop,
                           "Into Active Mesh",
                           "Add the generated geometry to the active mesh instead of "
                           "creating a separate object");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "vdm_insert_quality", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "vdm_insert_quality");
  RNA_def_property_enum_items(prop, vdm_insert_quality_items);
  RNA_def_property_ui_text(
      prop, "Quality", "Grid resolution level for the generated insert-mesh stamp");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "vdm_insert_method", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "vdm_insert_method");
  RNA_def_property_enum_items(prop, vdm_insert_method_items);
  RNA_def_property_ui_text(
      prop,
      "Method",
      "How the generated insert-mesh stamp's base and black-texel cropping are built");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_accumulate", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_ACCUMULATE);
  RNA_def_property_ui_text(prop, "Accumulate", "Accumulate stroke daubs on top of each other");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_space_attenuation", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_SPACE_ATTEN);
  RNA_def_property_ui_text(
      prop,
      "Adjust Strength for Spacing",
      "Automatically adjust strength to give consistent results for different spacings");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* adaptive space is not implemented yet */
  prop = RNA_def_property(srna, "use_adaptive_space", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_ADAPTIVE_SPACE);
  RNA_def_property_ui_text(prop,
                           "Adaptive Spacing",
                           "Space daubs according to surface orientation instead of screen space");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_locked_size", PROP_ENUM, PROP_NONE); /* as an enum */
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "flag");
  RNA_def_property_enum_items(prop, brush_size_unit_items);
  RNA_def_property_ui_text(
      prop, "Size Unit", "Measure brush size relative to the view or the scene");
  RNA_def_property_update(prop, 0, "rna_Brush_use_locked_size_update");

  prop = RNA_def_property(srna, "color_type", PROP_ENUM, PROP_NONE); /* as an enum */
  RNA_def_property_enum_bitflag_sdna(prop, nullptr, "flag");
  RNA_def_property_enum_items(prop, color_gradient_items);
  RNA_def_property_enum_funcs(prop, nullptr, "rna_Brush_use_gradient_set", nullptr);
  RNA_def_property_ui_text(prop, "Color Type", "Use single color or gradient when painting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_edge_to_edge", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", BRUSH_EDGE_TO_EDGE);
  RNA_def_property_ui_text(prop, "Edge-to-Edge", "Drag anchor brush from edge-to-edge");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* only for projection paint & vertex paint, TODO: other paint modes. */
  prop = RNA_def_property(srna, "use_alpha", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_negative_sdna(prop, nullptr, "flag", BRUSH_LOCK_ALPHA);
  RNA_def_property_ui_text(
      prop, "Affect Alpha", "When this is disabled, lock alpha while painting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");


  /* Vertex Paint Channel Output */
  prop = RNA_def_property(srna, "use_vertex_paint_channel_r", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
      "rna_Brush_vertex_paint_channel_r_get",
      "rna_Brush_vertex_paint_channel_r_set");
  RNA_def_property_ui_text(prop, "Red Channel", "Write to red channel when vertex painting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_vertex_paint_channel_g", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
      "rna_Brush_vertex_paint_channel_g_get",
      "rna_Brush_vertex_paint_channel_g_set");
  RNA_def_property_ui_text(prop, "Green Channel", "Write to green channel when vertex painting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_vertex_paint_channel_b", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
      "rna_Brush_vertex_paint_channel_b_get",
      "rna_Brush_vertex_paint_channel_b_set");
  RNA_def_property_ui_text(prop, "Blue Channel", "Write to blue channel when vertex painting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_vertex_paint_channel_a", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
      "rna_Brush_vertex_paint_channel_a_get",
      "rna_Brush_vertex_paint_channel_a_set");
  RNA_def_property_ui_text(prop, "Alpha Channel", "Write to alpha channel when vertex painting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_distance_falloff", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_ui_text(prop, "Falloff Curve", "Editable falloff curve");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "paint_curve", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "paint_curve");
  RNA_def_property_struct_type(prop, "PaintCurve");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Paint Curve", "Active paint curve");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "gradient", PROP_POINTER, PROP_NEVER_NULL);
  RNA_def_property_pointer_sdna(prop, nullptr, "gradient");
  RNA_def_property_struct_type(prop, "ColorRamp");
  RNA_def_property_ui_text(prop, "Gradient", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* gradient source */
  prop = RNA_def_property(srna, "gradient_stroke_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_gradient_items);
  RNA_def_property_ui_text(prop, "Gradient Stroke Mode", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "gradient_fill_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, brush_gradient_fill_items);
  RNA_def_property_ui_text(prop, "Gradient Fill Mode", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* overlay flags */
  prop = RNA_def_property(srna, "use_primary_overlay", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "overlay_flags", BRUSH_OVERLAY_PRIMARY);
  RNA_def_property_ui_text(prop, "Use Texture Overlay", "Show texture in viewport");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_Brush_texture_overlay_session_update");

  prop = RNA_def_property(srna, "use_secondary_overlay", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "overlay_flags", BRUSH_OVERLAY_SECONDARY);
  RNA_def_property_ui_text(prop, "Use Texture Overlay", "Show texture in viewport");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_cursor_overlay", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "overlay_flags", BRUSH_OVERLAY_CURSOR);
  RNA_def_property_ui_text(prop, "Use Cursor Overlay", "Show cursor in viewport");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_cursor_overlay_override", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "overlay_flags", BRUSH_OVERLAY_CURSOR_OVERRIDE_ON_STROKE);
  RNA_def_property_ui_text(prop, "Override Overlay", "Don't show overlay during a stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_primary_overlay_override", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "overlay_flags", BRUSH_OVERLAY_PRIMARY_OVERRIDE_ON_STROKE);
  RNA_def_property_ui_text(prop, "Override Overlay", "Don't show overlay during a stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_secondary_overlay_override", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(
      prop, nullptr, "overlay_flags", BRUSH_OVERLAY_SECONDARY_OVERRIDE_ON_STROKE);
  RNA_def_property_ui_text(prop, "Override Overlay", "Don't show overlay during a stroke");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* paint mode flags */
  prop = RNA_def_property(srna, "use_paint_sculpt", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_SCULPT);
  RNA_def_property_ui_text(prop, "Use Sculpt", "Use this brush in sculpt mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_uv_sculpt", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_EDIT);
  RNA_def_property_ui_text(prop, "Use UV Sculpt", "Use this brush in UV sculpt mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_vertex", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_VERTEX_PAINT);
  RNA_def_property_ui_text(prop, "Use Vertex", "Use this brush in vertex paint mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_weight", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_WEIGHT_PAINT);
  RNA_def_property_ui_text(prop, "Use Weight", "Use this brush in weight paint mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_image", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_TEXTURE_PAINT);
  RNA_def_property_ui_text(prop, "Use Texture", "Use this brush in texture paint mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_grease_pencil", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_PAINT_GREASE_PENCIL);
  RNA_def_property_ui_text(prop, "Use Paint", "Use this brush in Grease Pencil drawing mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_vertex_grease_pencil", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_VERTEX_GREASE_PENCIL);
  RNA_def_property_ui_text(
      prop, "Use Vertex", "Use this brush in Grease Pencil vertex color mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_paint_sculpt_curves", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "ob_mode", OB_MODE_SCULPT_CURVES);
  RNA_def_property_ui_text(prop, "Use Sculpt", "Use this brush in sculpt curves mode");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "curve_patch", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushCurvePatchSettings");
  RNA_def_property_pointer_sdna(prop, nullptr, "curve_patch");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Curve Patch", "Curve Patch settings");

  prop = RNA_def_property(srna, "clone_stamp_mesh", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushCloneStampMeshSettings");
  RNA_def_property_pointer_sdna(prop, nullptr, "clone_stamp_mesh");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Clone Stamp Mesh", "Clone Stamp Mesh brush settings");

  /* Roll stroke method. Kept flat rather than nested in a struct of its own: two booleans do not
   * describe a settings block. */
  prop = RNA_def_property(srna, "use_roll_pressure_scale", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "roll_pressure_scale", 1);
  RNA_def_property_ui_text(
      prop, "Pressure Scale", "Scale roll texture with pressure-driven brush radius");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_roll_edit_after", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "roll_edit_after", 1);
  RNA_def_property_ui_text(prop,
                           "Edit After Stroke",
                           "After a roll stroke, edit the drawn contour as a Curve Patch control "
                           "curve before committing to the mesh");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  /* texture */
  prop = RNA_def_property(srna, "texture_slot", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushTextureSlot");
  RNA_def_property_pointer_sdna(prop, nullptr, "mtex");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Texture Slot", "");

  prop = RNA_def_property(srna, "texture", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "mtex.tex");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(prop, "Texture", "");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_Brush_main_tex_update");

  prop = RNA_def_property(srna, "mask_texture_slot", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushTextureSlot");
  RNA_def_property_pointer_sdna(prop, nullptr, "mask_mtex");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Mask Texture Slot", "");

  prop = RNA_def_property(srna, "mask_texture", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "mask_mtex.tex");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(prop, "Mask Texture", "");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_Brush_secondary_tex_update");

  /* The Mask slot's extended correction. The switch owns the whole block, like the channels'
   * `use_correction_image`: it allocates on enable and releases on disable, and the block's own
   * `enabled` only decides whether the effects are applied. */
  prop = RNA_def_property(srna, "use_mask_correction_image", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_Brush_use_mask_correction_image_get",
                                 "rna_Brush_use_mask_correction_image_set");
  RNA_def_property_ui_text(
      prop,
      "Correction Image",
      "Show the Mask slot's extended correction (channel, pointwise stack, spatial filters)");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_BrushMaskCorrection_update");

  prop = RNA_def_property(srna, "mask_correction", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushMaskCorrection");
  RNA_def_property_pointer_sdna(prop, nullptr, "mask_correction");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Mask Correction", "Extended correction of the Mask slot");

  prop = RNA_def_property(srna, "face_set_color_texture_slot", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushTextureSlot");
  RNA_def_property_pointer_sdna(prop, nullptr, "face_set_color_mtex");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Face Set Color Texture Slot", "");

  prop = RNA_def_property(srna, "face_set_color_texture", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "face_set_color_mtex.tex");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(prop, "Face Set Color Texture", "RGB map for per-face Face Set colors");
  RNA_def_property_update(prop, NC_TEXTURE, "rna_Brush_face_set_color_tex_update");

  /* Face Sets-from-texture feature toggles: computed accessors over #texture_data_mode and
   * #face_sets_texture_mode (no SDNA of their own), see the get/set callbacks above. */
  prop = RNA_def_property(srna, "use_face_sets_from_texture", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_Brush_use_face_sets_from_texture_get",
                                 "rna_Brush_use_face_sets_from_texture_set");
  RNA_def_property_ui_text(
      prop, "Face Sets From Texture", "Use a texture to assign Face Sets while sculpting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_face_set_texture", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Brush_face_set_texture_get", "rna_Brush_face_set_texture_set");
  RNA_def_property_ui_text(
      prop, "Alpha Mask", "Sample texture alpha to determine Face Set ID assignment");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "use_face_set_color_texture", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Brush_face_set_color_texture_get", "rna_Brush_face_set_color_texture_set");
  RNA_def_property_ui_text(
      prop,
      "Face Sets from Color Texture",
      "Assign Face Sets per face from RGB texture; alpha texture is the stroke mask");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "texture_overlay_alpha", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "texture_overlay_alpha");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_text(prop, "Texture Overlay Alpha", "");
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_update(prop, 0, "rna_Brush_texture_overlay_session_update");

  prop = RNA_def_property(srna, "mask_overlay_alpha", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "mask_overlay_alpha");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_text(prop, "Mask Texture Overlay Alpha", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cursor_overlay_alpha", PROP_INT, PROP_PERCENTAGE);
  RNA_def_property_int_sdna(prop, nullptr, "cursor_overlay_alpha");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_text(prop, "Mask Texture Overlay Alpha", "");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cursor_color_add", PROP_FLOAT, PROP_COLOR_GAMMA);
  RNA_def_property_float_sdna(prop, nullptr, "add_col");
  RNA_def_property_array(prop, 4);
  RNA_def_property_ui_text(prop, "Add Color", "Color of cursor when adding");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "cursor_color_subtract", PROP_FLOAT, PROP_COLOR_GAMMA);
  RNA_def_property_float_sdna(prop, nullptr, "sub_col");
  RNA_def_property_array(prop, 4);
  RNA_def_property_ui_text(prop, "Subtract Color", "Color of cursor when subtracting");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "brush_capabilities", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "BrushCapabilities");
  RNA_def_property_pointer_funcs(prop, "rna_Brush_capabilities_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Brush Capabilities", "Brush's capabilities");

  /* brush capabilities (mode-dependent) */
  prop = RNA_def_property(srna, "sculpt_capabilities", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "BrushCapabilitiesSculpt");
  RNA_def_property_pointer_funcs(
      prop, "rna_Sculpt_brush_capabilities_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Sculpt Capabilities", "");

  prop = RNA_def_property(srna, "image_paint_capabilities", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "BrushCapabilitiesImagePaint");
  RNA_def_property_pointer_funcs(
      prop, "rna_Imapaint_brush_capabilities_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Image Paint Capabilities", "");

  prop = RNA_def_property(srna, "vertex_paint_capabilities", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "BrushCapabilitiesVertexPaint");
  RNA_def_property_pointer_funcs(
      prop, "rna_Vertexpaint_brush_capabilities_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Vertex Paint Capabilities", "");

  prop = RNA_def_property(srna, "weight_paint_capabilities", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "BrushCapabilitiesWeightPaint");
  RNA_def_property_pointer_funcs(
      prop, "rna_Weightpaint_brush_capabilities_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Weight Paint Capabilities", "");

  prop = RNA_def_property(srna, "gpencil_settings", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushGpencilSettings");
  RNA_def_property_pointer_sdna(prop, nullptr, "gpencil_settings");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Gpencil Settings", "");

  prop = RNA_def_property(srna, "curves_sculpt_settings", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushCurvesSculptSettings");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Curves Sculpt Settings", "");

  prop = RNA_def_property(srna, "material_paint", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "BrushMaterialPaint");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Material Paint", "Per-channel material paint settings");

  prop = RNA_def_property(srna, "mesh_automasking_settings", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "MeshAutomaskingSettings");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Mesh Automasking Settings", nullptr);

  /* Face Sets (Draw Face Sets brush). */
  static const EnumPropertyItem face_set_draw_mode_items[] = {
      {SCULPT_FACE_SET_DRAW_MODE_COLOR,
       "CUSTOM",
       0,
       "Custom",
       "Use a specific Face Set identified by a chosen color"},
      {SCULPT_FACE_SET_DRAW_MODE_RANDOM,
       "RANDOM",
       0,
       "Random",
       "Create a new Face Set ID on each stroke"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  prop = RNA_def_property(srna, "face_set_draw_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "face_set_draw_mode");
  RNA_def_property_enum_items(prop, face_set_draw_mode_items);
  RNA_def_property_ui_text(
      prop,
      "Face Set Color Mode",
      "How the Face Set ID is determined when using the Draw Face Sets brush");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "face_set_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_float_sdna(prop, nullptr, "face_set_color");
  RNA_def_property_array(prop, 3);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop,
      "Face Set Color",
      "Color used to find or create a Face Set when using the Draw Face Sets brush");
  RNA_def_property_float_funcs(
      prop, "rna_Brush_face_set_color_get", "rna_Brush_face_set_color_set", nullptr);
  /* Not #rna_Brush_color_update: the Face Set color is unrelated to #Brush.rgb, so it must not
   * trigger the legacy paint color sync. */
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "face_set_secondary_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_float_sdna(prop, nullptr, "face_set_secondary_color");
  RNA_def_property_array(prop, 3);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(
      prop, "Secondary Face Set Color", "Secondary color, swapped with the primary via the X key");
  RNA_def_property_update(prop, 0, "rna_Brush_update");

  prop = RNA_def_property(srna, "face_set_sample_id", PROP_INT, PROP_NONE);
  RNA_def_property_int_sdna(prop, nullptr, "face_set_sample_id");
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(
      prop,
      "Face Set Sample ID",
      "Face Set ID last sampled via Ctrl+LMB; used by the Draw Face Sets brush "
      "to paint the exact sampled face set without a color lookup (-1 if unset)");
}

/**
 * A brush stroke is a list of changes to the brush that
 * can occur during a stroke
 *
 * - 3D location of the brush
 * - 2D mouse location
 * - Tablet pressure
 * - Brush type switch
 * - Time
 */
static void rna_def_operator_stroke_element(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "OperatorStrokeElement", "PropertyGroup");
  RNA_def_struct_ui_text(srna, "Operator Stroke Element", "");

  prop = RNA_def_property(srna, "location", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_array(prop, 3);
  RNA_def_property_ui_text(prop, "Location", "");

  prop = RNA_def_property(srna, "mouse", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_array(prop, 2);
  RNA_def_property_ui_text(prop, "Mouse", "");

  prop = RNA_def_property(srna, "mouse_event", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_array(prop, 2);
  RNA_def_property_ui_text(prop, "Mouse Event", "");

  prop = RNA_def_property(srna, "pressure", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_text(prop, "Pressure", "Tablet pressure");

  prop = RNA_def_property(srna, "size", PROP_FLOAT, PROP_NONE);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_text(prop, "Brush Size", "Brush size in screen space");

  prop = RNA_def_property(srna, "x_tilt", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_range(prop, -1.0f, 1.0f);
  RNA_def_property_ui_text(prop, "Tilt X", "Pen tilt from left (-1.0) to right (+1.0)");

  prop = RNA_def_property(srna, "y_tilt", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_range(prop, -1.0f, 1.0f);
  RNA_def_property_ui_text(prop, "Tilt Y", "Pen tilt from backward (-1.0) to forward (+1.0)");

  /* used in uv painting */
  prop = RNA_def_property(srna, "time", PROP_FLOAT, PROP_UNSIGNED);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_ui_text(prop, "Time", "");

  /* used for Grease Pencil sketching sessions */
  prop = RNA_def_property(srna, "is_start", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_flag(prop, PROP_IDPROPERTY);
  RNA_def_property_ui_text(prop, "Is Stroke Start", "");

  /* XXX: Tool: this will be for pressing a modifier key for a different brush,
   *      e.g. switching to a Smooth brush in the middle of the stroke */

  /* XXX: i don't think blender currently supports the ability to properly do a remappable modifier
   *      in the middle of a stroke */
}

void RNA_def_brush(BlenderRNA *brna)
{
  rna_def_brush(brna);
  rna_def_brush_capabilities(brna);
  rna_def_sculpt_capabilities(brna);
  rna_def_image_paint_capabilities(brna);
  rna_def_vertex_paint_capabilities(brna);
  rna_def_weight_paint_capabilities(brna);
  rna_def_gpencil_options(brna);
  rna_def_curves_sculpt_options(brna);
  rna_def_brush_material_paint(brna);
  rna_def_brush_mask_correction(brna);
  rna_def_brush_clone_stamp_mesh_settings(brna);
  rna_def_brush_curve_patch_slot_channel(brna);
  rna_def_brush_curve_patch_texture_slot(brna);
  rna_def_brush_curve_patch_settings(brna);
  rna_def_brush_texture_slot(brna);
  rna_def_operator_stroke_element(brna);
}

}  // namespace blender

#endif
