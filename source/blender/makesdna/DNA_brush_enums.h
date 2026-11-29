/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup DNA
 */

#pragma once

#include "BLI_enum_flags.hh"

namespace blender {

/**
 * Which material a #BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL source reads from.
 * Also used by #PaintShapeTexture::material_source_kind, hence living in this shared enum header:
 * #DNA_scene_types.h cannot include #DNA_brush_types.h (it would be a cycle), and the Shape's
 * source must keep the exact same values as the brush's.
 */
enum eBrushMaterialPaintMaterialSourceKind : int8_t {
  /** #BrushMaterialPaint.source_material, the whole material. */
  BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_DEFAULT = 0,
  /** #BrushMaterialPaint.source_layer_owner, optionally narrowed to one stack row. */
  BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_LAYER = 1,
};

/** How much of a layered material a Layer source bakes. */
enum eBrushMaterialPaintLayerSourceScope : int8_t {
  /** The isolated result of #BrushMaterialPaint.source_layer_marker's row. */
  BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_ROW = 0,
  /** The layered material's complete stack output; the marker is ignored. */
  BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_FULL = 1,
};

/* BrushGpencilSettings->flag */
enum eGPDbrush_Flag : int {
  /* brush use pressure */
  GP_BRUSH_USE_PRESSURE = (1 << 0),
  /* brush use pressure for alpha factor */
  GP_BRUSH_USE_STRENGTH_PRESSURE = (1 << 1),
  /* brush use pressure for alpha factor */
  GP_BRUSH_USE_JITTER_PRESSURE = (1 << 2),
  /* Disable automatic zoom for filling. */
  GP_BRUSH_FILL_FIT_DISABLE = (1 << 3),
  /* Show extend fill help lines. */
  GP_BRUSH_FILL_SHOW_EXTENDLINES = (1 << 4),
  /* fill hide transparent */
  GP_BRUSH_FILL_HIDE = (1 << 6),
  /* show fill help lines */
  GP_BRUSH_FILL_SHOW_HELPLINES = (1 << 7),
  /* lazy mouse */
  GP_BRUSH_STABILIZE_MOUSE = (1 << 8),
  /* lazy mouse override (internal only) */
  GP_BRUSH_STABILIZE_MOUSE_TEMP = (1 << 9),
  /* deprecated, was default eraser brush for quick switch */
  GP_BRUSH_DEPRECATED1 = (1 << 10),
  /* settings group */
  GP_BRUSH_GROUP_SETTINGS = (1 << 11),
  /* Random settings group */
  GP_BRUSH_GROUP_RANDOM = (1 << 12),
  /* Keep material assigned to brush */
  GP_BRUSH_MATERIAL_PINNED = (1 << 13),
  /* Do not show fill color while drawing (no lasso mode) */
  GP_BRUSH_DISSABLE_LASSO = (1 << 14),
  /* Do not erase strokes occluded. */
  GP_BRUSH_OCCLUDE_ERASER = (1 << 15),
  /* Post process trim stroke */
  GP_BRUSH_TRIM_STROKE = (1 << 16),
  /* Post process convert to outline stroke */
  GP_BRUSH_OUTLINE_STROKE = (1 << 17),
  /* Collide with stroke. */
  GP_BRUSH_FILL_STROKE_COLLIDE = (1 << 18),
  /* Keep the caps as they are when erasing. Otherwise flatten the caps. */
  GP_BRUSH_ERASER_KEEP_CAPS = (1 << 19),
  /* Affect only the drawing in the active layer.
   * Otherwise affect all editable drawings in the object. */
  GP_BRUSH_ACTIVE_LAYER_ONLY = (1 << 20),
  /* Automatically remove fill guides created with fill tool. */
  GP_BRUSH_FILL_AUTO_REMOVE_FILL_GUIDES = (1 << 21),
  /* Fill Tool create internal gaps. */
  GP_BRUSH_FILL_INTERNAL_GAPS = (1 << 22),
};
ENUM_OPERATORS(eGPDbrush_Flag)

enum eGPDbrush_Flag2 : int {
  /* DEPRECATED: replaced with BRUSH_COLOR_JITTER_USE_HUE_AT_STROKE */
  /* Brush use random Hue at stroke level */
  GP_BRUSH_USE_HUE_AT_STROKE = (1 << 0),
  /* DEPRECATED: replaced with BRUSH_COLOR_JITTER_USE_SAT_AT_STROKE */
  /* Brush use random Saturation at stroke level */
  GP_BRUSH_USE_SAT_AT_STROKE = (1 << 1),
  /* DEPRECATED: replaced with BRUSH_COLOR_JITTER_USE_VAL_AT_STROKE */
  /* Brush use random Value at stroke level */
  GP_BRUSH_USE_VAL_AT_STROKE = (1 << 2),
  /* Brush use random Pressure at stroke level */
  GP_BRUSH_USE_PRESS_AT_STROKE = (1 << 3),
  /* Brush use random Strength at stroke level */
  GP_BRUSH_USE_STRENGTH_AT_STROKE = (1 << 4),
  /* Brush use random UV at stroke level */
  GP_BRUSH_USE_UV_AT_STROKE = (1 << 5),
  /* DEPRECATED: replaced with BRUSH_COLOR_JITTER_USE_HUE_RAND_PRESS */
  /* Brush use Hue random pressure */
  GP_BRUSH_USE_HUE_RAND_PRESS = (1 << 6),
  /* DEPRECATED: replaced with BRUSH_COLOR_JITTER_USE_SAT_RAND_PRESS */
  /* Brush use Saturation random pressure */
  GP_BRUSH_USE_SAT_RAND_PRESS = (1 << 7),
  /* DEPRECATED: replaced with BRUSH_COLOR_JITTER_USE_VAL_RAND_PRESS */
  /* Brush use Value random pressure */
  GP_BRUSH_USE_VAL_RAND_PRESS = (1 << 8),
  /* Brush use Pressure random pressure */
  GP_BRUSH_USE_PRESSURE_RAND_PRESS = (1 << 9),
  /* Brush use Strength random pressure */
  GP_BRUSH_USE_STRENGTH_RAND_PRESS = (1 << 10),
  /* Brush use UV random pressure */
  GP_BRUSH_USE_UV_RAND_PRESS = (1 << 11),
  /* Brush creates curves that use the stroke. */
  GP_BRUSH_USE_STROKE = (1 << 12),
  /* Brush creates curves that use the fill. */
  GP_BRUSH_USE_FILL = (1 << 13),
};
ENUM_OPERATORS(eGPDbrush_Flag2)

/* BrushGpencilSettings->fill_draw_mode */
enum eGP_FillDrawModes : int {
  GP_FILL_DMODE_BOTH = 0,
  GP_FILL_DMODE_STROKE = 1,
  GP_FILL_DMODE_CONTROL = 2,
};

/* BrushGpencilSettings->fill_extend_mode */
enum eGP_FillExtendModes : int {
  GP_FILL_EMODE_EXTEND = 0,
  GP_FILL_EMODE_RADIUS = 1,
};

/* BrushGpencilSettings->fill_layer_mode */
enum eGP_FillLayerModes : short {
  GP_FILL_GPLMODE_VISIBLE = 0,
  GP_FILL_GPLMODE_ACTIVE = 1,
  GP_FILL_GPLMODE_ALL_ABOVE = 2,
  GP_FILL_GPLMODE_ALL_BELOW = 3,
  GP_FILL_GPLMODE_ABOVE = 4,
  GP_FILL_GPLMODE_BELOW = 5,
};

/* BrushGpencilSettings->fill_solver */
enum eGP_FillSolver {
  GP_FILL_SOLVER_DELAUNAY = 0,
  GP_FILL_SOLVER_PIXEL = 1,
};

/* BrushGpencilSettings->gp_eraser_mode */
enum eGP_BrushEraserMode : int {
  GP_BRUSH_ERASER_SOFT = 0,
  GP_BRUSH_ERASER_HARD = 1,
  GP_BRUSH_ERASER_STROKE = 2,
};

/* BrushGpencilSettings->brush_draw_mode */
enum eGP_BrushMode : short {
  GP_BRUSH_MODE_ACTIVE = 0,
  GP_BRUSH_MODE_MATERIAL = 1,
  GP_BRUSH_MODE_VERTEXCOLOR = 2,
};

/* Brush.curve_preset */
enum eBrushCurvePreset : int {
  BRUSH_CURVE_CUSTOM = 0,
  /** Corresponds to CURVE_PRESET_SMOOTH */
  BRUSH_CURVE_SMOOTH = 1,
  /** Corresponds to CURVE_PRESET_ROUND */
  BRUSH_CURVE_SPHERE = 2,
  /** Corresponds to CURVE_PRESET_ROOT */
  BRUSH_CURVE_ROOT = 3,
  /** Corresponds to CURVE_PRESET_SHARP */
  BRUSH_CURVE_SHARP = 4,
  /** Corresponds to CURVE_PRESET_LINE */
  BRUSH_CURVE_LIN = 5,
  /** No corresponding CurveMapping.preset */
  BRUSH_CURVE_POW4 = 6,
  /** No corresponding CurveMapping.preset */
  BRUSH_CURVE_INVSQUARE = 7,
  /** Corresponds to CURVE_PRESET_MAX */
  BRUSH_CURVE_CONSTANT = 8,
  /** No corresponding CurveMapping.preset */
  BRUSH_CURVE_SMOOTHER = 9,
};

enum eBrushDeformTarget : int {
  BRUSH_DEFORM_TARGET_GEOMETRY = 0,
  BRUSH_DEFORM_TARGET_CLOTH_SIM = 1,
};

enum eBrushElasticDeformType : int {
  BRUSH_ELASTIC_DEFORM_GRAB = 0,
  BRUSH_ELASTIC_DEFORM_GRAB_BISCALE = 1,
  BRUSH_ELASTIC_DEFORM_GRAB_TRISCALE = 2,
  BRUSH_ELASTIC_DEFORM_SCALE = 3,
  BRUSH_ELASTIC_DEFORM_TWIST = 4,
};

enum eBrushClothDeformType : int {
  BRUSH_CLOTH_DEFORM_DRAG = 0,
  BRUSH_CLOTH_DEFORM_PUSH = 1,
  BRUSH_CLOTH_DEFORM_GRAB = 2,
  BRUSH_CLOTH_DEFORM_PINCH_POINT = 3,
  BRUSH_CLOTH_DEFORM_PINCH_PERPENDICULAR = 4,
  BRUSH_CLOTH_DEFORM_INFLATE = 5,
  BRUSH_CLOTH_DEFORM_EXPAND = 6,
  BRUSH_CLOTH_DEFORM_SNAKE_HOOK = 7,
};

/**
 * #Brush.drag_kind: which world-space drag-delta behavior a sculpt brush type needs during a
 * multi-object ("global") sculpt stroke, so secondary objects can mirror the primary object's
 * drag instead of independently recomputing an inconsistent per-object delta. Derived from
 * #Brush.sculpt_brush_type (and, for Smear/Cloth, also #Brush.stroke_method /
 * #Brush.cloth_deform_type) by #BKE_brush_drag_kind_update -- kept as one declarative field
 * instead of two parallel `ELEM` lists in `sculpt.cc`.
 */
enum eBrushDragKind : short {
  /** Brush does not need any world-space drag mirroring (e.g. Draw, Smooth, most brushes). */
  BRUSH_DRAG_KIND_NONE = 0,
  /** Grab, Pose, Boundary, Thumb, Elastic Deform, Cloth-grab, anchored-stroke Smear: the search
   * center and delta are both fixed to a single world-space anchor for the whole stroke. */
  BRUSH_DRAG_KIND_ANCHORED_ORIGIN = 1,
  /** Snake Hook, Clay Strips, Pinch, Nudge, Multiplane Scrape, Clay Thumb, Cloth-non-grab: only
   * the delta is mirrored; the search center keeps tracking the cursor. */
  BRUSH_DRAG_KIND_TIP_ORIENTATION = 2,
};

enum eBrushSmoothDeformType : int {
  BRUSH_SMOOTH_DEFORM_LAPLACIAN = 0,
  BRUSH_SMOOTH_DEFORM_SURFACE = 1,
};

enum eBrushClothForceFalloffType : int {
  BRUSH_CLOTH_FORCE_FALLOFF_RADIAL = 0,
  BRUSH_CLOTH_FORCE_FALLOFF_PLANE = 1,
};

enum eBrushClothSimulationAreaType : int {
  BRUSH_CLOTH_SIMULATION_AREA_LOCAL = 0,
  BRUSH_CLOTH_SIMULATION_AREA_GLOBAL = 1,
  BRUSH_CLOTH_SIMULATION_AREA_DYNAMIC = 2,
};

enum eBrushPoseDeformType : int {
  BRUSH_POSE_DEFORM_ROTATE_TWIST = 0,
  BRUSH_POSE_DEFORM_SCALE_TRANSLATE = 1,
  BRUSH_POSE_DEFORM_SQUASH_STRETCH = 2,
};

enum eBrushPoseOriginType : int {
  BRUSH_POSE_ORIGIN_TOPOLOGY = 0,
  BRUSH_POSE_ORIGIN_FACE_SETS = 1,
  BRUSH_POSE_ORIGIN_FACE_SETS_FK = 2,
};

enum eBrushSmearDeformType : int {
  BRUSH_SMEAR_DEFORM_DRAG = 0,
  BRUSH_SMEAR_DEFORM_PINCH = 1,
  BRUSH_SMEAR_DEFORM_EXPAND = 2,
};

enum eBrushSlideDeformType : int {
  BRUSH_SLIDE_DEFORM_DRAG = 0,
  BRUSH_SLIDE_DEFORM_PINCH = 1,
  BRUSH_SLIDE_DEFORM_EXPAND = 2,
};

enum eBrushBoundaryDeformType : int {
  BRUSH_BOUNDARY_DEFORM_BEND = 0,
  BRUSH_BOUNDARY_DEFORM_EXPAND = 1,
  BRUSH_BOUNDARY_DEFORM_INFLATE = 2,
  BRUSH_BOUNDARY_DEFORM_GRAB = 3,
  BRUSH_BOUNDARY_DEFORM_TWIST = 4,
  BRUSH_BOUNDARY_DEFORM_SMOOTH = 5,
};

enum eBrushBoundaryFalloffType : int {
  BRUSH_BOUNDARY_FALLOFF_CONSTANT = 0,
  BRUSH_BOUNDARY_FALLOFF_RADIUS = 1,
  BRUSH_BOUNDARY_FALLOFF_LOOP = 2,
  BRUSH_BOUNDARY_FALLOFF_LOOP_INVERT = 3,
};

enum eBrushSnakeHookDeformType : int {
  BRUSH_SNAKE_HOOK_DEFORM_FALLOFF = 0,
  BRUSH_SNAKE_HOOK_DEFORM_ELASTIC = 1,
};

enum eBrushPlaneInversionMode : int {
  BRUSH_PLANE_INVERT_DISPLACEMENT = 0,
  BRUSH_PLANE_SWAP_HEIGHT_AND_DEPTH = 1,
};

enum eBrushProjectRayDirection : int8_t {
  BRUSH_PROJECT_RAY_DIRECTION_VIEW_NORMAL = 0,
  BRUSH_PROJECT_RAY_DIRECTION_PLANE_NORMAL = 1,
};

/** #Gpencilsettings.Vertex_mode */
enum eGp_Vertex_Mode : int {
  /* Affect to Stroke only. */
  GPPAINT_MODE_STROKE = 0,
  /* Affect to Fill only. */
  GPPAINT_MODE_FILL = 1,
  /* Affect to both. */
  GPPAINT_MODE_BOTH = 2,
};

/* sculpt_flag */
enum eGP_Sculpt_Flag : int {
  /* invert the effect of the brush */
  GP_SCULPT_FLAG_INVERT = (1 << 0),
  /* temporary invert action */
  GP_SCULPT_FLAG_TMP_INVERT = (1 << 3),
};
ENUM_OPERATORS(eGP_Sculpt_Flag)

/* sculpt_mode_flag */
enum eGP_Sculpt_Mode_Flag : int {
  /* apply brush to position */
  GP_SCULPT_FLAGMODE_APPLY_POSITION = (1 << 0),
  /* apply brush to strength */
  GP_SCULPT_FLAGMODE_APPLY_STRENGTH = (1 << 1),
  /* apply brush to thickness */
  GP_SCULPT_FLAGMODE_APPLY_THICKNESS = (1 << 2),
  /* apply brush to uv data */
  GP_SCULPT_FLAGMODE_APPLY_UV = (1 << 3),
};
ENUM_OPERATORS(eGP_Sculpt_Mode_Flag)

enum eAutomasking_flag : int {
  BRUSH_AUTOMASKING_TOPOLOGY = (1 << 0),
  BRUSH_AUTOMASKING_FACE_SETS = (1 << 1),
  BRUSH_AUTOMASKING_BOUNDARY_EDGES = (1 << 2),
  BRUSH_AUTOMASKING_BOUNDARY_FACE_SETS = (1 << 3),
  BRUSH_AUTOMASKING_CAVITY_NORMAL = (1 << 4),

  /* NOTE: normal and inverted are mutually exclusive,
   * inverted has priority if both bits are set. */
  BRUSH_AUTOMASKING_CAVITY_INVERTED = (1 << 5),
  BRUSH_AUTOMASKING_CAVITY_ALL = (1 << 4) | (1 << 5),
  BRUSH_AUTOMASKING_CAVITY_USE_CURVE = (1 << 6),
  /* (1 << 7) - unused. */
  BRUSH_AUTOMASKING_BRUSH_NORMAL = (1 << 8),
  BRUSH_AUTOMASKING_VIEW_NORMAL = (1 << 9),
  BRUSH_AUTOMASKING_VIEW_OCCLUSION = (1 << 10),
};
ENUM_OPERATORS(eAutomasking_flag)

enum ePaintBrush_flag : int {
  BRUSH_PAINT_HARDNESS_PRESSURE = (1 << 0),
  BRUSH_PAINT_HARDNESS_PRESSURE_INVERT = (1 << 1),
  BRUSH_PAINT_FLOW_PRESSURE = (1 << 2),
  BRUSH_PAINT_FLOW_PRESSURE_INVERT = (1 << 3),
  BRUSH_PAINT_WET_MIX_PRESSURE = (1 << 4),
  BRUSH_PAINT_WET_MIX_PRESSURE_INVERT = (1 << 5),
  BRUSH_PAINT_WET_PERSISTENCE_PRESSURE = (1 << 6),
  BRUSH_PAINT_WET_PERSISTENCE_PRESSURE_INVERT = (1 << 7),
  BRUSH_PAINT_DENSITY_PRESSURE = (1 << 8),
  BRUSH_PAINT_DENSITY_PRESSURE_INVERT = (1 << 9),
  /** 2D canvas paint: multiply every dab's strength by #Brush::flow (Substance Painter-like Flow
   * buildup). The sculpt color engine multiplies by flow unconditionally; the 2D path opts in via
   * this flag because plain Image Paint treats the Strength as the whole dab alpha and old files
   * carry flow = 0. Lives in a previously unused bit, so old files read it as off. */
  BRUSH_PAINT_USE_FLOW_2D = (1 << 10),
};
ENUM_OPERATORS(ePaintBrush_flag)

/** #Brush.gradient_source */
enum eBrushGradientSourceStroke : char {
  BRUSH_GRADIENT_PRESSURE = 0,       /* gradient from pressure */
  BRUSH_GRADIENT_SPACING_REPEAT = 1, /* gradient from spacing */
  BRUSH_GRADIENT_SPACING_CLAMP = 2,  /* gradient from spacing */
};

enum eBrushGradientSourceFill : char {
  BRUSH_GRADIENT_LINEAR = 0, /* gradient from pressure */
  BRUSH_GRADIENT_RADIAL = 1, /* gradient from spacing */
};

/** #Brush.jitter_axis: which axes the positional jitter moves the stamp on. BOTH is 0 so files
 * saved before the setting existed keep the previous behavior. */
enum eBrushJitterAxis : char {
  BRUSH_JITTER_AXIS_BOTH = 0,
  BRUSH_JITTER_AXIS_X = 1,
  BRUSH_JITTER_AXIS_Y = 2,
};

/** #Brush.smooth_stroke_mode: how the painted point follows the raw cursor. LAG is 0 so files
 * saved before the setting existed keep the previous behavior. */
enum eBrushSmoothStrokeMode : char {
  /** Exponential steering with a dead-zone radius: sharp turns inside the radius are followed
   * directly (the classic Smooth Stroke). */
  BRUSH_SMOOTH_STROKE_LAG = 0,
  /** Catch-up smoothing (Photoshop / Substance Painter-like regular smoothing): no dead zone,
   * the painted point always chases the raw cursor and never lags more than the radius behind. */
  BRUSH_SMOOTH_STROKE_CATCH_UP = 1,
};

/** #Brush.random_seed_mode: where the stroke's random sequence comes from. PER_STROKE is 0 so
 * files saved before the setting existed keep the previous behavior. */
enum eBrushRandomSeedMode : char {
  /** One fresh random sequence per stroke (the historical behavior). */
  BRUSH_RANDOM_SEED_PER_STROKE = 0,
  /** The sequence reseeds per stamp from #Brush.random_seed + the stamp index, so the random
   * pattern is reproducible across strokes (Substance Painter-like Random Per Stamp). */
  BRUSH_RANDOM_SEED_PER_STAMP = 1,
  /** The whole stroke uses #Brush.random_seed as-is, so every stroke paints the same pattern. */
  BRUSH_RANDOM_SEED_MANUAL = 2,
};

/** #Brush.stroke_method */
enum eBrushStrokeType : int8_t {
  BRUSH_STROKE_DOTS = 0,
  BRUSH_STROKE_AIRBRUSH = 1,
  BRUSH_STROKE_ANCHORED = 2,
  BRUSH_STROKE_SPACE = 3,
  BRUSH_STROKE_DRAG_DOT = 4,
  BRUSH_STROKE_LINE = 5,
  BRUSH_STROKE_CURVE = 6,
  BRUSH_STROKE_CURVE_PATCH = 7,
  BRUSH_STROKE_ROLL = 8,
};

/** #Brush.flag */
enum eBrushFlags : uint32_t {
  BRUSH_UNUSED_1 = (1 << 0),
  BRUSH_INVERT_TO_SCRAPE_FILL = (1 << 1),
  BRUSH_ALPHA_PRESSURE = (1 << 2),
  BRUSH_SIZE_PRESSURE = (1 << 3),
  BRUSH_JITTER_PRESSURE = (1 << 4),
  BRUSH_SPACING_PRESSURE = (1 << 5),
  BRUSH_ORIGINAL_PLANE = (1 << 6),
  BRUSH_GRAB_ACTIVE_VERTEX = (1 << 7),
  BRUSH_UNUSED_2 = (1 << 8),
  BRUSH_DIR_IN = (1 << 9),
  BRUSH_UNUSED_3 = (1 << 10),
  BRUSH_SMOOTH_STROKE = (1 << 11),
  BRUSH_PERSISTENT = (1 << 12),
  BRUSH_ACCUMULATE = (1 << 13),
  BRUSH_LOCK_ALPHA = (1 << 14),
  BRUSH_ORIGINAL_NORMAL = (1 << 15),
  BRUSH_OFFSET_PRESSURE = (1 << 16),
  BRUSH_SCENE_SPACING = (1 << 17),
  BRUSH_SPACE_ATTEN = (1 << 18),
  BRUSH_ADAPTIVE_SPACE = (1 << 19),
  BRUSH_LOCK_SIZE = (1 << 20),
  BRUSH_USE_GRADIENT = (1 << 21),
  BRUSH_EDGE_TO_EDGE = (1 << 22),
  BRUSH_UNUSED_4 = (1 << 23),
  BRUSH_INVERSE_SMOOTH_PRESSURE = (1 << 24),
  BRUSH_FRONTFACE_FALLOFF = (1 << 25),
  BRUSH_PLANE_TRIM = (1 << 26),
  BRUSH_FRONTFACE = (1 << 27),
  /* BRUSH_CUSTOM_ICON = (1 << 28), */
  BRUSH_UNUSED_5 = (1 << 29),
  BRUSH_ABSOLUTE_JITTER = (1 << 30),
  BRUSH_UNUSED_6 = (1u << 31),
};
ENUM_OPERATORS(eBrushFlags)

/** #Brush.sampling_flag */
enum eBrushSamplingFlags : int {
  BRUSH_PAINT_ANTIALIASING = (1 << 0),
};
ENUM_OPERATORS(eBrushSamplingFlags)

/** #Brush.flag2 */
enum eBrushFlags2 : int {
  BRUSH_MULTIPLANE_SCRAPE_DYNAMIC = (1 << 0),
  BRUSH_MULTIPLANE_SCRAPE_PLANES_PREVIEW = (1 << 1),
  BRUSH_POSE_IK_ANCHORED = (1 << 2),
  BRUSH_USE_CONNECTED_ONLY = (1 << 3),
  BRUSH_CLOTH_PIN_SIMULATION_BOUNDARY = (1 << 4),
  BRUSH_POSE_USE_LOCK_ROTATION = (1 << 5),
  BRUSH_CLOTH_USE_COLLISION = (1 << 6),
  BRUSH_AREA_RADIUS_PRESSURE = (1 << 7),
  BRUSH_GRAB_SILHOUETTE = (1 << 8),
  BRUSH_USE_COLOR_AS_DISPLACEMENT = (1 << 9),
  BRUSH_JITTER_COLOR = (1 << 10),
  BRUSH_PROJECT_USE_BIDIRECTIONAL = (1 << 11),
  /** Layer brush: keep every stroke at the same depth relative to a fixed (persistent) base. */
  BRUSH_LAYER_UNIFORM_DEPTH = (1 << 12),
  /** Invert alpha channel in texture-as-data-source mode. */
  BRUSH_TEXTURE_INVERT_ALPHA = (1 << 13),
  /** Disable Face Set assignment in texture-as-data-source mode. */
  BRUSH_DISABLE_FACE_SET_WRITE = (1 << 14),
  BRUSH_INSERT_MESH = (1 << 15),
  BRUSH_INSERT_INTO_ACTIVE = (1 << 16),
  /** Invert the Mask slot's coverage (#Brush.mask_mtex): `1 - c` after the 0..1 clamp. Independent
   * of the Mask Source's invert and of the channels' Source Invert; read wherever the Mask slot
   * modulates stroke coverage. Lives in a previously unused bit, so old files read it as off. */
  BRUSH_MASK_TEXTURE_INVERT = (1 << 17),
  /** Invert the brush texture sample (#Brush.mtex, the "Invert Alpha" of the paint apps this
   * feature mirrors): the grayscale value and the alpha of every sampled texel are flipped, so a
   * stamp paints where the texture is dark/transparent instead. Independent of
   * #BRUSH_TEXTURE_INVERT_ALPHA (which only flips the alpha channel in texture-as-data mode) and
   * of #BRUSH_MASK_TEXTURE_INVERT. Areas outside the texture bounds (the clip paths) are never
   * inverted, so the stamp cannot grow a full-strength halo. Lives in a previously unused bit, so
   * old files read it as off. */
  BRUSH_TEXTURE_INVERT = (1 << 18),
};
ENUM_OPERATORS(eBrushFlags2)

/** #Brush.vdm_insert_quality: grid-resolution level for the VDM insert-mesh stamp.
 * MEDIUM is 0 so files saved before this setting existed keep the previous behavior. */
enum eBrushVDMInsertQuality : int {
  BRUSH_VDM_INSERT_QUALITY_MEDIUM = 0,
  BRUSH_VDM_INSERT_QUALITY_LOW = 1,
  BRUSH_VDM_INSERT_QUALITY_HIGH = 2,
};

/** #Brush.vdm_insert_method: how the VDM insert-mesh stamp's base and black-texel cropping are
 * built. CONFORM is 0 so files saved before this setting existed keep the previous behavior. */
enum eBrushVDMInsertMethod : int {
  /** Base follows the target mesh's surface under the footprint; black texels are cropped by a
   * border-reachable flood fill blended by how black each texel is. */
  BRUSH_VDM_INSERT_METHOD_CONFORM = 0,
  /** Base sits on the flat brush plane; black texels are cropped by a plain border-ring average,
   * with no per-texel black detection. Kept for stamps that rely on the older, simpler behavior. */
  BRUSH_VDM_INSERT_METHOD_FLAT = 1,
};

/** #Brush.texture_data_mode */
enum eBrushTextureDataMode {
  /** Use texture as intensity multiplier (default). */
  BRUSH_TEXTURE_DATA_MODE_NONE = 0,
  /** Sample texture to determine Face Set ID assignment (binary threshold mode). */
  BRUSH_TEXTURE_DATA_MODE_FACE_SETS_FROM_TEXTURE = 1,
  /** Sample RGB texture per face to assign Face Set IDs (alpha mtex = mask). */
  BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE = 2,
};

/** #Brush.vcol_channel */
enum eBrushVertexColorChannel {
  BRUSH_VCOL_CHANNEL_R = 0,
  BRUSH_VCOL_CHANNEL_G = 1,
  BRUSH_VCOL_CHANNEL_B = 2,
  BRUSH_VCOL_CHANNEL_RGB = 3,
};

/** #Brush.vcol_mode */
enum eBrushVertexColorMode {
  BRUSH_VCOL_MODE_GRAYSCALE = 0,
  BRUSH_VCOL_MODE_BINARY = 1,
  /** Write full color above threshold; leave existing vertex color below threshold. */
  BRUSH_VCOL_MODE_MASK = 2,
  /** Primary color above threshold; secondary Face Set color below threshold. */
  BRUSH_VCOL_MODE_DUAL = 3,
};

/** #Brush.face_set_draw_mode */
enum eSculptFaceSetDrawMode {
  SCULPT_FACE_SET_DRAW_MODE_RANDOM = 0,
  SCULPT_FACE_SET_DRAW_MODE_COLOR = 1,
};

enum BrushMaskPressureFlags : int {
  BRUSH_MASK_PRESSURE_RAMP = (1 << 1),
  BRUSH_MASK_PRESSURE_CUTOFF = (1 << 2),
};
ENUM_OPERATORS(BrushMaskPressureFlags)

/** #Brush.overlay_flags */
enum eOverlayFlags : int {
  BRUSH_OVERLAY_CURSOR = (1),
  BRUSH_OVERLAY_PRIMARY = (1 << 1),
  BRUSH_OVERLAY_SECONDARY = (1 << 2),
  BRUSH_OVERLAY_CURSOR_OVERRIDE_ON_STROKE = (1 << 3),
  BRUSH_OVERLAY_PRIMARY_OVERRIDE_ON_STROKE = (1 << 4),
  BRUSH_OVERLAY_SECONDARY_OVERRIDE_ON_STROKE = (1 << 5),
};
ENUM_OPERATORS(eOverlayFlags)

#define BRUSH_OVERLAY_OVERRIDE_MASK \
  (BRUSH_OVERLAY_CURSOR_OVERRIDE_ON_STROKE | BRUSH_OVERLAY_PRIMARY_OVERRIDE_ON_STROKE | \
   BRUSH_OVERLAY_SECONDARY_OVERRIDE_ON_STROKE)

/** #Brush.sculpt_brush_type */
enum eBrushSculptType : char {
  SCULPT_BRUSH_TYPE_DRAW = 1,
  SCULPT_BRUSH_TYPE_SMOOTH = 2,
  SCULPT_BRUSH_TYPE_PINCH = 3,
  SCULPT_BRUSH_TYPE_INFLATE = 4,
  SCULPT_BRUSH_TYPE_GRAB = 5,
  SCULPT_BRUSH_TYPE_LAYER = 6,
#ifdef DNA_DEPRECATED_ALLOW
  SCULPT_BRUSH_TYPE_FLATTEN = 7,
#endif
  SCULPT_BRUSH_TYPE_CLAY = 8,
#ifdef DNA_DEPRECATED_ALLOW
  SCULPT_BRUSH_TYPE_FILL = 9,
  SCULPT_BRUSH_TYPE_SCRAPE = 10,
#endif
  SCULPT_BRUSH_TYPE_NUDGE = 11,
  SCULPT_BRUSH_TYPE_THUMB = 12,
  SCULPT_BRUSH_TYPE_SNAKE_HOOK = 13,
  SCULPT_BRUSH_TYPE_ROTATE = 14,
  SCULPT_BRUSH_TYPE_SIMPLIFY = 15,
  SCULPT_BRUSH_TYPE_CREASE = 16,
  SCULPT_BRUSH_TYPE_BLOB = 17,
  SCULPT_BRUSH_TYPE_CLAY_STRIPS = 18,
  SCULPT_BRUSH_TYPE_MASK = 19,
  SCULPT_BRUSH_TYPE_DRAW_SHARP = 20,
  SCULPT_BRUSH_TYPE_ELASTIC_DEFORM = 21,
  SCULPT_BRUSH_TYPE_POSE = 22,
  SCULPT_BRUSH_TYPE_MULTIPLANE_SCRAPE = 23,
  SCULPT_BRUSH_TYPE_SLIDE_RELAX = 24,
  SCULPT_BRUSH_TYPE_CLAY_THUMB = 25,
  SCULPT_BRUSH_TYPE_CLOTH = 26,
  SCULPT_BRUSH_TYPE_DRAW_FACE_SETS = 27,
  SCULPT_BRUSH_TYPE_PAINT = 28,
  SCULPT_BRUSH_TYPE_SMEAR = 29,
  SCULPT_BRUSH_TYPE_BOUNDARY = 30,
  SCULPT_BRUSH_TYPE_DISPLACEMENT_ERASER = 31,
  SCULPT_BRUSH_TYPE_DISPLACEMENT_SMEAR = 32,
  SCULPT_BRUSH_TYPE_PLANE = 33,
  SCULPT_BRUSH_TYPE_BLUR = 34,
  SCULPT_BRUSH_TYPE_SCENE_PROJECT = 35,
  SCULPT_BRUSH_TYPE_LAYER_ERASER = 36,
  SCULPT_BRUSH_TYPE_TEXTURE_FILL = 37,
  SCULPT_BRUSH_TYPE_CLONE = 38,
  SCULPT_BRUSH_TYPE_CLONE_MESH = 39,
  SCULPT_BRUSH_TYPE_ERASE = 40,
};

/* Brush.curves_sculpt_brush_type. */
enum eBrushCurvesSculptType : char {
  CURVES_SCULPT_BRUSH_TYPE_COMB = 0,
  CURVES_SCULPT_BRUSH_TYPE_DELETE = 1,
  CURVES_SCULPT_BRUSH_TYPE_SNAKE_HOOK = 2,
  CURVES_SCULPT_BRUSH_TYPE_ADD = 3,
  CURVES_SCULPT_BRUSH_TYPE_GROW_SHRINK = 4,
  CURVES_SCULPT_BRUSH_TYPE_SELECTION_PAINT = 5,
  CURVES_SCULPT_BRUSH_TYPE_PINCH = 6,
  CURVES_SCULPT_BRUSH_TYPE_SMOOTH = 7,
  CURVES_SCULPT_BRUSH_TYPE_PUFF = 8,
  CURVES_SCULPT_BRUSH_TYPE_DENSITY = 9,
  CURVES_SCULPT_BRUSH_TYPE_SLIDE = 10,
};

/** #Brush.image_brush_type */
enum eBrushImagePaintType : char {
  IMAGE_PAINT_BRUSH_TYPE_DRAW = 0,
  IMAGE_PAINT_BRUSH_TYPE_SOFTEN = 1,
  IMAGE_PAINT_BRUSH_TYPE_SMEAR = 2,
  IMAGE_PAINT_BRUSH_TYPE_CLONE = 3,
  IMAGE_PAINT_BRUSH_TYPE_FILL = 4,
  IMAGE_PAINT_BRUSH_TYPE_MASK = 5,
};

/* The enums here should be kept in sync with the weight paint brush type.
 * This is because #smooth_brush_toggle_on and #smooth_brush_toggle_off
 * assumes that the blur brush has the same enum value. */
/** #Brush.vertex_brush_type */
enum eBrushVertexPaintType : char {
  VPAINT_BRUSH_TYPE_DRAW = 0,
  VPAINT_BRUSH_TYPE_BLUR = 1,
  VPAINT_BRUSH_TYPE_AVERAGE = 2,
  VPAINT_BRUSH_TYPE_SMEAR = 3,
};

/* See #eBrushVertexPaintType when changing this definition. */
/** #Brush.weight_brush_type */
enum eBrushWeightPaintType : char {
  WPAINT_BRUSH_TYPE_DRAW = 0,
  WPAINT_BRUSH_TYPE_BLUR = 1,
  WPAINT_BRUSH_TYPE_AVERAGE = 2,
  WPAINT_BRUSH_TYPE_SMEAR = 3,
};

/** #Brush.gpencil_brush_type */
enum eBrushGPaintType : char {
  GPAINT_BRUSH_TYPE_DRAW = 0,
  GPAINT_BRUSH_TYPE_FILL = 1,
  GPAINT_BRUSH_TYPE_ERASE = 2,
  GPAINT_BRUSH_TYPE_TINT = 3,
};

/** #Brush.gpencil_vertex_brush_type */
enum eBrushGPVertexType : char {
  GPVERTEX_BRUSH_TYPE_DRAW = 0,
  GPVERTEX_BRUSH_TYPE_BLUR = 1,
  GPVERTEX_BRUSH_TYPE_AVERAGE = 2,
  GPVERTEX_BRUSH_TYPE_TINT = 3,
  GPVERTEX_BRUSH_TYPE_SMEAR = 4,
  GPVERTEX_BRUSH_TYPE_REPLACE = 5,
};

/** #Brush.gpencil_sculpt_brush_type */
enum eBrushGPSculptType : char {
  GPSCULPT_BRUSH_TYPE_SMOOTH = 0,
  GPSCULPT_BRUSH_TYPE_THICKNESS = 1,
  GPSCULPT_BRUSH_TYPE_STRENGTH = 2,
  GPSCULPT_BRUSH_TYPE_GRAB = 3,
  GPSCULPT_BRUSH_TYPE_PUSH = 4,
  GPSCULPT_BRUSH_TYPE_TWIST = 5,
  GPSCULPT_BRUSH_TYPE_PINCH = 6,
  GPSCULPT_BRUSH_TYPE_RANDOMIZE = 7,
  GPSCULPT_BRUSH_TYPE_CLONE = 8,
};

/** #Brush.gpencil_weight_brush_type */
enum eBrushGPWeightType : char {
  GPWEIGHT_BRUSH_TYPE_DRAW = 0,
  GPWEIGHT_BRUSH_TYPE_BLUR = 1,
  GPWEIGHT_BRUSH_TYPE_AVERAGE = 2,
  GPWEIGHT_BRUSH_TYPE_SMEAR = 3,
};

/* direction that the brush displaces along */
enum eBrushSculpt_DispDir : int {
  SCULPT_DISP_DIR_AREA = 0,
  SCULPT_DISP_DIR_VIEW = 1,
  SCULPT_DISP_DIR_X = 2,
  SCULPT_DISP_DIR_Y = 3,
  SCULPT_DISP_DIR_Z = 4,
};

enum BrushMaskTool : char {
  BRUSH_MASK_DRAW = 0,
  BRUSH_MASK_SMOOTH = 1,
};

/* blur kernel types, Brush.blur_mode */
enum eBlurKernelType : int {
  KERNEL_GAUSSIAN = 0,
  KERNEL_BOX = 1,
};

/** #Brush.falloff_shape */
enum eBrushFalloffShape : char {
  PAINT_FALLOFF_SHAPE_SPHERE = 0,
  PAINT_FALLOFF_SHAPE_TUBE = 1,
};

/** #Brush.texture_clip_shape */
enum eBrushTextureClipShape : char {
  BRUSH_TEXTURE_CLIP_SPHERE = 0,
  BRUSH_TEXTURE_CLIP_RECTANGLE = 1,
};

enum eBrushCurvesSculptFlag : uint32_t {
  BRUSH_CURVES_SCULPT_FLAG_SCALE_UNIFORM = (1 << 0),
  BRUSH_CURVES_SCULPT_FLAG_GROW_SHRINK_INVERT = (1 << 1),
  BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_LENGTH = (1 << 2),
  BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_SHAPE = (1 << 3),
  BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_POINT_COUNT = (1 << 4),
  BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_RADIUS = (1 << 5),
};
ENUM_OPERATORS(eBrushCurvesSculptFlag)

enum eBrushCurvesSculptDensityMode : uint8_t {
  BRUSH_CURVES_SCULPT_DENSITY_MODE_AUTO = 0,
  BRUSH_CURVES_SCULPT_DENSITY_MODE_ADD = 1,
  BRUSH_CURVES_SCULPT_DENSITY_MODE_REMOVE = 2,
};

enum eBrushColorJitterSettings_Flag : int {
  BRUSH_COLOR_JITTER_USE_HUE_AT_STROKE = (1 << 0),
  BRUSH_COLOR_JITTER_USE_SAT_AT_STROKE = (1 << 1),
  BRUSH_COLOR_JITTER_USE_VAL_AT_STROKE = (1 << 2),
  BRUSH_COLOR_JITTER_USE_HUE_RAND_PRESS = (1 << 3),
  BRUSH_COLOR_JITTER_USE_SAT_RAND_PRESS = (1 << 4),
  BRUSH_COLOR_JITTER_USE_VAL_RAND_PRESS = (1 << 5),
};
ENUM_OPERATORS(eBrushColorJitterSettings_Flag)

/** #BrushCurvePatchSettings::length_mode — how the texture is mapped along the curve's length. */
enum eBrushCurvePatchLengthMode : char {
  BRUSH_CURVE_PATCH_LENGTH_DEFAULT = 0,
  BRUSH_CURVE_PATCH_LENGTH_REPEAT = 1,
  BRUSH_CURVE_PATCH_LENGTH_STRETCH = 2,
};

/** #BrushCurvePatchSettings::end_falloff — how the relief terminates at the curve's two ends. */
enum eBrushCurvePatchEndFalloff : char {
  BRUSH_CURVE_PATCH_END_HARD = 0,
  BRUSH_CURVE_PATCH_END_SMOOTH = 1,
};

/** #BrushCurvePatchSettings::radius_interp — how the per-point `radius` attribute transitions
 * between neighboring control points of the control curve.
 *
 * The core Bezier attribute interpolation is linear, so a point whose radius differs strongly
 * from its neighbors' kinks the ribbon's width exactly at the control point. The non-linear
 * profiles below replace that per-segment lerp when the ribbon is built (see
 * #CurvePatchRadiusInterp in `BKE_curve_patch.hh` for the math). Opacity is interpolated
 * separately, in arc-length space.
 *
 * Spline is the default for new brushes. A file written before this field existed reads back as
 * LINEAR (the zero value), which `versioning_520.cc` upgrades to SPLINE; LINEAR stays available as
 * an explicit choice afterwards. */
enum eBrushCurvePatchRadiusInterp : char {
  BRUSH_CURVE_PATCH_RADIUS_INTERP_LINEAR = 0,
  BRUSH_CURVE_PATCH_RADIUS_INTERP_SMOOTH = 1,
  BRUSH_CURVE_PATCH_RADIUS_INTERP_SPLINE = 2,
  BRUSH_CURVE_PATCH_RADIUS_INTERP_EASE = 3,
};

/** #BrushCurvePatchSettings::{start,end}_point_shape — profile of each open curve endpoint. */
enum eBrushCurvePatchPointShape : char {
  BRUSH_CURVE_PATCH_POINT_SQUARE = 0,
  BRUSH_CURVE_PATCH_POINT_ROUND = 1,
  BRUSH_CURVE_PATCH_POINT_TRIANGLE = 2,
};

/** #BrushCurvePatchSettings::stamp_mode — one stretched sheet or discrete stamps. */
enum eBrushCurvePatchStampMode : char {
  BRUSH_CURVE_PATCH_STAMP_RIBBON = 0,
  BRUSH_CURVE_PATCH_STAMP_STAMPS = 1,
};

/** #BrushCurvePatchSettings::stamp_layout — where STAMPS mode places its stamps.
 *
 * FILL is 0 so a file written before this field existed reads back as the historical
 * spacing-driven layout and no versioning code is needed. */
enum eBrushCurvePatchStampLayout : char {
  BRUSH_CURVE_PATCH_STAMP_LAYOUT_FILL = 0,   /* every Spacing along the arc */
  BRUSH_CURVE_PATCH_STAMP_LAYOUT_POINTS = 1, /* one stamp per control point */
};

/** #BrushCurvePatchSettings::stamp_projection — how a stamp's texture frame is built.
 *
 * CURVE keeps the stamp in the ribbon's curvilinear `(s, u)` space, so the texture bends with the
 * control curve. PLANAR freezes a rigid world frame per stamp, so the texture keeps its shape
 * through arbitrarily sharp turns and along a varying per-point radius. */
enum eBrushCurvePatchStampProjection : char {
  BRUSH_CURVE_PATCH_STAMP_PROJ_CURVE = 0,
  BRUSH_CURVE_PATCH_STAMP_PROJ_PLANAR = 1,
};

/** #BrushCurvePatchSettings::stamp_texture_source /
 * #BrushCurvePatchSettings::ribbon_texture_source — whether the Curve Patch samples the brush's
 * own texture or the brush's multi-texture data.
 *
 * SINGLE is 0 so a file written before these fields existed reads back as today's behavior and no
 * versioning code is needed. */
enum eBrushCurvePatchTexSource : char {
  BRUSH_CURVE_PATCH_TEX_SINGLE = 0,
  BRUSH_CURVE_PATCH_TEX_MULTI = 1,
};

#define MAX_BRUSH_PIXEL_RADIUS 500
#define MAX_BRUSH_PIXEL_DIAMETER 1000

/** #Brush.vertex_paint_channel_flag */
enum eBrushVertexPaintChannel {
  BRUSH_VPAINT_CHANNEL_R = (1 << 0),
  BRUSH_VPAINT_CHANNEL_G = (1 << 1),
  BRUSH_VPAINT_CHANNEL_B = (1 << 2),
  BRUSH_VPAINT_CHANNEL_A = (1 << 3),
};

}  // namespace blender
