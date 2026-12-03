/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup DNA
 */

#pragma once

#include "DNA_ID.h"
#include "DNA_color_types.h"
#include "DNA_colorband_types.h"
#include "DNA_defs.h"
#include "DNA_listBase.h"
#include "DNA_uuid_types.h"

#include "BLI_enum_flags.hh"

namespace blender {

#ifndef MAX_MTEX
#  define MAX_MTEX 18
#endif

struct AnimData;
struct Image;
struct Material;
struct Object;
struct bNodeTree;

/* MaterialGPencilStyle->flag */
enum eMaterialGPencilStyle_Flag : short {
  /* Fill Texture is a pattern */
  GP_MATERIAL_FILL_PATTERN = (1 << 0),
  /* don't display color */
  GP_MATERIAL_HIDE = (1 << 1),
  /* protected from further editing */
  GP_MATERIAL_LOCKED = (1 << 2),
  /* do onion skinning */
  GP_MATERIAL_HIDE_ONIONSKIN = (1 << 3),
  /* clamp texture */
  GP_MATERIAL_TEX_CLAMP = (1 << 4),
  /* mix fill texture */
  GP_MATERIAL_FILL_TEX_MIX = (1 << 5),
  /* Flip fill colors */
  GP_MATERIAL_FLIP_FILL = (1 << 6),
  /* Stroke Texture is a pattern */
  GP_MATERIAL_STROKE_PATTERN = (1 << 7),
  GP_MATERIAL_STROKE_SHOW = (1 << 8), /* Deprecated. Only used for compatibility. */
  GP_MATERIAL_FILL_SHOW = (1 << 9),   /* Deprecated. Only used for compatibility. */
  /* mix stroke texture */
  GP_MATERIAL_STROKE_TEX_MIX = (1 << 11),
  /* disable stencil clipping (overlap) */
  GP_MATERIAL_DISABLE_STENCIL = (1 << 12),
  /* Material used as stroke masking. */
  GP_MATERIAL_IS_STROKE_HOLDOUT = (1 << 13),
  /* Material used as fill masking. */
  GP_MATERIAL_IS_FILL_HOLDOUT = (1 << 14),
  /* Material use randomization. */
  GP_MATERIAL_USE_DOTS_RANDOMIZATION = static_cast<short>(1 << 15),
};
ENUM_OPERATORS(eMaterialGPencilStyle_Flag)

enum eMaterialGPencilStyle_Mode : int {
  GP_MATERIAL_MODE_LINE = 0,
  GP_MATERIAL_MODE_DOT = 1,
  GP_MATERIAL_MODE_SQUARE = 2,
};

enum eMaterialLineArtFlags : int {
  LRT_MATERIAL_MASK_ENABLED = (1 << 0),
  LRT_MATERIAL_CUSTOM_OCCLUSION_EFFECTIVENESS = (1 << 1),
  LRT_MATERIAL_CUSTOM_INTERSECTION_PRIORITY = (1 << 2),
};
ENUM_OPERATORS(eMaterialLineArtFlags)

/* maximum number of materials per material array.
 * (on object, mesh, light, etc.). limited by
 * short mat_nr in verts, faces.
 * -1 because for active material we store the index + 1 */
#define MAXMAT (32767 - 1)

/** #Material::flag */
enum eMaterial_Flag : short {
  /** For render. */
  MA_IS_USED = 1 << 0, /* UNUSED */
  /** For dope-sheet. */
  MA_DS_EXPAND = 1 << 1,
  /**
   * For dope-sheet (texture stack expander)
   * NOTE: this must have the same value as other texture stacks,
   * otherwise anim-editors will not read correctly.
   */
  MA_DS_SHOW_TEXS = 1 << 2,
};
ENUM_OPERATORS(eMaterial_Flag)

/** #Material::paint_layers_flag */
enum eMaterialPaintLayersFlag : short {
  /** The material carries a paint layer description, a stack of rows addressed by marker. */
  MA_PAINT_LAYERED = 1 << 0,
  /** The description changed; whatever is derived from it is out of date. */
  MA_PAINT_LAYERS_REGEN = 1 << 2,
  /**
   * A blend mode changed without changing the graph's shape: the generated Mix nodes take the new
   * mode in place, through the sync at the regeneration point. Carried in the file like
   * #MA_PAINT_LAYERS_REGEN, so a file saved between the edit and the sync catches up on load.
   */
  MA_PAINT_LAYERS_BLEND_SYNC = 1 << 3,
  /**
   * Some row with a bake had a value-only edit (`opacity`, `fill`, a mask value, `enabled`), or a
   * pixel edit arrived; the planner at the regeneration point re-bakes the rows whose stored hash no
   * longer matches. Set by the edit paths that cannot rebuild the tree the way
   * #MA_PAINT_LAYERS_REGEN does. Runtime only: a file never carries it.
   */
  MA_PAINT_LAYERS_BAKE_STALE = 1 << 4,
  /**
   * The user cancelled the heavy bake job; the worker is not queued again until the next edit, or
   * the same stale rows would restart it right away. Runtime only: a file never carries it.
   */
  MA_PAINT_LAYERS_BAKE_CANCELLED = 1 << 5,
  /**
   * The editor has a bake outstanding for this material: a debounce timer armed after an edit, or
   * a bake job started and not yet finished. BKE cannot see `wmJob` state, so this is the editor's
   * hand-off to #BKE_paint_layers_is_stale, set and cleared by the editor's scheduling code alone.
   * Runtime only: a file never carries it.
   */
  MA_PAINT_LAYERS_BAKE_SCHEDULED = 1 << 6,
  /**
   * An Image Editor shows this material's composite, so the maps of an edited Material row are
   * wanted while it is edited. Set by the editor's scheduling code at every scene update. Runtime
   * only: a file never carries it.
   */
  MA_PAINT_LAYERS_PREVIEW_WANTED = 1 << 7,
  /**
   * The last edit only moved values the generated tree already has sockets for, so the evaluated
   * material can keep the build it has and let it re-read those values instead of rebuilding (see
   * #GPU_material_values_update). Cleared by the evaluation that consumes it, and by any edit that
   * changes the shape. Runtime only: a file never carries it.
   */
  MA_PAINT_LAYERS_VALUES_ONLY = 1 << 8,
  /**
   * The pending regeneration was asked for by a gradient ramp edit alone. The kept regeneration
   * turns it into #MA_PAINT_LAYERS_VALUES_ONLY, since the ramp's stops are uniforms or band pixels.
   * Cleared by every other edit tag. Runtime only: a file never carries it.
   */
  MA_PAINT_LAYERS_RAMP_ONLY = 1 << 9,
  /**
   * The stack composites over the material's own node graph: the generated tree takes the channels
   * the graph feeds through interface inputs named `Source <channel>`, and the stack's rows lay
   * over them. The graph's nodes stay the user's -- the generator only ever re-aims the links that
   * fed the Principled into the generated instance, never edits a node. Set when an existing
   * material was converted (as opposed to a stack created from scratch), and carried in the file
   * because the graph the stack reads is part of the material.
   */
  MA_PAINT_LAYERS_SOURCE_GRAPH = 1 << 10,
  /**
   * The CPU-composite cache of the source graph (#Material::paint_layers_source_images) is behind
   * the graph's current content: the hash it was baked from no longer matches. Set by the editor's
   * update path when the graph hash moved, cleared when a cache bake lands. Runtime only: a file
   * never carries it -- the stored hash is the truth, and staleness is re-derived from it after a
   * load (see #BKE_paint_layers_source_cache_validate).
   */
  MA_PAINT_LAYERS_SOURCE_STALE = 1 << 11,
  /**
   * The paint-mode alpha checker is live on this material's generated graph: the coverage checker is
   * mixed over the Principled so the 3D Viewport reads uncovered pixels as "no data" while painting.
   * Set on the mode entry and cleared on the mode exit, so it never reaches a render. Runtime only:
   * the file reader drops it and closes the chain's gate, so a file saved while painting does not
   * load back with the checker on. A memfile undo keeps it, so Ctrl+Z keeps the display aid.
   */
  MA_PAINT_LAYERS_ALPHA_CHECKER = 1 << 12,
  /**
   * The material is in Frozen mode: #Material::paint_layers_frozen holds the authoritative snapshot
   * of the stack's per-channel results, and the live stack is not evaluated. Persisted: a frozen
   * material opens frozen and does not re-bake. Meaningful only together with #MA_PAINT_LAYERED.
   */
  MA_PAINT_LAYERS_FROZEN = 1 << 13,
  /**
   * A freeze job is capturing the stack right now. The material is still live (the snapshot is not
   * committed and #MA_PAINT_LAYERS_FROZEN is not set), so every edit and every regeneration must be
   * refused until the job commits or aborts, or the live tree could be rebuilt under the pixels
   * being composited. Runtime only: a file never carries it.
   */
  MA_PAINT_LAYERS_FREEZING = 1 << 14,
};
ENUM_OPERATORS(eMaterialPaintLayersFlag)

/**
 * #Material::paint_layers_gradient_bake: when an AUTO row's Gradient is baked. It answers only the
 * automatic bake -- an Always or Never the user chose on the row itself outranks it.
 */
enum eMaterialPaintLayersGradientBake : int8_t {
  /** The zero files saved before the setting carry: bake the Gradient as before. */
  MA_PAINT_LAYERS_GRADIENT_BAKE_ALWAYS = 0,
  /**
   * Bake only from a stack the node-count rules already call heavy: a light graph stays live.
   */
  MA_PAINT_LAYERS_GRADIENT_BAKE_ONLY_COMPLEX = 1,
  /** Never bake a Gradient automatically; the row stays live. */
  MA_PAINT_LAYERS_GRADIENT_BAKE_NEVER = 2,
};

/** #Material::paint_layers_preview_flag */
enum eMaterialPaintPreviewFlag : char {
  /** The preview renders after #Material::paint_layers_preview_delay, not right after an edit. */
  MA_PAINT_PREVIEW_DELAYED = 1 << 0,
  /**
   * The user's "Preview Cache Only": every Material row shows the maps rendered from its source
   * and never the source's graph live, the way an Always row always does. Unlike the runtime
   * #MA_PAINT_LAYERS_PREVIEW_WANTED (the Image Editor's "the composite is on screen" mark, a
   * derived state the blend reader strips from a loaded file), this bit is a setting of the
   * material and is saved with the file.
   */
  MA_PAINT_PREVIEW_CACHE_ONLY = 1 << 1,
};

/** #Material::paint_layers_preview_size: the preview's side; capped by the row's own size. */
enum eMaterialPaintPreviewSize : char {
  /** Zero is 2048, so files saved before the setting read as the default. */
  MA_PAINT_PREVIEW_SIZE_2048 = 0,
  MA_PAINT_PREVIEW_SIZE_256 = 1,
  MA_PAINT_PREVIEW_SIZE_512 = 2,
  MA_PAINT_PREVIEW_SIZE_1024 = 3,
  MA_PAINT_PREVIEW_SIZE_4096 = 4,
  MA_PAINT_PREVIEW_SIZE_AUTO = 5,
};

/** #Material::paint_layers_preview_delay */
enum eMaterialPaintPreviewDelay : char {
  MA_PAINT_PREVIEW_DELAY_5S = 0,
  MA_PAINT_PREVIEW_DELAY_10S = 1,
  MA_PAINT_PREVIEW_DELAY_15S = 2,
  MA_PAINT_PREVIEW_DELAY_25S = 3,
};

/** #Material::paint_layers_composite_device: what shades the Image Editor's 2D preview. */
enum eMaterialPaintCompositeDevice : char {
  MA_PAINT_COMPOSITE_GPU = 0,
  MA_PAINT_COMPOSITE_CPU = 1,
};

/* ramps */
enum eMaterial_RampBlend : int {
  MA_RAMP_BLEND = 0,
  MA_RAMP_ADD = 1,
  MA_RAMP_MULT = 2,
  MA_RAMP_SUB = 3,
  MA_RAMP_SCREEN = 4,
  MA_RAMP_DIV = 5,
  MA_RAMP_DIFF = 6,
  MA_RAMP_DARK = 7,
  MA_RAMP_LIGHT = 8,
  MA_RAMP_OVERLAY = 9,
  MA_RAMP_DODGE = 10,
  MA_RAMP_BURN = 11,
  MA_RAMP_HUE = 12,
  MA_RAMP_SAT = 13,
  MA_RAMP_VAL = 14,
  MA_RAMP_COLOR = 15,
  MA_RAMP_SOFT = 16,
  MA_RAMP_LINEAR = 17,
  MA_RAMP_EXCLUSION = 18,
};

/**
 * The blend codes past the Mix node's own range -- the stack modes a single `ShaderNodeMix` cannot
 * express -- are runtime-only and live in #BKE_paint_material_composite.hh as
 * #eMaterialPaintBlend: they continue the #eMaterial_RampBlend numbering (19 is the normal
 * combine, which has a group of its own) but are not file data and name no Mix blend type, so
 * they do not belong to a DNA header. No Mix node may hold one, which is why the modes of that
 * range are built out of the ".PBR Blend" group's own nodes.
 */

/** #MTex::texco */
enum eMTex_TexCo : int {
  TEXCO_ORCO = 1 << 0,
  // TEXCO_REFL = 1 << 1, /* Deprecated. */
  // TEXCO_NORM = 1 << 2, /* Deprecated. */
  TEXCO_GLOB = 1 << 3,
  TEXCO_UV = 1 << 4,
  TEXCO_OBJECT = 1 << 5,
  // TEXCO_LAVECTOR = 1 << 6, /* Deprecated. */
  // TEXCO_VIEW = 1 << 7,     /* Deprecated. */
  // TEXCO_STICKY = 1 << 8,   /* Deprecated. */
  // TEXCO_OSA = 1 << 9,      /* Deprecated. */
  TEXCO_WINDOW = 1 << 10,
  // NEED_UV = 1 << 11,       /* Deprecated. */
  // TEXCO_TANGENT = 1 << 12, /* Deprecated. */
  /** still stored in `vertex->accum`, 1 D. */
  TEXCO_STRAND = 1 << 13,
  /** strand is used for normal materials, particle for halo materials */
  TEXCO_PARTICLE = 1 << 13,
  // TEXCO_STRESS = 1 << 14, /* Deprecated. */
  // TEXCO_SPEED = 1 << 15,  /* Deprecated. */
};
ENUM_OPERATORS(eMTex_TexCo)

/** #MTex::mapto */
enum eMTex_MapTo : int {
  MAP_COL = 1 << 0,
  MAP_ALPHA = 1 << 7,
};
ENUM_OPERATORS(eMTex_MapTo)

/** #Material::pr_type */
enum ePreviewType : char {
  MA_FLAT = 0,
  MA_SPHERE = 1,
  MA_CUBE = 2,
  MA_SHADERBALL = 3,
  MA_SPHERE_A = 4, /* Used for icon renders only. */
  MA_TEXTURE = 5,
  MA_LAMP = 6,
  MA_SKY = 7,
  MA_HAIR = 10,
  MA_ATMOS = 11,
  MA_CLOTH = 12,
  MA_FLUID = 13,
};

/** #Material::pr_flag */
enum eMaterial_PreviewFlag : short {
  MA_PREVIEW_WORLD = 1 << 0,
};
ENUM_OPERATORS(eMaterial_PreviewFlag)

/** #Material::surface_render_method */
enum eMaterial_SurfaceRenderMethod : char {
  MA_SURFACE_METHOD_DEFERRED = 0,
  MA_SURFACE_METHOD_FORWARD = 1,
};

/** #Material::volume_intersection_method */
enum eMaterial_VolumeIntersectionMethod : char {
  MA_VOLUME_ISECT_FAST = 0,
  MA_VOLUME_ISECT_ACCURATE = 1,
};

/** #Material::blend_method */
enum eMaterial_BlendMethod : char {
  MA_BM_SOLID = 0,
  // MA_BM_ADD = 1, /* deprecated */
  // MA_BM_MULTIPLY = 2,  /* deprecated */
  MA_BM_CLIP = 3,
  MA_BM_HASHED = 4,
  MA_BM_BLEND = 5,
};

/** #Material::blend_flag */
enum eMaterial_BlendFlag : char {
  MA_BL_HIDE_BACKFACE = (1 << 0),
  MA_BL_SS_REFRACTION = (1 << 1),
  MA_BL_CULL_BACKFACE = (1 << 2),
  MA_BL_TRANSLUCENCY = (1 << 3),
  MA_BL_LIGHTPROBE_VOLUME_DOUBLE_SIDED = (1 << 4),
  MA_BL_CULL_BACKFACE_SHADOW = (1 << 5),
  MA_BL_TRANSPARENT_SHADOW = (1 << 6),
  MA_BL_THICKNESS_FROM_SHADOW = static_cast<char>(1 << 7),
};
ENUM_OPERATORS(eMaterial_BlendFlag)

/** #Material::blend_shadow */
enum eMaterial_BlendShadow : char {
  MA_BS_NONE = 0,
  MA_BS_SOLID = 1,
  MA_BS_CLIP = 2,
  MA_BS_HASHED = 3,
};

/** #Material::displacement_method */
enum eMaterial_DisplacementMethod : char {
  MA_DISPLACEMENT_BUMP = 0,
  MA_DISPLACEMENT_DISPLACE = 1,
  MA_DISPLACEMENT_BOTH = 2,
};

/** #Material::thickness_mode */
enum eMaterial_ThicknessMode : char {
  MA_THICKNESS_SPHERE = 0,
  MA_THICKNESS_SLAB = 1,
};

/* Grease Pencil Stroke styles */
enum eMaterialGPencilStyle_StrokeStyle : short {
  GP_MATERIAL_STROKE_STYLE_SOLID = 0,
  GP_MATERIAL_STROKE_STYLE_TEXTURE = 1,
};

/* Grease Pencil Fill styles */
enum eMaterialGPencilStyle_FillStyle : short {
  GP_MATERIAL_FILL_STYLE_SOLID = 0,
  GP_MATERIAL_FILL_STYLE_GRADIENT = 1,
  GP_MATERIAL_FILL_STYLE_CHECKER = 2, /* DEPRECATED (only for convert old files) */
  GP_MATERIAL_FILL_STYLE_TEXTURE = 3,
};

/* Grease Pencil Gradient Types */
enum eMaterialGPencilStyle_GradientType : int {
  GP_MATERIAL_GRADIENT_LINEAR = 0,
  GP_MATERIAL_GRADIENT_RADIAL = 1,
};

/* Grease Pencil Follow Drawing Modes */
enum eMaterialGPencilStyle_FollowMode : int {
  GP_MATERIAL_FOLLOW_PATH = 0,
  GP_MATERIAL_FOLLOW_OBJ = 1,
  GP_MATERIAL_FOLLOW_FIXED = 2,
};

/* Grease Pencil Placement Drawing Modes */
enum eMaterialGPencilPlacementMode : int {
  GP_MATERIAL_PLACEMENT_COUNT = 0,
  GP_MATERIAL_PLACEMENT_RADIUS = 1,
  GP_MATERIAL_PLACEMENT_DENSITY = 2,
};

struct TexPaintSlot {
  DNA_DEFINE_CXX_METHODS(TexPaintSlot)

  /** Image to be painted on. Mutual exclusive with attribute_name. */
  struct Image *ima = nullptr;
  struct ImageUser *image_user = nullptr;

  /**
   * Custom-data index for uv layer, #MAX_CUSTOMDATA_LAYER_NAME_NO_PREFIX.
   * May reference #NodeShaderUVMap::uv_name.
   */
  char *uvname = nullptr;
  /**
   * Color attribute name when painting using color attributes. Mutual exclusive with ima.
   * Points to the name of a CustomDataLayer.
   */
  char *attribute_name = nullptr;
  /** Do we have a valid image and UV map or attribute. */
  int valid = 0;
  /** Copy of node interpolation setting. */
  int interp = 0;
  /** Cached copy of #NodeTexImage.paint_slot_type. */
  char slot_type = 0;
  char _pad[7] = {};
};

/** Runtime-only resolution cache for #BKE_paint_principled_channel_image_get. Not saved to disk. */
struct MaterialPaintChannelCache {
  DNA_DEFINE_CXX_METHODS(MaterialPaintChannelCache)

  struct Image *image = nullptr;
  struct ImageUser *iuser = nullptr;
  char valid = 0;
  char resolved = 0;
  /** Pad to 8-byte alignment (pointers force align 8; size must be multiple of align). */
  char _pad[6] = {};
};

struct MaterialGPencilStyle {
  DNA_DEFINE_CXX_METHODS(MaterialGPencilStyle)

  /** Texture image for strokes. */
  struct Image *sima = nullptr;
  /** Texture image for filling. */
  struct Image *ima = nullptr;
  /** Color for paint and strokes (alpha included). */
  float stroke_rgba[4] = {};
  /** Color that should be used for drawing "fills" for strokes (alpha included). */
  float fill_rgba[4] = {};
  /** Secondary color used for gradients and other stuff. */
  float mix_rgba[4] = {};
  /** Settings. */
  eMaterialGPencilStyle_Flag flag = {};
  /** Custom index for passes. */
  short index = 0;
  /** Style for drawing strokes (used to select shader type). */
  eMaterialGPencilStyle_StrokeStyle stroke_style = GP_MATERIAL_STROKE_STYLE_SOLID;
  /** Style for filling areas (used to select shader type). */
  eMaterialGPencilStyle_FillStyle fill_style = GP_MATERIAL_FILL_STYLE_SOLID;
  /** Factor used to define shader behavior (several uses). */
  float mix_factor = 0;
  /** Angle used for gradients orientation. */
  DNA_DEPRECATED float gradient_angle = 0;
  /** Radius for radial gradients. */
  DNA_DEPRECATED float gradient_radius = 0;
  char _pad2[4] = {};
  /** UV coordinates scale. */
  DNA_DEPRECATED float gradient_scale[2] = {};
  /** Factor to shift filling in 2d space. */
  DNA_DEPRECATED float gradient_shift[2] = {};
  /** Angle used for texture orientation. */
  float texture_angle = 0;
  /** Texture scale (separated of uv scale). */
  float texture_scale[2] = {};
  /** Factor to shift texture in 2d space. */
  float texture_offset[2] = {};
  /** Texture opacity. */
  DNA_DEPRECATED float texture_opacity = 0;
  /** Pixel size for uv along the stroke. */
  float texture_pixsize = 0;
  /** Drawing mode (line or dots). */
  eMaterialGPencilStyle_Mode mode = GP_MATERIAL_MODE_LINE;

  /** Type of gradient. */
  eMaterialGPencilStyle_GradientType gradient_type = GP_MATERIAL_GRADIENT_LINEAR;

  /** Factor used to mix texture and stroke color. */
  float mix_stroke_factor = 0;
  /** Mode used to align Dots and Boxes with stroke drawing path and object rotation */
  eMaterialGPencilStyle_FollowMode alignment_mode = GP_MATERIAL_FOLLOW_PATH;
  /** Rotation for texture for Dots and Squares. */
  float alignment_rotation = 0;
  /** Placement mode for Dots and Squares. */
  eMaterialGPencilPlacementMode placement_mode = GP_MATERIAL_PLACEMENT_COUNT;
  /* Number of points per segment when placement mode is `GP_MATERIAL_PLACEMENT_COUNT` */
  int placement_count = 0;
  /* Radius factor for points when placement mode is `GP_MATERIAL_PLACEMENT_RADIUS` */
  float placement_radius_spacing = 0;
  /* Point density per unit when placement mode is `GP_MATERIAL_PLACEMENT_DENSITY` */
  float placement_density = 0;

  float random_size_factor = 0;
  float random_strength_factor = 0;
  float random_rotation_factor = 0;

  float random_hue_factor = 0;
  float random_saturation_factor = 0;
  float random_value_factor = 0;

  float random_noise_scale = 0;
  char _pad3[4] = {};
};

struct MaterialLineArt {
  eMaterialLineArtFlags flags = {};

  /* Used to filter line art occlusion edges */
  unsigned char material_mask_bits = 0;

  /** Maximum 255 levels of equivalent occlusion. */
  unsigned char mat_occlusion = 1;

  unsigned char intersection_priority = 0;

  char _pad = {};
};

/** #MaterialPaintLayer::flag */
enum eMaterialPaintLayerFlag : int16_t {
  /** The layer takes part in the stack. */
  MA_PAINT_LAYER_ENABLED = 1 << 0,
  /**
   * The mask item that is the layer's base mask. Always the first item of the owner's
   * #MaterialPaintLayer::mask_stack, and removed only together with the whole mask.
   */
  MA_PAINT_LAYER_MASK_BASE = 1 << 1,
  /**
   * A map-coverage mask item outputs its match scaled by its Base Color constant (the standard
   * gradient value) instead of the plain White/Black result. Its output is `match * value`, so a
   * value of one reads as White. Only meaningful on a map-coverage item.
   */
  MA_PAINT_LAYER_MASK_ITEM_GRADIENT = 1 << 2,
  /**
   * A Color ID mask item compares each colour with its own tolerance, and the shared tolerance and
   * softness are unused. Advanced mode; changes the generated graph's shape.
   */
  MA_PAINT_LAYER_MASK_ITEM_COLOR_ID_ADVANCED = 1 << 3,
  /**
   * The output map carries the coverage in the alpha channel, with a transparent background, rather
   * than as a filled grey. Stored for consumers that export or reuse the mask as an image.
   */
  MA_PAINT_LAYER_MASK_ITEM_ALPHA_BACKGROUND = 1 << 4,
  /**
   * The row is protected from painting. It changes no pixel, no topology and no value the stack is
   * evaluated with, so it only answers the paint target and the UI.
   */
  MA_PAINT_LAYER_LOCKED = 1 << 5,
  /**
   * The row is the Fill a material conversion's bake created. Only such a row is filled again by a
   * later bake of the same conversion: a Fill the user made by hand never carries the bit, so a
   * re-bake adds a fresh Fill instead of touching theirs. The bit survives a Revert, which keeps
   * the rows, so the reuse reaches a stack re-baked after reverting. Files written before the bit
   * existed read it as zero: their conversion fills are not reused, and a re-bake stacks a fresh
   * Fill on top -- the safe direction for a stack the bit knows nothing about.
   */
  MA_PAINT_LAYER_CONVERSION_FILL = 1 << 6,
  /**
   * A reader that can take a whole layer (a Normal to Mask mask item) is in its Row source mode:
   * the source it lists and keeps is a layer's result, not a point it was given. Which of the two
   * kinds of source a reader names is a choice that has to outlive an empty source, so it is a
   * bit of its own. Files written before the bit existed read it as zero: the Anchor mode they
   * were saved in.
   */
  MA_PAINT_LAYER_ANCHOR_SOURCE_ROW = 1 << 7,
};
ENUM_OPERATORS(eMaterialPaintLayerFlag)

/** #MaterialPaintLayer::object_mask_type */
enum eMaterialPaintLayerObjectMaskType : int8_t {
  MA_PAINT_LAYER_OBJECT_MASK_MESH = 0,
  MA_PAINT_LAYER_OBJECT_MASK_UV_TILES = 1,
};

/** #MaterialPaintLayer::object_mask_flag */
enum eMaterialPaintLayerObjectMaskFlag : int8_t {
  /**
   * The row has an object mask: set by the first hidden object or tile, and what makes the
   * generator build the Attribute nodes.
   */
  MA_PAINT_LAYER_OBJECT_MASK_ACTIVE = 1 << 0,
};

/**
 * #MaterialPaintLayer::color_tag: the display tag of a layer group (a folder).
 *
 * Zero means "no tag" rather than Grease Pencil's -1, because the field is carved out of
 * #MaterialPaintLayer's existing padding and therefore reads back as zero from every file written
 * before it existed. #eSculptLayerColorTag makes the same choice for the same reason. The eight
 * colors are drawn with the collection palette, so the tag maps to `btheme->collection_color` by
 * subtracting #MA_PAINT_LAYER_COLOR_01.
 */
enum eMaterialPaintLayerColorTag : int8_t {
  MA_PAINT_LAYER_COLOR_NONE = 0,
  MA_PAINT_LAYER_COLOR_01 = 1,
  MA_PAINT_LAYER_COLOR_02 = 2,
  MA_PAINT_LAYER_COLOR_03 = 3,
  MA_PAINT_LAYER_COLOR_04 = 4,
  MA_PAINT_LAYER_COLOR_05 = 5,
  MA_PAINT_LAYER_COLOR_06 = 6,
  MA_PAINT_LAYER_COLOR_07 = 7,
  MA_PAINT_LAYER_COLOR_08 = 8,

  /** Not a tag: the number of values the field accepts, "none" included. */
  MA_PAINT_LAYER_COLOR_TOT = 9,
};

/**
 * #MaterialPaintLayer::role. Numerically matches the reference's role table.
 */
enum eMaterialPaintLayerRole : int8_t {
  /** A row of the stack. */
  MA_PAINT_LAYER_ROLE_LAYER = 0,
  /**
   * A content correction of an owner row's #MaterialPaintLayer::effects: a map laid over the owner's
   * colour in each channel it carries, below the owner's own blend.
   */
  MA_PAINT_LAYER_ROLE_EFFECT = 1,
  /** An item of an owner row's #MaterialPaintLayer::mask_stack: coverage laid over its factor. */
  MA_PAINT_LAYER_ROLE_MASK_ITEM = 2,
};

/** #MaterialPaintLayer::blend -- how the row combines with what is below it. */
enum eMaterialPaintLayerBlend : int8_t {
  MA_PAINT_LAYER_BLEND_MIX = 0,
  MA_PAINT_LAYER_BLEND_MULTIPLY = 1,
  MA_PAINT_LAYER_BLEND_OVERLAY = 2,
  MA_PAINT_LAYER_BLEND_ADD = 3,
  /** Internal: the Normal channel forces it. Never offered as a user choice. */
  MA_PAINT_LAYER_BLEND_NORMAL_COMBINE = 4,
  MA_PAINT_LAYER_BLEND_DARKEN = 5,
  MA_PAINT_LAYER_BLEND_BURN = 6,
  MA_PAINT_LAYER_BLEND_LIGHTEN = 7,
  MA_PAINT_LAYER_BLEND_SCREEN = 8,
  MA_PAINT_LAYER_BLEND_DODGE = 9,
  MA_PAINT_LAYER_BLEND_SUBTRACT = 10,
  MA_PAINT_LAYER_BLEND_DIVIDE = 11,
  MA_PAINT_LAYER_BLEND_DIFFERENCE = 12,
  MA_PAINT_LAYER_BLEND_EXCLUSION = 13,
  MA_PAINT_LAYER_BLEND_SOFT_LIGHT = 14,
  MA_PAINT_LAYER_BLEND_LINEAR_LIGHT = 15,
  MA_PAINT_LAYER_BLEND_HUE = 16,
  MA_PAINT_LAYER_BLEND_SATURATION = 17,
  MA_PAINT_LAYER_BLEND_COLOR = 18,
  MA_PAINT_LAYER_BLEND_VALUE = 19,
  /**
   * The Normal channel only, as a per-channel override: the upper normal replaces the lower one
   * instead of being combined with it (#MA_PAINT_LAYER_BLEND_NORMAL_COMBINE). Never offered as a
   * row-level choice, and never on another channel.
   */
  MA_PAINT_LAYER_BLEND_NORMAL_REPLACE = 20,
  /**
   * The four Photoshop-family light modes and the two whole-colour comparisons. A Mix node has no
   * blend type for any of them, so each is built out of nodes the paint Blend group already knows
   * (see #eMaterialPaintBlend, where these codes continue the `MA_RAMP_*` range).
   */
  MA_PAINT_LAYER_BLEND_HARD_LIGHT = 21,
  /** Color Burn under a hard base, Color Dodge over a soft one: the two halves pick on 0.5. */
  MA_PAINT_LAYER_BLEND_VIVID_LIGHT = 22,
  /** Darken or Lighten, chosen the same way, with the layer's colour pushed to twice or less. */
  MA_PAINT_LAYER_BLEND_PIN_LIGHT = 23,
  /** `below + layer - 1`, the multiply of the negatives. */
  MA_PAINT_LAYER_BLEND_LINEAR_BURN = 24,
  /** The whole colour with the greater RGB sum wins, rather than one channel at a time. */
  MA_PAINT_LAYER_BLEND_LIGHTER_COLOR = 25,
  /** The whole colour with the lesser RGB sum wins. */
  MA_PAINT_LAYER_BLEND_DARKER_COLOR = 26,
};

/**
 * #MaterialPaintLayerChannelSettings::height_blend -- how a row's Height record is laid over the
 * height below it. Unlike the colour blends, every mode works on the distance from the neutral
 * level, so a neutral record is a no-op whatever the mode. Inherit follows the row's ordinary
 * blend; Mix, Add and Subtract keep their meaning there, and every other blend reads as Mix. The
 * Height channel alone reads it; the values are not #eMaterialPaintLayerBlend codes.
 */
enum eMaterialPaintLayerHeightBlend : int8_t {
  /** Follow the row's own colour blend, the way a row written before the height modes reads. */
  MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT = 0,
  MA_PAINT_LAYER_HEIGHT_BLEND_MIX = 1,
  MA_PAINT_LAYER_HEIGHT_BLEND_ADD = 2,
  MA_PAINT_LAYER_HEIGHT_BLEND_SUBTRACT = 3,
  /** The greater height wins; the layer's alpha covers the other channels where it won. */
  MA_PAINT_LAYER_HEIGHT_BLEND_COMPARE = 4,
};

/** #MaterialPaintLayer::source -- what the row paints with. */
enum eMaterialPaintLayerSource : int8_t {
  /** A painted map per channel. */
  MA_PAINT_LAYER_SOURCE_IMAGE = 0,
  /** A flat colour the row lays whatever its channels' alpha; a Fill. */
  MA_PAINT_LAYER_SOURCE_CONSTANT = 1,
  /**
   * Another material, read through #MaterialPaintLayer::material: the row lays what that material
   * shows in the paint channels. It owns no channel records and no maps of its own.
   */
  MA_PAINT_LAYER_SOURCE_MATERIAL = 2,
  /**
   * A node group of the user's own, read through #MaterialPaintLayer::kind_tree: the row lays what
   * the group's paint-channel outputs show, computed over the map by the shader-bake. The group's
   * interface follows the node-group convention (`BKE_paint_layers_node_group.hh`): `Result` (or
   * one output per paint channel) is the content, every other input but `UV` and `Mask` is a
   * parameter of the row's dynamic kind schema. It owns channel records and no maps of its own.
   * Numerically matches the reference's source table, which reserved 3 for this source.
   */
  MA_PAINT_LAYER_SOURCE_NODE_GROUP = 3,
  /**
   * A folder: the row holds its stack in #MaterialPaintLayer::children and lays their isolated
   * result over what is below with its own blend, opacity and mask. It owns no channel records and
   * no maps.
   */
  MA_PAINT_LAYER_SOURCE_STACK = 4,
  /**
   * A geometry map of the owning object (ambient occlusion, curvature, normal, ...), read from the
   * material's shared UV atlas. The row stores only the abstract map type
   * (#MaterialPaintLayer::mesh_map_type); the pixels live on the material as a #MaterialMeshMapSlot,
   * so the same stack can be placed on another object without rewriting the row.
   */
  MA_PAINT_LAYER_SOURCE_MESH_MAP = 5,
  /**
   * A filter: no colour of its own, it changes the colour it reads. The member is
   * #MaterialPaintLayer::kind_subtype (#eMaterialPaintLayerFilter). Only as a correction for now.
   */
  MA_PAINT_LAYER_SOURCE_FILTER = 6,
  /**
   * An Anchor Point or an Anchor Point Reader: the marker publishes a slice of its row, the reader
   * lays that slice. The member is #MaterialPaintLayer::kind_subtype
   * (#eMaterialPaintLayerAnchorPoint).
   */
  MA_PAINT_LAYER_SOURCE_ANCHOR_POINT = 8,
  /**
   * A procedural generator: it produces its colour and coverage from the shading coordinates
   * instead of a map. The member is #MaterialPaintLayer::kind_subtype
   * (#eMaterialPaintLayerGenerator). The Gradient keeps its parameters in
   * #MaterialPaintLayer::gradient; every other generator keeps them in its kind's schema, in
   * #MaterialPaintLayer::system_properties, and holds no payload. It owns channel records for the
   * channels it takes part in, but no map: a stroke never writes into it.
   */
  MA_PAINT_LAYER_SOURCE_GENERATOR = 7,
  /**
   * A Curve Patch effect: it paints its channels from the 3D control curves of its own PaintVector
   * container, through a private snapshot of the brush it was created with. The payload is
   * #MaterialPaintLayer::curve_patch. Only as an effect of another row.
   */
  MA_PAINT_LAYER_SOURCE_CURVE_PATCH = 9,
  /**
   * A Text Decal effect: it paints its channels with the content of a Text object (#Object, type
   * OB_FONT), rasterized into its channel maps and re-baked whenever the object's text or
   * formatting changes. The payload is #MaterialPaintLayer::text_decal. Only as an effect of
   * another row.
   */
  MA_PAINT_LAYER_SOURCE_TEXT = 10,
};

/**
 * #MaterialPaintLayer::material_scope -- what of #MaterialPaintLayer::material a
 * #MA_PAINT_LAYER_SOURCE_MATERIAL row reads. Zero keeps the whole material, so a file written
 * before the field existed reads unchanged.
 */
enum eMaterialPaintLayerMaterialScope : int8_t {
  /** The whole material: the behaviour of a row written before the field existed. */
  MA_PAINT_LAYER_MATERIAL_SCOPE_MATERIAL = 0,
  /**
   * The isolated result of one stack row of the source (#MaterialPaintLayer::material_row_marker):
   * a leaf lays its own result, a folder the composite of its children. The result is rendered
   * into the row's maps in both canvas modes (there is no live form for a slice of another
   * material's stack), so the row follows its source the way the maps of a rendered Normal do;
   * #material_canvas_mode decides whether those maps are read at the row's UV or on a canvas.
   */
  MA_PAINT_LAYER_MATERIAL_SCOPE_ROW = 1,
};

/**
 * #MaterialPaintLayer::source_refresh -- whether the row follows its source by itself, or waits for
 * the Update Now button. Zero keeps the behaviour rows written before the field existed.
 */
enum eMaterialPaintLayerSourceRefresh : int8_t {
  /** Follow the source: a change re-bakes the row after the editor's debounce. */
  MA_PAINT_LAYER_SOURCE_REFRESH_AUTO = 0,
  /**
   * Keep the row as it is: a change only marks the row stale for the status line to show, and no
   * automatic render follows. The Update Now button (#MATERIAL_OT_paint_layer_source_update_now)
   * is the only thing that re-renders it.
   */
  MA_PAINT_LAYER_SOURCE_REFRESH_MANUAL = 1,
};

/**
 * #MaterialPaintLayer::material_canvas_mode -- how a Material row shows its source. Zero is Live.
 * A narrowed row (#MA_PAINT_LAYER_MATERIAL_SCOPE_ROW) reads the referenced row's rendered result in
 * both modes: Live UV reads it at the row's UV, Canvas renders it into a canvas.
 *
 * Accepted behaviour change (not versioned): before narrowed rows had a Live mode, a narrowed row
 * was always a canvas and its #material_canvas_mode meant nothing, so a file saved then holds zero
 * for it. On load such a row now reads as Live -- its result at the row's UV, without the Mapping
 * and the projections -- rather than as the canvas it used to be. This is deliberate: there is no
 * versioning for paint layers, and a silent Live is the narrower, cheaper form of the same render.
 * Only an explicit Canvas choice brings the canvas, the Mapping and the projections back.
 */
enum eMaterialPaintLayerCanvasMode : int8_t {
  /** Live UV: the source's graph is evaluated as it is, at the active UV of its main path. */
  MA_PAINT_LAYER_CANVAS_MODE_LIVE = 0,
  /**
   * Canvas: the source is rendered into the row's maps (#MaterialPaintLayerBake) and read like an
   * image on the standard 0-1 UV, so the row's Mapping and the projections apply to it. Updates go
   * through the render (the row's #source_refresh decides when), not instantly.
   */
  MA_PAINT_LAYER_CANVAS_MODE_CANVAS = 1,
};

/**
 * #MaterialPaintLayer::material_canvas_aspect -- how a canvas Material row's canvas takes its
 * width-to-height ratio. Zero keeps the source's own ratio, so a file written before the field
 * existed reads unchanged.
 */
enum eMaterialPaintLayerCanvasAspect : int8_t {
  /** The ratio of the source: the referenced row's content (ROW) or the source material's canvas
   * (FULL). */
  MA_PAINT_LAYER_CANVAS_ASPECT_SOURCE = 0,
  /** A square canvas: the width and the height are the row's canvas size. */
  MA_PAINT_LAYER_CANVAS_ASPECT_SQUARE = 1,
  /** The explicit width and height (#MaterialPaintLayer::material_canvas_width / _height). */
  MA_PAINT_LAYER_CANVAS_ASPECT_CUSTOM = 2,
};

/**
 * #MaterialPaintLayer::kind_subtype of a #MA_PAINT_LAYER_SOURCE_TEXT row. The effect and the mask
 * item are two kinds: the effect is a Fill-like row (channel values and textures, with the text as
 * the mask of the whole effect), the mask item is the text's coverage alone.
 */
enum eMaterialPaintLayerTextKind : int16_t {
  MA_PAINT_LAYER_TEXT_EFFECT = 0,
  MA_PAINT_LAYER_TEXT_MASK = 1,
};

/** #MaterialPaintLayerText::fit: how the text's bounds map onto the square raster. */
enum eMaterialPaintLayerTextFit : int8_t {
  /** Fit the longer side into the square minus padding; centre the other one. */
  MA_PAINT_LAYER_TEXT_FIT_CONTAIN = 0,
  /** Stretch X and Y independently into the square minus padding. */
  MA_PAINT_LAYER_TEXT_FIT_STRETCH = 1,
};

/** #MaterialPaintLayerText::bend_mode: how the text is laid along the bend curve. */
enum eMaterialPaintLayerTextBendMode : int8_t {
  /**
   * The text spans the curve: the advances and the glyph widths stretch along the curve so the
   * whole text fills it from #MaterialPaintLayerText::bend_offset to its end. The glyph height
   * stays the text's Font Size, and nothing ever clips or overlaps. The #fit option is not
   * read in this mode (the curve decides where the text sits).
   */
  MA_PAINT_LAYER_TEXT_BEND_FIT = 0,
  /**
   * The glyphs keep their own shape at the text's Font Size, the advances map onto the curve one
   * to one, and glyphs past the curve's end are dropped. #fit and #padding are not read.
   */
  MA_PAINT_LAYER_TEXT_BEND_CLIP = 1,
  /**
   * The glyphs keep their own shape at the text's Font Size, and glyphs past the curve's end
   * pile up at the end point -- the behavior the 3D text's Text-on-Curve has.
   */
  MA_PAINT_LAYER_TEXT_BEND_CLAMP = 2,
};

/** #MaterialPaintLayerText::space -- where the Text Decal's raster is placed. */
enum eMaterialPaintLayerTextSpace : int8_t {
  /** The square raster is projected through the row's frame (a decal on the surface). */
  MA_PAINT_LAYER_TEXT_SPACE_PROJECTED = 0,
  /** The text is painted into the material's UV canvas, across its UDIM tiles. */
  MA_PAINT_LAYER_TEXT_SPACE_CANVAS = 1,
};

/** The raster side a Text Decal bakes at when #MaterialPaintLayerText::size does not name one. */
enum {
  MA_PAINT_LAYER_TEXT_SIZE_DEFAULT = 2048,
  /** The smallest and largest raster side a Text Decal may bake at. */
  MA_PAINT_LAYER_TEXT_SIZE_MIN = 256,
  /**
   * The sizes on offer are the powers of two from the minimum to this cap, reached by stepping, so
   * the user never types one. A float RGBA raster of this side is 256 MiB and the coverage pass
   * streams it row by row, but the map, its byte copy and the temporary stretch buffer still add
   * up: the steps exist to keep a typo from freezing the session.
   */
  MA_PAINT_LAYER_TEXT_SIZE_MAX = 4096,
};

/**
 * The owned payload of a #MA_PAINT_LAYER_SOURCE_TEXT row: the Text object the content is baked
 * from and the bake options. The object's own formatting (fonts, size, spacing, alignment, text
 * boxes, per-character styles) is the single source of truth -- this payload stores no copy of it.
 * The raster lives in #coverage for an effect and in the Base Color record for a mask item.
 */
struct MaterialPaintLayerText {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerText)

  /**
   * The Text object (type OB_FONT) the content is read from. A user of the object, reported
   * through the row's dependencies; it never needs to be a user of the material.
   */
  struct Object *text_object = nullptr;
  /**
   * The rasterized text as a coverage map (alpha), owned by the effect. Only a Text Decal effect
   * has one: the channels keep the user's values and textures, and this map is the mask of the
   * whole effect. A mask item keeps its coverage in its own Base Color record instead. Reported to
   * the ID walk through the row's dependencies.
   */
  struct Image *coverage = nullptr;
  /**
   * The marker of the Curve Patch effect row (of the same owner) whose control curve the text's
   * baseline follows when #bend_enabled is set; nil -- or a disabled bend -- keeps the text
   * straight. The binding is by row, not by container, so the curve's space (2D raster UV or 3D
   * object space) is read from that row's payload -- a bare container would carry none -- and
   * deleting the row leaves nothing behind: the text just rasterizes straight again. The row is
   * resolved through #BKE_paint_layers_text_decal_bend_row_get, never through the pointer, because
   * the row can be added, removed or re-ordered without touching this field.
   */
  bUUID bend_curve_row = {};
  /**
   * The square side in pixels the text is rasterized at. 0 reads back as the default
   * (#MA_PAINT_LAYER_TEXT_SIZE_DEFAULT). The text is fitted into it with #padding.
   */
  int size = 0;
  /** Padding around the text's bounds as a fraction of the raster side, 0..0.5. */
  float padding = 0.05f;
  /**
   * Where along the curve the text starts, as a fraction of its arc length, 0..0.99: the last
   * sliver is never a start point, so the Fit mode always has a positive span left to lay the
   * text over. The text does not wrap around a cyclic curve; it ends at the curve's end like on
   * an open one.
   */
  float bend_offset = 0.0f;
  /**
   * Perpendicular shift of the baseline off the curve, as a fraction of the raster side:
   * positive lifts the text to the curve's left of the direction it is drawn in, negative
   * drops it to the right. The line offsets of a multi-line text add to it.
   */
  float bend_baseline = 0.0f;
  /** #eMaterialPaintLayerTextFit. */
  int8_t fit = MA_PAINT_LAYER_TEXT_FIT_CONTAIN;
  /** #eMaterialPaintLayerTextBendMode. */
  int8_t bend_mode = MA_PAINT_LAYER_TEXT_BEND_FIT;
  /**
   * Where the raster lives: projected through the decal's frame (#MA_PAINT_LAYER_TEXT_SPACE_PROJECTED)
   * or painted into the material's UV canvas (#MA_PAINT_LAYER_TEXT_SPACE_CANVAS). The canvas mode's
   * curve is in the canvas UV itself, so it matches the Image Editor's composite and may span UDIM
   * tiles; the projected mode keeps the square decal frame.
   */
  int8_t space = MA_PAINT_LAYER_TEXT_SPACE_PROJECTED;
  /**
   * Whether the text bends along the curve of #bend_curve_row. Zero keeps it straight, so the curve
   * and its row stay and only the bend's effect is switched off -- the quick A/B toggle. Zero is
   * also what every file written before the flag existed reads back as.
   */
  int8_t bend_enabled = 0;
  /**
   * Base em height of the text in canvas UV: the Font Size a canvas-space decal is laid at, as a
   * fraction of one UDIM tile (0.1 = 10% of the tile). Read only in
   * #MA_PAINT_LAYER_TEXT_SPACE_CANVAS, where the straight fit scale of the projected raster does
   * not apply. The decal's #font_size multiplies it, so the user-facing Size control scales it.
   */
  float bend_font_size_uv = 0.1f;
  /**
   * The mesh object the bend curve's 3D coordinates are written in. Pinned when the bend is bound
   * (or its curve is edited), so a refresh with no editor context does not have to guess "the first
   * mesh that uses this material": with several slots that guess is arbitrary and the text would
   * jump when the scene is reordered. A user of the object, reported through the row's
   * dependencies. Null in files written before the pin existed; the refresh then falls back to its
   * deterministic scan, and the next bind or edit fills the pin.
   */
  struct Object *bend_painted_object = nullptr;
  /**
   * Size of the text relative to the automatic fit: `1.0` keeps the decal exactly as it fitted
   * before (the ink box filling the square for Projected, the bend's canvas size for Canvas);
   * `0.5` halves it and `2.0` doubles it. Never touches the source Text object.
   */
  float font_size = 1.0f;
  /** Explicit tail padding: the struct holds pointers, so DNA keeps its size 8-byte aligned. */
  char _pad[4] = {};
};

/**
 * #MaterialPaintLayer::kind_subtype of a #MA_PAINT_LAYER_SOURCE_CURVE_PATCH row. Zero is the
 * content effect every file written before this enum reads back as; one is the mask correction.
 */
enum eMaterialPaintLayerCurvePatchKind : int16_t {
  /** The content correction: its maps lay over the row's colour. */
  MA_PAINT_LAYER_CURVE_PATCH_EFFECT = 0,
  /** The mask correction: its one Base Color map is the mask's grey. */
  MA_PAINT_LAYER_CURVE_PATCH_MASK = 1,
};

/** #MaterialPaintLayerCurvePatch::space -- where the effect's control curves live and which
 * editor edits them. One space per EFFECT (the whole container is interpreted in it), not per
 * curve: the two sessions are different tools, and a mixed container would have no single
 * meaning for the bake. */
enum eMaterialPaintLayerCurvePatchSpace {
  /**
   * Object-space 3D curves: the container's curve positions are the owner object's local
   * coordinates, the tool runs in Sculpt Mode in the 3D Viewport, and the stamp is projected
   * onto the mesh through the 3D sampler. The historical behavior and the value every file
   * written before the space existed reads back as.
   */
  MA_CURVE_PATCH_SPACE_3D = 0,
  /**
   * Image UV curves: the container's curve positions are canvas UV coordinates (x/y carry the
   * UV, z is 0), the tool runs in Texture Paint mode in the Image Editor, and the stamp is
   * rasterized directly into the UV space of the row's channel maps -- no mesh projection at
   * all (see `paint_image_curve_patch_raster.cc`).
   *
   * Switching the space carries the stored curves over to the new space through the owner
   * object's UV map (#MaterialPaintLayerCurvePatch::stored_space tracks which space they are
   * in), and invalidates the row's bake.
   */
  MA_CURVE_PATCH_SPACE_2D = 1,
};

/**
 * #MaterialPaintLayerCurvePatch::content_flag: what the payload's stored maps actually are.
 * Zero reads as "full-size maps", the state every file written before cropping existed has.
 */
enum eMaterialPaintLayerCurvePatchContentFlag {
  /**
   * #MaterialPaintLayerCurvePatch::content_rect is valid and every map of the row is cropped to
   * it. The flag is cleared whenever the maps are expanded back to the full canvas.
   */
  MA_CURVE_PATCH_CONTENT_CROPPED = 1 << 0,
};


/** The maximum number of independent content regions one Curve Patch row may store. */
#define MA_CURVE_PATCH_CONTENT_REGION_MAX 8

/**
 * #MaterialPaintLayerCurvePatch::content_layout: how the row's content is laid out inside its
 * channel maps. Zero reads as #MA_CURVE_PATCH_CONTENT_LAYOUT_FULL, the state every file written
 * before the layout existed has; a file with only #MA_CURVE_PATCH_CONTENT_CROPPED reads as
 * #MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE, the stage-A crop.
 */
enum eMaterialPaintLayerContentLayout {
  /** The maps cover the full logical canvas. */
  MA_CURVE_PATCH_CONTENT_LAYOUT_FULL = 0,
  /** One region; each map is the region at 1:1 resolution (the stage-A crop). */
  MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE = 1,
  /** Two or more regions packed into one rectangular atlas per channel. */
  MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS = 2,
};

/**
 * The owned payload of a #MA_PAINT_LAYER_SOURCE_CURVE_PATCH row: the curve container and the
 * brush snapshot assigned to the row (null until a Paint Brush is assigned; the row is added
 * brush-less). 1:1 ownership (see the ownership contract in `paint_layer_dependencies`): on row
 * free the two IDs are released only while the row is their last user, otherwise they are left to
 * whoever else uses them and the pointers are cleared.
 */
struct MaterialPaintLayerCurvePatch {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerCurvePatch)

  /** The owned container of the effect's control curves (#PaintVector). */
  struct PaintVector *vectors = nullptr;
  /** The owned brush snapshot ("`.CP <source brush>`" naming convention); null until a Paint
   * Brush is assigned, since the effect is added brush-less. */
  struct Brush *brush = nullptr;
  /** #eMaterialPaintLayerCurvePatchSpace. Zero-defaulted, so files written before the field
   * existed read back as 3D Space -- exactly what their curves were authored in. */
  int space = MA_CURVE_PATCH_SPACE_3D;
  /** #eMaterialPaintLayerCurvePatchSpace the stored curve coordinates are actually expressed in.
   * It trails #space until the space switch has converted the curves, so a repeated set of the
   * same value never converts twice. */
  int8_t stored_space = MA_CURVE_PATCH_SPACE_3D;
  /* Pads the single-byte field to the 4-byte alignment of the content rectangle below. */
  char _pad[3] = {};
  /**
   * The content rectangle in the UV space of the base UDIM tile (1001): min_u, min_v, max_u, max_v.
   * Valid only while #content_flag has #MA_CURVE_PATCH_CONTENT_CROPPED; ignored otherwise, so a
   * zeroed field reads as the full-size map every older file has.
   */
  float content_rect[4] = {};
  /** #eMaterialPaintLayerCurvePatchContentFlag. */
  int content_flag = 0;
  /**
   * The logical (material) side of the maps when the crop was recorded, used to convert the UV
   * rectangle to pixels. Zero falls back to the material's current map size.
   */
  int content_map_size = 0;
  /** #eMaterialPaintLayerContentLayout. Zero is FULL, so older files read as full-size maps. */
  int content_layout = MA_CURVE_PATCH_CONTENT_LAYOUT_FULL;
  /** Number of valid entries in #content_logical_rect / #content_storage_rect, 0..8. */
  int content_region_num = 0;
  /**
   * The content regions in the UV space of the base tile (1001): min_u, min_v, max_u, max_v per
   * region. The first #content_region_num entries are valid for
   * #MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE and #MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS, and ignored
   * for #MA_CURVE_PATCH_CONTENT_LAYOUT_FULL (a full map covers the whole canvas).
   */
  float content_logical_rect[8][4] = {};
  /**
   * The same regions inside the stored atlas (for SINGLE, inside the map itself): min_u, min_v,
   * max_u, max_v per region.
   */
  float content_storage_rect[8][4] = {};
  /** The stored atlas size in pixels; for SINGLE the size of the one map. */
  int content_atlas_size[2] = {};
  /**
   * The logical (material) side the region rects are measured against. Written with the layout so
   * an ATLAS row keeps its density without borrowing the stage-A #content_map_size. Zero in files
   * written before the layout existed, which then fall back to #content_map_size.
   */
  int content_logical_side = 0;
  /* Pads the layout fields to the 8-byte payload multiple the file format expects. */
  char _pad2[4] = {};
};

/** #MaterialPaintLayer::kind_subtype of a #MA_PAINT_LAYER_SOURCE_ANCHOR_POINT row. */
enum eMaterialPaintLayerAnchorPoint : int16_t {
  /** The inert marker: it publishes the content or mask of the row it sits in. */
  MA_PAINT_LAYER_ANCHOR_POINT_MARKER = 0,
  /** The reader: it lays a slice published by a marker. */
  MA_PAINT_LAYER_ANCHOR_POINT_READER = 1,
};

/** #MaterialPaintLayer::kind_subtype of a #MA_PAINT_LAYER_SOURCE_GENERATOR row. */
enum eMaterialPaintLayerGenerator : int16_t {
  /** A ramp along a line (`linear`) or around a point (`radial`). */
  MA_PAINT_LAYER_GENERATOR_GRADIENT = 1,
  /**
   * Perlin-family noise: an fBm, a multifractal, a hybrid, a ridged multifractal or a hetero-terrain
   * sum over the placement coordinates. The base of procedural dirt.
   */
  MA_PAINT_LAYER_GENERATOR_NOISE = 2,
  /** Voronoi cells: F1, F2, a smooth F1, the distance to an edge, or an n-sphere radius. */
  MA_PAINT_LAYER_GENERATOR_VORONOI = 3,
  /** The two-colour checkerboard, one texel per cell of the placement grid. */
  MA_PAINT_LAYER_GENERATOR_CHECKER = 4,
  /** Stacked bricks with a mortar seam, offset and squashed per row. */
  MA_PAINT_LAYER_GENERATOR_BRICK = 5,
  /** Bands or rings: the stripes a wave profile lays along an axis. */
  MA_PAINT_LAYER_GENERATOR_WAVE = 6,
  /**
   * Random scratches: stretched Voronoi edges, thresholded to a line of a chosen width. A compound
   * generator, built from a shared node group rather than from one texture node.
   */
  MA_PAINT_LAYER_GENERATOR_SCRATCHES = 7,
  /** Woven threads: two directions of stripes crossing with a chosen over/under step. */
  MA_PAINT_LAYER_GENERATOR_WEAVE = 8,
  /**
   * Smart dirt in one row: noise modulated by a second, higher-frequency noise and thresholded, so
   * a grunge layer needs four sliders rather than a sub-stack.
   */
  MA_PAINT_LAYER_GENERATOR_GRUNGE = 9,
  /**
   * A generator the user built as a node group (#MaterialPaintLayer::kind_tree): the group answers
   * `Fac` (the ramp position) for the `Coordinate` the placement chain feeds it, and may answer
   * `Color` where no ramp could express the answer. The parameters beside the placement schema are
   * the group's own inputs, read by the dynamic kind schema.
   */
  MA_PAINT_LAYER_GENERATOR_NODE_GROUP = 10,
  /**
   * Mesh curvature as the pattern: the baked Curvature mesh-map atlas
   * (#MA_MESH_MAP_CURVATURE, the Pointiness bake) read at the placed UV and remapped -- the
   * convex edges, the cavities or both, through a contrast and the row's ramp. The mask a worn
   * edge or a cavity grime needs; what Substance's Curvature generator does over its baked
   * Curvature map.
   */
  MA_PAINT_LAYER_GENERATOR_CURVATURE = 11,
  /**
   * Ambient occlusion as the pattern: the baked AO mesh-map atlas (#MA_MESH_MAP_AO) read at the
   * placed UV, the shading the corners receive, through a balance and a contrast. The mask a
   * grime or an edge darkening needs.
   */
  MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION = 12,
  /**
   * Mesh edges as the pattern: the baked Edge mesh-map atlas (#MA_MESH_MAP_EDGE, the Bevel
   * normal's break) read at the placed UV. The mask an edge highlight or a chip needs, finer
   * along the crease than the Pointiness curvature is.
   */
  MA_PAINT_LAYER_GENERATOR_EDGE = 13,
  /**
   * A stable random grey per object: the baked Object ID atlas (#MA_MESH_MAP_ID_OBJECT) read at
   * the placed UV, its per-object colours averaged to greys that differ from one object to the
   * next. The mask a per-instance variation of wear or tint needs.
   */
  MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM = 14,
  /**
   * The facing angle as the pattern: the baked World Space Normal atlas (#MA_MESH_MAP_NORMAL_WORLD)
   * dotted, at the placed UV, with a chosen direction and fallen off by a width. The mask dust
   * settling upward or snow on the top faces needs.
   */
  MA_PAINT_LAYER_GENERATOR_FACING = 15,
  /**
   * A gradient along an axis of the mesh's position: the placed coordinate's component between
   * two ends, in the Object or the Generated space. The mask dust settling from the top or water
   * staining upward needs, live -- no bake asks for it.
   */
  MA_PAINT_LAYER_GENERATOR_POSITION = 16,
  /**
   * Mesh thickness as the pattern: the baked Thickness mesh-map atlas (#MA_MESH_MAP_THICKNESS,
   * the inward ray's distance) read at the placed UV, through a balance and a contrast. The mask
   * a chip on thin walls or a subsurface-like shading needs.
   */
  MA_PAINT_LAYER_GENERATOR_THICKNESS = 17,
  /**
   * The distance to the UV border as the pattern: the baked UV Border mesh-map atlas
   * (#MA_MESH_MAP_UV_BORDER) read at the placed UV. The row reads the atlas as a border mask by
   * default -- white at the seam, fading inward, the polarity of the reference UV Border Distance
   * generator -- and its Invert reads the raw distance instead. The mask a seam-side grime or a
   * keep-away-from-the-seam paint needs.
   */
  MA_PAINT_LAYER_GENERATOR_UV_BORDER = 18,
  /**
   * Dirt in one row: the baked Ambient Occlusion's occluded side, patched by a thresholded
   * grunge noise and finished by the levels. The compound the cavity grime needs, its two
   * sources the AO bake and the procedural noise.
   */
  MA_PAINT_LAYER_GENERATOR_DIRT = 19,
  /**
   * Edge wear in one row: the baked Curvature's chosen side, broken up by the grunge noise and
   * weighted toward the occluded edges by the baked Ambient Occlusion. The compound a worn edge
   * needs, at the full recipe the Substance one carries.
   */
  MA_PAINT_LAYER_GENERATOR_EDGE_WEAR = 20,
  /**
   * Dust in one row: the baked World Space Normal's facing angle toward a direction, settled by
   * the grunge noise. The compound dust settling upward or snow on the top faces needs.
   */
  MA_PAINT_LAYER_GENERATOR_DUST = 21,
  /**
   * The Magic texture's own psychedelic colour, read as the factor its Fac socket gives -- the
   * mean of the colour -- through the ramp. A single texture node, like the Noise.
   */
  MA_PAINT_LAYER_GENERATOR_MAGIC = 22,
};

/**
 * The parameters every generator but the Gradient reads the same way, in the same slots of its
 * kind's schema: the placement of the pattern in a coordinate space, ahead of the generator's own
 * parameters. The Gradient is older than this schema and keeps its payload; the codes of
 * #eMaterialPaintLayerGradientSpace are what the #space parameter of every generator stores.
 *
 * The values live in #MaterialPaintLayer::system_properties, so a new generator adds no DNA struct.
 */
enum eMaterialPaintLayerGeneratorParam : int {
  /** #eMaterialPaintLayerGradientSpace: the space the placement is defined in. */
  MA_PAINT_LAYER_GENERATOR_PARAM_SPACE = 0,
  /** The scale of the pattern along X. */
  MA_PAINT_LAYER_GENERATOR_PARAM_SCALE = 1,
  /**
   * The scale of the pattern along Y, an absolute value like the X one. While
   * #MA_PAINT_LAYER_GENERATOR_PARAM_SCALE_LOCK is on the pattern reads the X scale here instead.
   */
  MA_PAINT_LAYER_GENERATOR_PARAM_SCALE_Y = 2,
  /** The rotation of the placement around the space's Z axis, in degrees. */
  MA_PAINT_LAYER_GENERATOR_PARAM_ROTATION = 3,
  MA_PAINT_LAYER_GENERATOR_PARAM_OFFSET_X = 4,
  MA_PAINT_LAYER_GENERATOR_PARAM_OFFSET_Y = 5,
  /** The hash offset of the coordinate: the same pattern moved to another place. */
  MA_PAINT_LAYER_GENERATOR_PARAM_SEED = 6,
  /** Lock Scale, as the mapping of a layer has it: on, the Y scale follows the X one. */
  MA_PAINT_LAYER_GENERATOR_PARAM_SCALE_LOCK = 7,
  /** Where a generator's own parameters start in its schema. */
  MA_PAINT_LAYER_GENERATOR_PARAM_PLACEMENT_NUM = 8,
};

/** #MaterialPaintLayerGradient::space: the space the gradient's line is defined in. */
enum eMaterialPaintLayerGradientSpace : int8_t {
  /** The gradient line is in the active UV map; X/Y used, Z ignored. */
  MA_PAINT_LAYER_GRADIENT_SPACE_UV = 0,
  /** The gradient line is in object space, in object units. */
  MA_PAINT_LAYER_GRADIENT_SPACE_OBJECT = 1,
  /** The gradient line is in generated coordinates, normalized to 0..1 by the object bounding box. */
  MA_PAINT_LAYER_GRADIENT_SPACE_GENERATED = 2,
};

/** #MaterialPaintLayerGradient::type: the shape of the gradient's iso-lines. */
enum eMaterialPaintLayerGradientType : int8_t {
  /** `t` grows along the start-to-end line. */
  MA_PAINT_LAYER_GRADIENT_LINEAR = 0,
  /** The start is the centre, `|end - start|` the radius. */
  MA_PAINT_LAYER_GRADIENT_RADIAL = 1,
};

/** How a gradient parameter outside 0..1 is folded back into the ramp. */
enum eMaterialPaintLayerGradientRepeat : int8_t {
  /** Clamp to the nearest end: the gradient fills the whole surface. */
  MA_PAINT_LAYER_GRADIENT_REPEAT_NONE = 0,
  /** `t - floor(t)`: the ramp repeats. */
  MA_PAINT_LAYER_GRADIENT_REPEAT_REPEAT = 1,
  /** Mirror at every whole number: the ramp runs forwards, backwards, forwards... */
  MA_PAINT_LAYER_GRADIENT_REPEAT_REFLECT = 2,
};

/** What decides how the colours of a gradient are spread along its line. */
enum eMaterialPaintLayerGradientDistribution : int8_t {
  /** The midpoint bends the ramp, which is the source of the colours: the easy control for two. */
  MA_PAINT_LAYER_GRADIENT_DISTRIBUTION_MIDPOINT = 0,
  /** The ramp's own stops place the colours; the midpoint is ignored: the control for several. */
  MA_PAINT_LAYER_GRADIENT_DISTRIBUTION_RAMP = 1,
};

/** When the viewports show the handles of a gradient row. */
enum eMaterialPaintLayerGradientGizmoDisplay : int8_t {
  /** Only in the paint modes (Sculpt and Texture Paint) and the Image Editor's Paint mode. */
  MA_PAINT_LAYER_GRADIENT_GIZMO_PAINT_ONLY = 0,
  /** Whenever the row is the active one. */
  MA_PAINT_LAYER_GRADIENT_GIZMO_ALWAYS = 1,
};

/**
 * The payload of a #MA_PAINT_LAYER_SOURCE_GENERATOR / #MA_PAINT_LAYER_GENERATOR_GRADIENT row.
 *
 * The row carries a pointer to this rather than the struct by value: #ColorBand is close to a
 * kilobyte, and every row, correction and mask item would otherwise pay for it. The ramp is the
 * colour source for colour channels. A scalar channel has its own value ramp, stored on its record
 * as a pointer (#MaterialPaintLayerChannel::gradient_ramp): black at 0, white at 1, with as many
 * grey stops as the user adds between them.
 *
 * The line is in #space: the active UV map (X/Y used, Z ignored), object space, or normalized
 * generated coordinates. `start` is the centre of a radial gradient and `|end - start|` its
 * radius. The two points are what the gradient tool writes; no map resolution is involved.
 */
struct MaterialPaintLayerGradient {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerGradient)

  /** The colours a colour channel reads, evaluated at the folded ramp position. */
  struct ColorBand ramp;
  /** Start of the line / centre of a radial gradient, in #space. */
  float start[3] = {0.0f, 0.5f, 0.0f};
  /** End of the line / radius point of a radial gradient, in #space. */
  float end[3] = {1.0f, 0.5f, 0.0f};
  /**
   * Where the ramp's 0.5 lands (0..1); 0.5 is the unbent ramp. Only read in the Midpoint
   * distribution (see #BKE_paint_layers_gradient_midpoint_effective).
   */
  float midpoint = 0.5f;
  /** #eMaterialPaintLayerGradientSpace. */
  int8_t space = MA_PAINT_LAYER_GRADIENT_SPACE_OBJECT;
  /** #eMaterialPaintLayerGradientType. */
  int8_t type = MA_PAINT_LAYER_GRADIENT_LINEAR;
  /** #eMaterialPaintLayerGradientRepeat. */
  int8_t repeat = MA_PAINT_LAYER_GRADIENT_REPEAT_NONE;
  /** Whether the viewports show the row's line as draggable handles (0 or 1). */
  int8_t gizmo_shown = 0;
  /** #eMaterialPaintLayerGradientDistribution. */
  int8_t distribution = MA_PAINT_LAYER_GRADIENT_DISTRIBUTION_MIDPOINT;
  /** #eMaterialPaintLayerGradientGizmoDisplay. */
  int8_t gizmo_display = MA_PAINT_LAYER_GRADIENT_GIZMO_PAINT_ONLY;
  /**
   * #eMaterialPaintChannel whose ramp the handles show and move: a value channel reads its own
   * value ramp, while Base Color, Emission and every colour channel share #ramp. Zero is
   * PAINT_MATERIAL_CHANNEL_BASE_COLOR, which the padding older files carry, so they open on Base
   * Color. Spelled as a number because the channel enum lives in DNA_scene_types.h, which this
   * header cannot include.
   */
  int8_t gizmo_channel = 0;
  char _pad[1] = {};
};

/** #MaterialPaintLayer::kind_subtype of a #MA_PAINT_LAYER_SOURCE_FILTER row. */
enum eMaterialPaintLayerFilter : int16_t {
  MA_PAINT_LAYER_FILTER_INVERT = 1,
  MA_PAINT_LAYER_FILTER_LEVELS = 2,
  MA_PAINT_LAYER_FILTER_HSL = 3,
  /** A map-driven mask coverage operator: matches colours of the element's Base Color map. */
  MA_PAINT_LAYER_FILTER_COLOR_ID = 4,
  /** A map-driven mask coverage operator: matches the island mask of the element's Base Color map. */
  MA_PAINT_LAYER_FILTER_UV_ISLAND = 5,
  MA_PAINT_LAYER_FILTER_BRIGHTNESS_CONTRAST = 6,
  /** Remap the colour's luminance through a ColorBand. */
  MA_PAINT_LAYER_FILTER_COLOR_RAMP = 7,
  /** Quantize the colour to a whole number of steps per channel. */
  MA_PAINT_LAYER_FILTER_POSTERIZE = 8,
  /** A per-channel arithmetic operation against a constant operand. */
  MA_PAINT_LAYER_FILTER_MATH = 9,
  /** Turn each channel into the two states of a comparison against a constant. */
  MA_PAINT_LAYER_FILTER_THRESHOLD = 10,
  /** Keep each channel inside a constant range. */
  MA_PAINT_LAYER_FILTER_CLAMP = 11,
  /** Remap each channel through its own Bézier curve, with black and white levels. */
  MA_PAINT_LAYER_FILTER_CURVES = 12,
  /** Balance the colour through a lift/gamma/gain (or slope/offset/power) triple per channel. */
  MA_PAINT_LAYER_FILTER_COLOR_BALANCE = 13,
  /**
   * Blur the colours below with a box or gaussian kernel. A neighborhood filter: its result reads
   * a neighbourhood of the map, so it exists only as a correction of a row, the effect cache
   * computes it, and the row is baked for the live graph.
   */
  MA_PAINT_LAYER_FILTER_BLUR = 14,
  /** Sharpen the colours below around the details a blur removes (unsharp masking). */
  MA_PAINT_LAYER_FILTER_SHARPEN = 15,
  /** Keep the details below above a blurred copy of them. */
  MA_PAINT_LAYER_FILTER_HIGH_PASS = 16,
  /**
   * Outline the edges below with the Sobel operator's gradient magnitude, per channel. A
   * neighborhood filter like the Blur: only a correction of a row, the effect cache computes it,
   * and the row is baked for the live graph.
   */
  MA_PAINT_LAYER_FILTER_EDGE_DETECT = 17,
  /** Emboss the colours below with a diagonal 3x3 lighting kernel; a flat colour stays as it is. */
  MA_PAINT_LAYER_FILTER_EMBOSS = 18,
  /**
   * Erode or dilate the colours below: the minimum or maximum of a square neighbourhood per
   * channel, by the kernel's radius. A neighborhood filter like the Blur.
   */
  MA_PAINT_LAYER_FILTER_ERODE_DILATE = 19,
  /**
   * Bleed a coloured glow off the row's own light: the content's luminance, choked by the spread,
   * blurred by the width and screened over the colour under the effect's opacity. A neighborhood
   * filter like the Blur.
   */
  MA_PAINT_LAYER_FILTER_GLOW = 20,
  /**
   * Lay a distance ramp from the row's content borders inward: a bevel the source chooses the
   * borders by (the content's alpha or its luminance), the corner type shapes (round or angular)
   * and the smooth blur softens. A neighborhood filter like the Blur.
   */
  MA_PAINT_LAYER_FILTER_BEVEL = 21,
  /**
   * Grade every colour from a source colour to a target one (the input's own average or a picked
   * colour), with an optional per-texel color variation on top. A CPU-computed effect: the source
   * average is a statistic of the whole map.
   */
  MA_PAINT_LAYER_FILTER_COLOR_MATCH = 22,
  /**
   * Scale the colours below by a power of two and raise the result to a gamma: what an exposure
   * control does to an image, per channel, in scene linear.
   */
  MA_PAINT_LAYER_FILTER_EXPOSURE = 23,
  /**
   * Lay a triangular noise of one quantization step under the colour (Deband) or round it to whole
   * levels with the same noise (Dither): a per-texel dither that breaks a band into visible steps.
   */
  MA_PAINT_LAYER_FILTER_DEBAND = 24,
  /**
   * Lay a grain over the colours of a row (gaussian, uniform, speckle or salt and pepper). A
   * CPU-computed effect like #MA_PAINT_LAYER_FILTER_BLUR, though it reads no neighbours: the effect
   * cache computes it and the row is baked for the live graph, since the graph's noise and the CPU
   * hash are different sequences.
   */
  MA_PAINT_LAYER_FILTER_NOISE = 25,
  /**
   * Convert the encoding of a normal map: flip its green between DirectX and OpenGL, rebuild or
   * clear its blue, or move its channels between linear and sRGB. The one filter a Normal channel
   * may carry (#PAINT_LAYER_KIND_NORMAL_SAFE), since it reads the channels as numbers.
   */
  MA_PAINT_LAYER_FILTER_NORMAL_CONVERT = 26,
  /**
   * Mix the colour channels: each output channel is a weighted sum of the input ones plus a
   * constant (a 3x3 matrix and three constants), optionally as a single grey.
   */
  MA_PAINT_LAYER_FILTER_CHANNEL_MIXER = 27,
  /**
   * Move, rotate and scale the UV the row's content is read at (a Transform Mapping): the same
   * `offset + scale * (R * uv)` the row's own mapping applies, laid as an effect over every map
   * the row it hangs on reads. It corrects no colour, so it is a #MA_PAINT_LAYER_SOURCE_FILTER
   * kind of its own (#PAINT_LAYER_KIND_TRANSFORMS_INPUT), not a pointwise correction; its
   * parameters are its kind's schema, in the vocabulary of #MaterialPaintLayerMapping.
   */
  MA_PAINT_LAYER_FILTER_TRANSFORM = 28,
  /**
   * Fold the UV the row's content is read at about a center, per axis (a Mirror): what either
   * side of the center shows, both sides show, and a tangent-space Normal's component along a
   * folded axis flips per texel. The axes and the center are the effect's own schema parameters.
   * A transform effect like #MA_PAINT_LAYER_FILTER_TRANSFORM.
   */
  MA_PAINT_LAYER_FILTER_MIRROR = 29,
  /**
   * Remap each channel through a smoothstep centered on a position (a Histogram Scan): a soft
   * threshold the contrast opens into a ramp, the one that grows and shrinks a mask by eating the
   * dark side away. Per channel, like #MA_PAINT_LAYER_FILTER_THRESHOLD.
   */
  MA_PAINT_LAYER_FILTER_HISTOGRAM_SCAN = 30,
  /**
   * Shift each channel by a position and wrap the overrange back through zero (a Histogram
   * Shift): the whole tonal range rolled by one amount, `fract(x + position)`. Per channel, like
   * #MA_PAINT_LAYER_FILTER_THRESHOLD.
   */
  MA_PAINT_LAYER_FILTER_HISTOGRAM_SHIFT = 31,
  /**
   * Streak the colours below along a fixed angle (a Blur Directional): a line average the radius
   * reaches along, mixed over the colour by its intensity. A neighborhood filter like the Blur,
   * though its kernel is a line rather than a square.
   */
  MA_PAINT_LAYER_FILTER_BLUR_DIRECTIONAL = 32,
  /**
   * Cast a shadow off the row's own shape (a Drop Shadow): the silhouette its alpha — or its
   * luminance, as the Bevel reads — spread, blurred and offset by the angle and the distance,
   * tinted by the colour and laid where the content is not. A CPU-computed effect like the
   * #MA_PAINT_LAYER_FILTER_BEVEL: it reads a neighbourhood and composites a sequence of passes.
   */
  MA_PAINT_LAYER_FILTER_DROP_SHADOW = 33,
  /**
   * Lay a band along the border of the shape below (a Mask Outline): inside it, outside it, or on
   * both sides, the width the band takes and the shape its falloff walks. A neighborhood filter
   * like the #MA_PAINT_LAYER_FILTER_BEVEL, of which it is the edge band rather than the ramp. On
   * a content row the result is a ring layer of its own (the alpha or luminance names the shape,
   * the color tints the ring); on a mask it is a grey band.
   */
  MA_PAINT_LAYER_FILTER_MASK_OUTLINE = 34,
  /**
   * Fill what a continuous border encloses (a Fill Area): the regions the border of the content
   * — its alpha, or the dark side of its paint — closes off take the colour the border carries,
   * diffused inward by the iterations, or the solid colour the mode names. A whole-map effect
   * like the #MA_PAINT_LAYER_FILTER_BEVEL: the flood and the diffusion are whole-map passes, and
   * the largest-region classification and the debug ramp stay on the CPU.
   */
  MA_PAINT_LAYER_FILTER_FILL_AREA = 35,
  /**
   * Convert the Height the row lays into a tangent-space normal (a Height To Normal): the Sobel
   * gradients of the height, scaled by the intensity (or by the physical scale the world units
   * name) and encoded as the normal the channel the effect hangs on lays. A cross-channel effect:
   * it reads the row's Height and lays into its own channel, the one Normal filter besides the
   * #MA_PAINT_LAYER_FILTER_NORMAL_CONVERT (#PAINT_LAYER_KIND_NORMAL_SAFE).
   */
  MA_PAINT_LAYER_FILTER_HEIGHT_TO_NORMAL = 36,
  /**
   * Extract a range of the grey below between a minimum and a maximum (a Smoothstep): the Hermite
   * interpolation between the two edges, the smoother sibling of the Histogram Scan. Per channel,
   * like #MA_PAINT_LAYER_FILTER_THRESHOLD.
   */
  MA_PAINT_LAYER_FILTER_SMOOTHSTEP = 37,
  /**
   * Scale the contrast of the channels below about their middle and shift them (a Contrast
   * Luminosity): the two sliders a brightness and contrast control carries, per channel.
   */
  MA_PAINT_LAYER_FILTER_CONTRAST_LUMINOSITY = 38,
  /**
   * Invert, offset or multiply the height below (a Height Adjust): the three sliders the height
   * offset carries, the offset applied before the multiply, per the filter's own order.
   */
  MA_PAINT_LAYER_FILTER_HEIGHT_ADJUST = 39,
  /**
   * Quantize the content below into blocks of one colour (a Pixelate): the map cut into a grid of
   * the pixel amount's size, every block taking the average of what it covers. A neighborhood
   * filter like the Blur, though its kernel reads each block once.
   */
  MA_PAINT_LAYER_FILTER_PIXELATE = 40,
  /**
   * Adjust the hue, saturation and lightness below in the mode the filter names (an HSL
   * Perspective): the Regular mode shifts the internal value channel, the Perceptive one lifts
   * the colour toward white or black so what it looks like moves, not what it is stored as.
   */
  MA_PAINT_LAYER_FILTER_HSL_PERSPECTIVE = 41,
  /**
   * Smooth the jagged edges below with a single-pass FXAA (an FXAA anti-aliasing): the
   * luminance-driven edge blend the algorithm is, the jag of a hard outline walked along its own
   * direction. A neighborhood filter like the Edge Detect.
   */
  MA_PAINT_LAYER_FILTER_FXAA = 42,
  /**
   * Smear the content below along the slope of a source (a Blur Slope): the samples the quality
   * names walk the gradient of the noise, the blending mode saying what the walk accumulates.
   * A neighborhood filter like the Blur, driven by a slope. The Warp is left out for now: its
   * resample waits for the input-socket mechanism the custom-noise slot needs.
   */
  MA_PAINT_LAYER_FILTER_BLUR_SLOPE = 43,
  /**
   * Extract one channel of an assigned image (a Channel Split) and lay it as a grey in every
   * channel the effect works in: an ORM map dropped on the slot feeds Roughness from its green, AO
   * from its red and Metallic from its blue, one effect each. A CPU-computed effect like the
   * #MA_PAINT_LAYER_FILTER_BEVEL: the resample of a map of its own is the effect cache's to
   * compute. On a content row the channels the row carries are the targets; as a mask item the
   * extracted channel is the coverage.
   */
  MA_PAINT_LAYER_FILTER_CHANNEL_SPLIT = 44,
  /**
   * Turn the normal map of the layer the element references (an Anchor Point), or of the row's own
   * Normal content, into a black-and-white mask (a Normal to Mask): the tangent normal is read as
   * numbers, rebuilt into one of the field shapes the mode chooses (a Height the gradients
   * integrate, an Edge ridge the Sobel magnitude of the normal lays, a Slope the blue channel
   * ramps), and the threshold cuts it into the grey. A CPU-computed effect like the Blur: as a
   * MASK ITEM the element is an Anchor Point reader itself, the mask effect cache computes its
   * grey from the referenced slice and the row is baked for the live graph; as a correction it
   * lays the grey into every enabled channel but the Normal, whose encoding it consumes and never
   * writes.
   */
  MA_PAINT_LAYER_FILTER_NORMAL_TO_MASK = 45,
  /**
   * A filter the user built as a node group (#MaterialPaintLayer::kind_tree): the group answers
   * `Result` for the `Input` the channel content (or the mask grey, as a mask item) feeds it, and
   * every other input but `UV` and `Mask` is a parameter of the row's dynamic kind schema. A
   * per-texel effect like the pointwise filters: the shader-bake computes it, the effect cache
   * holds it, and its reach is Pointwise by construction (a graph of per-pixel node functions),
   * WholeMap when the group reaches for a neighborhood node (Bevel, Ambient Occlusion).
   */
  MA_PAINT_LAYER_FILTER_NODE_GROUP = 46,
  /**
   * A chain of existing effects the user saved as one reusable definition (a Smart Filter, a
   * material holding effect rows), read through #MaterialPaintLayer::material. The row stands for
   * the chain: the composite unfolds the definition's effect rows in order, each carrying the
   * instance's exposed parameter values, so every consumer -- the bake, the graph, the GPU pass
   * plans -- sees the ordinary corrections it already accelerates. As a mask item the definition's
   * mask filters unfold over the mask grey the same way.
   */
  MA_PAINT_LAYER_FILTER_CHAIN = 47,
};

/** #MaterialPaintLayerColorBalance::method */
enum eMaterialPaintLayerColorBalanceMethod : int16_t {
  MA_PAINT_LAYER_COLOR_BALANCE_LGG = 0,
  MA_PAINT_LAYER_COLOR_BALANCE_ASC_CDL = 1,
};

/**
 * #MaterialPaintLayer::mesh_map_type, and the key of #MaterialMeshMapSlot: which geometry map of
 * the owning object a #MA_PAINT_LAYER_SOURCE_MESH_MAP row reads from the material's shared atlas.
 * The reserved value keeps room for later maps without renumbering.
 */
enum eMaterialMeshMapType : int8_t {
  MA_MESH_MAP_AO = 0,
  MA_MESH_MAP_CURVATURE = 1,
  MA_MESH_MAP_NORMAL_WORLD = 2,
  MA_MESH_MAP_NORMAL_OBJECT = 3,
  MA_MESH_MAP_ID_OBJECT = 4,
  MA_MESH_MAP_ID_MATERIAL = 5,
  MA_MESH_MAP_EDGE = 6,
  /** The averaged interior ray distance, baked on the CPU with a BVH over the sources. */
  MA_MESH_MAP_THICKNESS = 7,
  /** The world-space position, optionally normalized by the object's bounds. */
  MA_MESH_MAP_POSITION = 8,
  /** Tangent-space normal, built on the tangent frame of the mesh's active UV map. */
  MA_MESH_MAP_NORMAL_TANGENT = 9,
  /** The average unoccluded direction per texel, in world space; CPU hemisphere rays. */
  MA_MESH_MAP_BENT_NORMAL = 10,
  /** An RGB composed of up to three scalar atlases, chosen on the slot; CPU composition. */
  MA_MESH_MAP_PACKING = 11,
  /**
   * The distance in the stack's UV from a texel to the border of its own island: zero at the
   * seam, growing inward, normalized by half the atlas width so a full-tile island spans 0..1.
   * A CPU bake over the atlas grid, no render asks for it.
   */
  MA_MESH_MAP_UV_BORDER = 12,
  MA_MESH_MAP_TYPE_NUM = 13,
};

/** A Packing slot channel reads no source (#MaterialMeshMapSlot::packing_sources). */
static constexpr int8_t MA_MESH_MAP_PACKING_NONE = -1;

/** #MaterialMeshMapSettings::margin_type: how the bake expands into the uncovered texels. */
enum eMaterialMeshMapMarginType : int8_t {
  /** Sample the neighboring UV faces across seams (the v1 behavior). */
  MA_MESH_MAP_MARGIN_ADJACENT_FACES = 0,
  /** Extend the covered texels outward into the background. */
  MA_MESH_MAP_MARGIN_EXTEND = 1,
};

#ifdef __cplusplus
/* The values are passed straight to #RE_bake_margin as #eBakeMarginType (DNA_scene_types.h), which
 * this header deliberately does not include -- the numbers are pinned here and the cross-check
 * against #eBakeMarginType lives in `BKE_mesh_maps_types.hh`, which includes both. */
static_assert(int(MA_MESH_MAP_MARGIN_ADJACENT_FACES) == 0 &&
                  int(MA_MESH_MAP_MARGIN_EXTEND) == 1,
              "eMaterialMeshMapMarginType must keep matching eBakeMarginType");
#endif

/** #MaterialMeshMapSettings::position_normalization: what the Position map's texels store. */
enum eMaterialMeshMapPositionNormalization : int8_t {
  /** The raw world-space position, signed and unbounded. Also the way to share one range across
   * several objects: the box and sphere below fit each object separately. */
  MA_MESH_MAP_POSITION_RAW = 0,
  /** The low-poly mesh's world bounding box remapped to [0, 1] per axis. The box is computed per
   * object, so two objects sharing the material's atlas get different ranges. */
  MA_MESH_MAP_POSITION_BOX = 1,
  /** The low-poly mesh's world bounding sphere remapped to [0, 1]. The sphere is computed per
   * object, so two objects sharing the material's atlas get different ranges. */
  MA_MESH_MAP_POSITION_SPHERE = 2,
};

/** #MaterialMeshMapSettings::curvature_method: where the Curvature map's values come from. */
enum eMaterialMeshMapCurvatureMethod : int8_t {
  /** The mesh's Pointiness through Cycles; depends on the low-poly's density. */
  MA_MESH_MAP_CURVATURE_POINTINESS = 0,
  /** A divergence filter over the baked Tangent Normal atlas; density independent, and it
   * requires that atlas baked first. */
  MA_MESH_MAP_CURVATURE_NORMAL_FILTER = 1,
};

/** #MaterialPaintLayerIdColor::flag */
enum eMaterialPaintLayerIdColorFlag : int8_t {
  /** The colour takes part in the Color ID match; a disabled one is skipped. */
  MA_PAINT_LAYER_ID_COLOR_ENABLED = 1 << 0,
  /** The per-colour controls are unfolded in the UI. */
  MA_PAINT_LAYER_ID_COLOR_EXPANDED = 1 << 1,
};
ENUM_OPERATORS(eMaterialPaintLayerIdColorFlag)

/**
 * One colour a Color ID mask item matches, kept in #MaterialPaintLayer::id_colors.
 *
 * The colour is stored in the ID Map's raw data space, the same values the picker reads, so the
 * CPU composite, the generated graph and the picker compare the map's texels without a conversion
 * that could drift between them.
 */
struct MaterialPaintLayerIdColor {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerIdColor)

  struct MaterialPaintLayerIdColor *next = nullptr, *prev = nullptr;
  /** The matched colour, in the map's raw data space. */
  float color[3] = {};
  /** The colour's own tolerance in Advanced mode; the shared kind parameter in Simple mode. */
  float tolerance = 0.5f;
  /** #eMaterialPaintLayerIdColorFlag. */
  int8_t flag = MA_PAINT_LAYER_ID_COLOR_ENABLED;
  /* Pads the struct to a multiple of the pointer size, as every DNA struct must. */
  char _pad[7] = {};
};

/** #MaterialPaintLayerChannel::state */
enum eMaterialPaintLayerChannelState : int8_t {
  /** No map: the channel keeps its record but carries no coverage. */
  MA_PAINT_LAYER_CHANNEL_ABSENT = 0,
  /** A map feeds the channel and its coverage is live. */
  MA_PAINT_LAYER_CHANNEL_ENABLED = 1,
  /** The map is kept but switched off. */
  MA_PAINT_LAYER_CHANNEL_DISABLED = 2,
};

/** #MaterialPaintLayerChannel::flag */
enum eMaterialPaintLayerChannelFlag : int8_t {
  /**
   * The record's coverage is read as `1 - C`. Only a mask correction's Base Color record honours
   * it: there the map (or the flat grey) is a coverage, and a black-and-white map is as often
   * painted the wrong way round as not. Taken from the padding, so older files read as off.
   */
  MA_PAINT_LAYER_CHANNEL_INVERT = 1 << 0,
  /**
   * A Normal record's map is a DirectX tangent-space normal map (green points down). Off reads the
   * map as OpenGL, the convention of the shader's Normal Map node. Part of the graph's structure:
   * the generator adds a node flipping the green channel. Taken from the padding, so older files
   * read as OpenGL.
   */
  MA_PAINT_LAYER_CHANNEL_NORMAL_DIRECTX = 1 << 1,
};

/**
 * #MaterialPaintLayerChannel::map_encoding: what the record's map stores, which the stack reads as
 * the channel's value instead of as it lies. Only the map is affected: the record's flat value and
 * every correction, mask, filter and brush of the row stay in the channel's own scale, and while
 * the record has no map the encoding is inert. The read-time conversion happens where the map's
 * texels enter the stack (the same place a DirectX normal's green is flipped), so every reader --
 * the CPU composite, the generated graph and the GPU preview -- sees channel values. Zero reads as
 * the encoding every older file had.
 */
enum eMaterialPaintLayerMapEncoding : int8_t {
  /** The map stores the channel's own value; the default, and what any record reads. */
  MA_PAINT_LAYER_MAP_ENCODING_CHANNEL = 0,
  /** A Roughness record's map is glossiness: the channel reads `roughness = 1 - rgb`. */
  MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS = 1,
  /**
   * A Roughness record's map carries glossiness in its alpha (the spec-gloss packing): the channel
   * reads `roughness = 1 - a` and the map's alpha is data, not coverage.
   */
  MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA = 2,
  /**
   * A Specular record's map is the specular colour (the F0): the channel reads
   * `level = clamp(luma(rgb) / 0.08, 0, 1)`.
   */
  MA_PAINT_LAYER_MAP_ENCODING_F0 = 3,
  /**
   * A Specular record's map is the specular colour in RGB with glossiness in its alpha (the
   * spec-gloss packing): the channel reads the F0 level as #MA_PAINT_LAYER_MAP_ENCODING_F0 does,
   * and the map's alpha is data, not coverage.
   */
  MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA = 4,
};

/**
 * One channel of a #MaterialPaintLayer. A layer owns a `channels` array with one entry per channel
 * it takes part in; #channel names which #eMaterialPaintChannel the record stands for.
 */
struct MaterialPaintLayerChannel {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerChannel)

  /** #eMaterialPaintChannel. */
  int8_t channel = 0;
  /** #eMaterialPaintLayerChannelState. */
  int8_t state = MA_PAINT_LAYER_CHANNEL_ABSENT;
  /** #eMaterialPaintLayerChannelFlag. */
  int8_t flag = 0;
  /** #eMaterialPaintLayerMapEncoding. Taken from the padding, so older files read as #CHANNEL. */
  int8_t map_encoding = MA_PAINT_LAYER_MAP_ENCODING_CHANNEL;
  char _pad[4] = {};
  /** The channel's map, or null when it has none. */
  struct Image *image = nullptr;
  /** Constant value used while the channel carries no map. */
  float value[4] = {};
  /**
   * The value ramp of a scalar channel of a Gradient generator: one grey stop per value along the
   * gradient, red/green/blue equal and in 0..1. Null for a colour channel, a Normal, and every row
   * that is not a generator. Kept off the record itself because #ColorBand is close to a kilobyte
   * and only a generator's scalar channels ever need one.
   */
  struct ColorBand *gradient_ramp = nullptr;
};

/**
 * #MaterialPaintLayerChannelSettings::height_flag. Zeroed fields read as the behaviour every file
 * written before the height model had, so a flag is opt-in and old files need no versioning.
 */
enum eMaterialPaintLayerHeightFlag : int8_t {
  /**
   * The row lays nothing in #PAINT_MATERIAL_CHANNEL_HEIGHT: its Height record (a map or a flat
   * value) is kept and shown, but the height it carries stops contributing to the stack, the way
   * Ucupaint's `write_height = False` keeps a layer's height out of the displacement. The row's
   * other channels are untouched.
   *
   * Known limitation: any Height mode or a Compare record takes the material off the GPU preview
   * and onto the CPU composite (see #BKE_paint_layers_gpu_unsupported_reason), so a row that sets
   * one paints slower until the mode is cleared.
   */
  MA_PAINT_LAYER_CHANNEL_HEIGHT_WRITE_SKIP = 1 << 0,
};

/**
 * The overrides of one (row, channel) pair, kept in #MaterialPaintLayer::channel_settings.
 *
 * A fixed array on the row rather than a field of the sparse #MaterialPaintLayerChannel record: the
 * value exists for every pair, record or not, which gives it one stable RNA path that survives a
 * record being created, and works for a folder that holds no records.
 */
struct MaterialPaintLayerChannelSettings {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerChannelSettings)

  /**
   * A per-channel #eMaterialPaintLayerBlend override, -1 to inherit the row's own blend. The Normal
   * channel reads it as the combine (#MA_PAINT_LAYER_BLEND_NORMAL_COMBINE) when it inherits and
   * accepts #MA_PAINT_LAYER_BLEND_NORMAL_REPLACE alone.
   */
  int8_t blend = -1;
  char _pad[3] = {};
  /** Multiplied by the row's opacity; 1.0 when the channel has no override. */
  float opacity = 1.0f;
  /**
   * A per-Height-channel #eMaterialPaintLayerHeightBlend override. Zero inherits the channel's
   * ordinary blend (#blend), which is what files written before the height modes and rows that take
   * no part in Height read as; only #PAINT_MATERIAL_CHANNEL_HEIGHT honours it.
   */
  int8_t height_blend = MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT;
  /** #eMaterialPaintLayerHeightFlag. Zero reads as the behaviour every older file had. */
  int8_t height_flag = 0;
  /** Keeps #height_scale_delta on its float boundary. */
  char _pad_height[2] = {};
  /**
   * The Height record's own scale, stored as the distance from one: the scale is `1 + delta`, so
   * zero (what a file written before the field carries) reads as one and no versioning is needed.
   * Applied to the distance from the neutral level; only #PAINT_MATERIAL_CHANNEL_HEIGHT honours it.
   */
  float height_scale_delta = 0.0f;
};

/** #MaterialPaintLayerMapping::space */
enum eMaterialPaintLayerMappingSpace : int16_t {
  /** The row's maps are read at the object's active UVs. */
  MA_PAINT_LAYER_MAPPING_SPACE_UV = 0,
  /** A planar frame: the map is projected along the frame's local axis. */
  MA_PAINT_LAYER_MAPPING_SPACE_PLANAR = 1,
  /** Six-sided box projection, one map copy per face, blended across the edges. */
  MA_PAINT_LAYER_MAPPING_SPACE_BOX = 2,
  /** Three-sided projection blended by the surface normal. */
  MA_PAINT_LAYER_MAPPING_SPACE_TRIPLANAR = 3,
  /** A single image laid out as a cube cross; one atlas cell per face. */
  MA_PAINT_LAYER_MAPPING_SPACE_CUBE = 4,
  /** Cylindrical projection around the frame's local axis. */
  MA_PAINT_LAYER_MAPPING_SPACE_CYLINDER = 5,
  /** Spherical projection around the frame's local origin. */
  MA_PAINT_LAYER_MAPPING_SPACE_SPHERE = 6,
  /**
   * A planar frame laid over the surface: the map coordinate follows the mesh (an unfolded patch of
   * triangles around the frame's center) instead of the straight projection, so the content crosses
   * UV seams and cube edges. Lives in the painted object's space; the controller is ignored.
   */
  MA_PAINT_LAYER_MAPPING_SPACE_DECAL = 7,
  /** Sentinel: the number of spaces, never stored. */
  MA_PAINT_LAYER_MAPPING_SPACE_NUM = 8,
};

/** #MaterialPaintLayerProjection::axis: the projection axis of Planar and Cylinder. */
enum eMaterialPaintLayerProjectionAxis : int8_t {
  MA_PAINT_LAYER_PROJECTION_AXIS_X = 0,
  MA_PAINT_LAYER_PROJECTION_AXIS_Y = 1,
  MA_PAINT_LAYER_PROJECTION_AXIS_Z = 2,
};

/** #MaterialPaintLayerProjection::cube_layout: how the six faces sit in the atlas. */
enum eMaterialPaintLayerProjectionCubeLayout : int8_t {
  /** Horizontal cross in a 4x3 atlas: +Y above, -Y below, -X +Z +X -Z across the middle. */
  MA_PAINT_LAYER_PROJECTION_CUBE_CROSS_4X3 = 0,
  /** Sentinel: the number of layouts, never stored. */
  MA_PAINT_LAYER_PROJECTION_CUBE_LAYOUT_NUM = 1,
};

/** #MaterialPaintLayerProjection::flag */
enum eMaterialPaintLayerProjectionFlag : int16_t {
  /** Hide the projection outside its frame; without it the map repeats over the whole surface. */
  MA_PAINT_LAYER_PROJECTION_CLIP = 1 << 0,
  /** Limit the projection to a slab along the axis, of the frame's full size on that axis. */
  MA_PAINT_LAYER_PROJECTION_DEPTH = 1 << 1,
  /** Scale the frame's two footprint axes to the row's source image aspect, so the map is not
   * stretched by a non-square image. */
  MA_PAINT_LAYER_PROJECTION_FIT_ASPECT = 1 << 2,
  /** Fade the projection out on faces that turn away from the axis: hides the mirrored copy on
   * the far side and the stretched sweep over faces parallel to the axis. */
  MA_PAINT_LAYER_PROJECTION_FACING = 1 << 3,
  /**
   * Flip which side of the surface the facing weight keeps: its peak lands on the faces whose
   * normal looks away from the frame's +Z axis instead of on the ones that look toward it.
   * Stored so that a zero -- a new frame, and every file written before the bit -- reads back
   * as the convention where the weight peaks on faces looking toward +Z.
   */
  MA_PAINT_LAYER_PROJECTION_FACING_INVERT = 1 << 4,
  /**
   * Keep the controller on the painted surface with a Shrinkwrap constraint. The constraint lives
   * on the controller object and is added or removed by the editor, never by the payload setters;
   * zero -- a new frame and every earlier file -- means the controller stays where the user puts
   * it.
   */
  MA_PAINT_LAYER_PROJECTION_SNAP = 1 << 5,
  /**
   * Read the frame's extents as one and take the scale from the controller's own transform. The
   * inline size stays stored, so turning the bit off brings the user's extents back; zero -- a new
   * frame and every earlier file -- keeps the inline size.
   */
  MA_PAINT_LAYER_PROJECTION_SIZE_FROM_CONTROLLER = 1 << 6,
  /**
   * Edit the frame's two footprint extents (X and Y) together: the axis the user changes leads and
   * the other takes the same value, the way the mapping's Lock Scale works. Zero -- a new frame and
   * every earlier file -- keeps the axes independent.
   */
  MA_PAINT_LAYER_PROJECTION_SIZE_LOCK = 1 << 7,
};

/**
 * The frame and the parameters of a projected row, allocated only while #MaterialPaintLayerMapping::
 * space is not #MA_PAINT_LAYER_MAPPING_SPACE_UV.
 *
 * The frame lives in the space of #MaterialPaintLayer::projection_object when one is set, else in
 * the painted object's own object space; the inline center/normal+roll/size are then applied inside
 * that space. A projection object (usually an Empty) therefore moves, turns and scales the whole
 * projection through its own transform, while the inline values give the frame its extents.
 *
 * The orientation is stored as a unit `normal` (the projection direction) and a `roll` (rotation
 * around that direction in radians), not as Euler angles.
 */
struct MaterialPaintLayerProjection {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerProjection)

  /** Frame centre in the controller's space. */
  float center[3] = {};
  /** Full extents of the frame; zero reads back as one. */
  float size[3] = {1.0f, 1.0f, 1.0f};
  /** Projection direction: local +Z of the frame, unit. Zero reads as (0,0,1). */
  float normal[3] = {0.0f, 0.0f, 1.0f};
  /** Rotation around #normal in radians; kept in (-pi, pi]. */
  float roll = 0.0f;
  /** Face blend: 0 gives hard faces, 1 the softest normal blend (Triplanar; Box stays hard). */
  float blend = 0.0f;
  /** #eMaterialPaintLayerProjectionAxis. */
  int8_t axis = MA_PAINT_LAYER_PROJECTION_AXIS_Z;
  /** #eMaterialPaintLayerProjectionCubeLayout. */
  int8_t cube_layout = MA_PAINT_LAYER_PROJECTION_CUBE_CROSS_4X3;
  /** #eMaterialPaintLayerProjectionFlag. */
  int16_t flag = MA_PAINT_LAYER_PROJECTION_CLIP | MA_PAINT_LAYER_PROJECTION_DEPTH |
                 MA_PAINT_LAYER_PROJECTION_FIT_ASPECT | MA_PAINT_LAYER_PROJECTION_FACING |
                 MA_PAINT_LAYER_PROJECTION_SIZE_LOCK;
  /**
   * Facing limit in degrees: the facing weight is full this far below the limit and reaches zero
   * at the limit itself, measured from the axis direction. Kept in `(0, 180]`; a value
   * outside it reads back as #PAINT_LAYER_PROJECTION_ANGLE_DEFAULT.
   */
  float angle = 80.0f;
};

/** #MaterialPaintLayerMapping::flag */
enum eMaterialPaintLayerMappingFlag : int16_t {
  /**
   * Formerly "mapping enabled". Files written before the inverted flag store it in bit 0, so that
   * bit is left unused: a row saved with its mapping on keeps its settings, while the flag below
   * decides whether it is off now. Kept out of the way rather than reused, so an old file's set bit
   * cannot turn the new meaning on.
   */
  MA_PAINT_LAYER_MAPPING_ENABLED_DEPRECATED = 1 << 0, /* DNA_DEPRECATED */
  /**
   * The row's mapping is switched off. Stored inverted, like #MA_PAINT_LAYER_MAPPING_SCALE_UNLOCKED:
   * zeroed rows -- every new one, and every row read from a file before this flag existed -- come
   * out enabled, so a Fill shows its Mapping panel and gizmo before the first texture is slotted;
   * a row with nothing to map keeps it inert.
   */
  MA_PAINT_LAYER_MAPPING_DISABLED = 1 << 2,
  /**
   * The scale axes move independently. Stored inverted so that zeroed (new) rows start with the
   * axes locked together: editing one sets the other to the same value.
   */
  MA_PAINT_LAYER_MAPPING_SCALE_UNLOCKED = 1 << 1,
  /**
   * Mirror along U: the row's maps are read through the fold
   * `u' = |u - mirror_center.x| + mirror_center.x` before the transform, so what either side of
   * the center shows, both sides show. The fold belongs to the Mirror effect row alone: bits a
   * file written earlier parks on any other row read as off. The per-texel sign of
   * `u - mirror_center.x` also flips the U component of a tangent-space Normal, the way a negative
   * scale does.
   */
  MA_PAINT_LAYER_MAPPING_MIRROR_U = 1 << 3,
  /** Mirror along V: the fold and the Normal flip of #MA_PAINT_LAYER_MAPPING_MIRROR_U, on V. */
  MA_PAINT_LAYER_MAPPING_MIRROR_V = 1 << 4,
  /**
   * The Mirror fold is switched on. The axes above and the center are only read while this is set
   * on the Mirror effect row, so switching Mirror off keeps what was configured. Zeroed rows start
   * with Mirror off; a set bit on any other row reads as off.
   */
  MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED = 1 << 5,
  /**
   * Mirror U keeps the smaller side instead: the fold is `u' = mirror_center.x - |u - mirror_center.x|`,
   * so the larger side shows what the smaller one does. Read only with #MA_PAINT_LAYER_MAPPING_MIRROR_U;
   * zero (the default) is the original fold, so older files read back as before.
   */
  MA_PAINT_LAYER_MAPPING_MIRROR_U_NEGATIVE = 1 << 6,
  /** The negative fold of #MA_PAINT_LAYER_MAPPING_MIRROR_U_NEGATIVE, on V. */
  MA_PAINT_LAYER_MAPPING_MIRROR_V_NEGATIVE = 1 << 7,
};
ENUM_OPERATORS(eMaterialPaintLayerMappingFlag)

/**
 * #MaterialPaintLayerMapping::wrap: what the row's maps do outside the unit UV square after the
 * mapping. Zero is Repeat, so files written before the option read back as before.
 */
enum eMaterialPaintLayerMappingWrap : int16_t {
  /** Repeat on both axes. */
  MA_PAINT_LAYER_MAPPING_WRAP_REPEAT = 0,
  /** Repeat along U; transparent outside [0, 1] along V. */
  MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_X = 1,
  /** Repeat along V; transparent outside [0, 1] along U. */
  MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_Y = 2,
  /** One copy; transparent outside [0, 1] on both axes. */
  MA_PAINT_LAYER_MAPPING_WRAP_CLIP = 3,
};

/**
 * UV mapping of one paint layer row, stored by value.
 *
 * The enabled flag is stored inverted (#MA_PAINT_LAYER_MAPPING_DISABLED), so a zeroed block -- a
 * new row, or one from a file written before the flag -- reads as enabled. A zero scale axis reads
 * back as one (see `BKE_paint_layers_mapping_scale_normalize`).
 */
struct MaterialPaintLayerMapping {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerMapping)

  /** Translation in UV space. */
  float offset[2] = {};
  /** Scale in UV space; 0 reads back as 1. */
  float scale[2] = {1.0f, 1.0f};
  /** Rotation around Z, in radians. */
  float rotation = 0.0f;
  /** #eMaterialPaintLayerMappingSpace. */
  int16_t space = MA_PAINT_LAYER_MAPPING_SPACE_UV;
  /** #eMaterialPaintLayerMappingFlag. */
  int16_t flag = 0;
  /** #eMaterialPaintLayerMappingWrap. */
  int16_t wrap = MA_PAINT_LAYER_MAPPING_WRAP_REPEAT;
  /* The original padding stays exactly where it was, so an old file's fields keep their offsets;
   * the Mirror center is appended after it. The struct grows 32 -> 40 bytes, still a multiple of 8
   * because it is embedded in #MaterialPaintLayer between pointer members, so later mapping options
   * can be appended without moving the center. */
  char _pad[6] = {};
  /**
   * The UV point the Mirror fold (#MA_PAINT_LAYER_MAPPING_MIRROR_U / _V) reflects around, on every
   * folded axis at once. Read only while a mirror flag is set on the Mirror effect row: a Transform
   * Mapping keeps its pivot in the field instead; (0.5, 0.5) is where a fresh row
   * starts. A future mapping space defines its own center meaning; the flags stay per axis either
   * way.
   */
  float mirror_center[2] = {0.5f, 0.5f};
};

/** #MaterialPaintLayerBake::flag */
enum eMaterialPaintLayerBakeFlag : int8_t {
  /**
   * The #size is the side the user set for the row (#BKE_paint_layers_bake_size_set), not the one a
   * bake happened to land at or the canvas a Gradient follows: the row bakes at this side whatever
   * the canvas does. Zero -- what files written before the field carry -- reads as not set, so the
   * row follows the canvas or its content as before.
   */
  MA_PAINT_LAYER_BAKE_SIZE_EXPLICIT = 1 << 0,
};

/** #MaterialPaintLayerBake::mode */
enum eMaterialPaintLayerBakeMode : int8_t {
  /** Bake only what is heavy and not being edited; everything else is evaluated live. */
  MA_PAINT_LAYER_BAKE_AUTO = 0,
  /**
   * Always bake, and show the row as stale until the bake is current. A Material row shows the
   * render of its source, never a copy of the source's graph.
   */
  MA_PAINT_LAYER_BAKE_ALWAYS = 1,
  /**
   * Never bake; the row is evaluated live. A Material row shows its source's graph through a copy
   * of it, and only what that cannot show (a graph reached through a Group node) is empty here.
   */
  MA_PAINT_LAYER_BAKE_NEVER = 2,
};

/**
 * One object's tile in a tiled bake map: which object it is, where its tile lies and the surface
 * identity it was rendered from. No ID references, so the bake's `foreach_id` is unchanged.
 */
struct MaterialPaintLayerBakeTile {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerBakeTile)

  struct MaterialPaintLayerBakeTile *next = nullptr, *prev = nullptr;
  /** #ID.session_uid of the object the tile was rendered for. */
  uint32_t object_uid = 0;
  /** UDIM tile coordinates: tile number is 1001 + tile[0] + 10 * tile[1]. */
  int tile[2] = {};
  /** #BKE_paint_layers_gradient_surface_identity, low word first. */
  uint32_t hash[2] = {};
  /** Keep the DNA struct a multiple of 8 bytes, as makesdna requires. */
  char _pad[4] = {};
};

/**
 * The baked cache of one description row, or null while nothing is baked.
 *
 * Cache, not truth: the description plus its live maps are what the row *is*, and these maps are a
 * snapshot the generator and the CPU compositor may read instead of evaluating the row's subtree.
 * The #hash is the whole validity test -- there is no separate "valid" flag to save -- and the maps
 * are owned here as ID references (see the layer's `foreach_id`).
 */
struct MaterialPaintLayerBake {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerBake)

  /**
   * One map per #eMaterialPaintChannel index, or null where the channel is not baked. The literal
   * length is #PAINT_MATERIAL_CHANNEL_NUM, which `paint_layers.cc` static_asserts.
   */
  struct Image *images[18 /*PAINT_MATERIAL_CHANNEL_NUM*/] = {};
  /** The baked coverage map, or null. */
  struct Image *coverage = nullptr;
  /** #eMaterialPaintLayerBakeMode. */
  int8_t mode = MA_PAINT_LAYER_BAKE_AUTO;
  /** #eMaterialPaintLayerBakeFlag. */
  int8_t flag = 0;
  /**
   * Of a Material row: the side divided by 16 of the preview its maps were last rendered as while
   * the row was edited (scaled into the row's maps), or zero when they were rendered at the row's
   * own size. A row left behind with a preview is due for the render at its own size, and one still
   * edited is due for another when the material's preview size no longer matches.
   */
  int16_t preview_side16 = 0;
  /** Square side the maps were baked at. */
  int size = 0;
  /** The description hash at the last successful bake, low word first. */
  uint32_t hash[2] = {};
  /**
   * Of a Material row: the content hash of the source material the maps were rendered from, low
   * word first. The row's #hash is structural and cheap to test anywhere; the source is compared
   * against this on the main thread, where the source's node trees may be read.
   */
  uint32_t source_hash[2] = {};
  /**
   * Object/Generated rows only: one record per object the maps carry a UDIM tile for. Empty for a
   * shared (UV) bake or before the first per-object bake.
   *
   * Appended after the fields a file written before the tiled bake already had, so their offsets
   * and the meaning of an old file's bake record stay unchanged.
   */
  ListBaseT<struct MaterialPaintLayerBakeTile> tiles = {nullptr, nullptr};
  /** Object/Generated rows only: how many objects the current maps cover. */
  int object_count = 0;
  /**
   * Of a canvas Material row: the height the maps were baked at, when it is not the #size (a
   * non-square canvas). Zero reads as square -- what a file written before the field carries --
   * and every row but a canvas Material row's bake stays square, so the field stays zero there.
   */
  int16_t size_y = 0;
  /** Keep the DNA struct a multiple of 8 bytes, as makesdna requires. */
  char _pad_b[2] = {};
};

/**
 * The ramp of a kind that reads one (the Color Ramp filter). Kept behind a pointer because a
 * #ColorBand is close to a kilobyte and every row, correction and mask item would otherwise pay
 * for it; the row allocates it only when its kind asks for a ramp.
 */
struct MaterialPaintLayerRamp {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerRamp)

  struct ColorBand band;
};

/**
 * The curves of a kind that reads one (the RGB Curves filter). Kept behind a pointer like the
 * ramp, because a #CurveMapping carries four evaluated tables and every row would otherwise pay
 * for them; the row allocates it only when its kind asks for curves. The tables are runtime data:
 * a copy keeps the ones it carries, a file load has none and rebuilds them.
 */
struct MaterialPaintLayerCurves {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerCurves)

  struct CurveMapping curve_mapping;
};

/**
 * The balance of a kind that reads one (the Color Balance filter). Kept behind a pointer like the
 * ramp and the curves, so a row of another kind pays nothing for it. The two methods fold into one
 * form, `out_i = pow(max(c_i * A_i + B_i, 0), E_i)`, which both the CPU composite and the generated
 * graph read; the values themselves are stored, not the folded form, so switching the method keeps
 * both triples intact.
 */
struct MaterialPaintLayerColorBalance {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerColorBalance)

  /** #eMaterialPaintLayerColorBalanceMethod. */
  int16_t method = MA_PAINT_LAYER_COLOR_BALANCE_LGG;
  /* Pads the struct to a multiple of the pointer size, as every DNA struct must. */
  char _pad[6] = {};
  /**
   * LGG: where the black point rises to; the neutral is zero. Each channel carries its own value,
   * so the picker can tint the shadows alone.
   */
  float lift[3] = {0.0f, 0.0f, 0.0f};
  /** LGG: the midtones' exponent; the neutral is one. */
  float gamma[3] = {1.0f, 1.0f, 1.0f};
  /** LGG: the multiplier the highlights reach; the neutral is one. */
  float gain[3] = {1.0f, 1.0f, 1.0f};
  /** ASC CDL: the multiplier, the gain's counterpart; the neutral is one. */
  float slope[3] = {1.0f, 1.0f, 1.0f};
  /** ASC CDL: the additive term; the neutral is zero. */
  float offset[3] = {0.0f, 0.0f, 0.0f};
  /** ASC CDL: the exponent; the neutral is one. */
  float power[3] = {1.0f, 1.0f, 1.0f};
};

/**
 * The matrix of a kind that reads one (the Channel Mixer filter). Kept behind a pointer like the
 * color balance, so a row of any other kind pays nothing for it. Each output channel is the dot
 * product of its row with the input colour plus its constant, in scene linear; the monochrome
 * switch is a schema parameter of the kind, not stored here. The neutral is the identity matrix
 * with zero constants. The graph and the composite read the folded form
 * (#paint_layer_channel_mixer_fold), never this struct.
 */
struct MaterialPaintLayerChannelMixer {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerChannelMixer)

  /** How much of the input red, green and blue the output red takes. */
  float red_row[3] = {1.0f, 0.0f, 0.0f};
  /** The same for the output green. */
  float green_row[3] = {0.0f, 1.0f, 0.0f};
  /** The same for the output blue. */
  float blue_row[3] = {0.0f, 0.0f, 1.0f};
  /** What each output channel (red, green, blue) rises or falls by. */
  float constants[3] = {0.0f, 0.0f, 0.0f};
};

/**
 * One row of a layered material's stack, the DNA description of what the material is painted with.
 *
 * The list is stored bottom-to-top. Folders nest through #children, which holds the same type.
 */
struct MaterialPaintLayer {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayer)

  struct MaterialPaintLayer *next = nullptr, *prev = nullptr;
  /** Nested layers of a folder (#MA_PAINT_LAYER_SOURCE_STACK); the same type as the parent list. */
  ListBaseT<MaterialPaintLayer> children = {nullptr, nullptr};
  char name[/*MAX_NAME*/ 64] = "";
  /** Stable identity of the row; it survives reordering and copying. */
  bUUID marker = {};
  /** #eMaterialPaintLayerBlend. */
  int8_t blend = MA_PAINT_LAYER_BLEND_MIX;
  /** #eMaterialPaintLayerSource: what the row paints with. */
  int8_t source = MA_PAINT_LAYER_SOURCE_IMAGE;
  /** #eMaterialPaintLayerFlag. */
  int16_t flag = MA_PAINT_LAYER_ENABLED;
  float opacity = 1.0f;
  struct MaterialPaintLayerChannel *channels = nullptr;
  int channels_num = 0;
  /** #eMaterialPaintLayerRole. */
  int8_t role = MA_PAINT_LAYER_ROLE_LAYER;
  /** #eMaterialMeshMapType; read only when #source is #MA_PAINT_LAYER_SOURCE_MESH_MAP. */
  int8_t mesh_map_type = MA_MESH_MAP_AO;
  /**
   * The member of the family #source names (a filter's kind, a generator's kind); 0 for the
   * families that have no members. Together with #source it is the key of the row's kind.
   */
  int16_t kind_subtype = 0;
  /**
   * The coverage items of this row, bottom to top: they lay a factor over the row's own, so the row
   * is partly or wholly hidden. Owned by the row (freed, copied and written with it); every item
   * is a #MA_PAINT_LAYER_ROLE_MASK_ITEM row with no children of its own. The base mask, when there
   * is one, is the first.
   */
  ListBaseT<MaterialPaintLayer> mask_stack = {nullptr, nullptr};
  /**
   * The content corrections of this row, bottom to top: each lays its own maps over the row's
   * colour before the row's blend. Owned by the row like #mask_stack; every item is a
   * #MA_PAINT_LAYER_ROLE_EFFECT row with no children, mask or corrections of its own.
   */
  ListBaseT<MaterialPaintLayer> effects = {nullptr, nullptr};
  /**
   * The colours a Color ID map-coverage operator matches (#MA_PAINT_LAYER_FILTER_COLOR_ID), newest
   * first. Owned by the row (freed, copied and written with it); empty for every other kind. The
   * ordinal is not stored: the list order is the display order.
   */
  ListBaseT<MaterialPaintLayerIdColor> id_colors = {nullptr, nullptr};
  /**
   * UV mapping of this row's own maps. Stored by value, so a flat copy carries it. Zeroes read back
   * as disabled; a zero scale axis reads back as one. General to the row, not a parameter of its
   * kind: a kind that lays a map of its own (a Fill) reads its maps through it, and a transform
   * effect (#MA_PAINT_LAYER_FILTER_TRANSFORM / _MIRROR) keeps its whole parameter set here -- the
   * fold and the transform the row's own content reads go through.
   */
  MaterialPaintLayerMapping mapping = {};
  /**
   * The parameters of the row's kind, defined by the kind's schema rather than by this struct, so a
   * new kind adds no field here. Owned by the row; null while the kind has set none.
   */
  struct IDProperty *system_properties = nullptr;
  /**
   * The ramp a kind with a ramp parameter reads (Color Ramp), or null for every other kind. Owned
   * by the row and copied, freed and written with it.
   */
  struct MaterialPaintLayerRamp *ramp = nullptr;
  /**
   * The curves a kind with a curves parameter reads (RGB Curves), or null for every other kind.
   * Owned by the row and copied, freed and written with it.
   */
  struct MaterialPaintLayerCurves *curves = nullptr;
  /**
   * The balance a kind with a color-balance parameter reads (Color Balance), or null for every
   * other kind. Owned by the row and copied, freed and written with it.
   */
  struct MaterialPaintLayerColorBalance *color_balance = nullptr;
  /**
   * The matrix a kind with a channel-mixer parameter reads (Channel Mixer), or null for every other
   * kind. Owned by the row and copied, freed and written with it.
   */
  struct MaterialPaintLayerChannelMixer *channel_mixer = nullptr;
  /**
   * #eMaterialPaintLayerObjectMaskType: whether the row is limited per object (Mesh) or per UDIM
   * tile of each object (UV Tiles). The per-object choices live on the objects
   * (#Object::paint_layer_masks), so the material never references the objects using it. General to
   * the row: a Layer or a folder can carry it, whatever the kind.
   */
  int8_t object_mask_type = MA_PAINT_LAYER_OBJECT_MASK_MESH;
  /** #eMaterialPaintLayerObjectMaskFlag. */
  int8_t object_mask_flag = 0;
  /** #eMaterialPaintLayerColorTag: the row's display tag, read by the UI only. */
  int8_t color_tag = MA_PAINT_LAYER_COLOR_NONE;
  char _pad_mask_source = 0;
  /**
   * The channels of the source material a mask correction that reads a material takes its grey from,
   * as a mask of #eMaterialPaintChannel bits; 0 reads as Base Color. Stored as a mask so that taking
   * the mean of several channels later needs no new field; the lowest bit is read for now.
   *
   * Wide enough for every channel index, which a 16-bit mask no longer is. The two bytes that used to
   * pad it out are absorbed here, so the row keeps its layout and an old file's zeroed pad reads as
   * the same mask.
   */
  uint32_t mask_source_channels = 0;
  /**
   * Per (row, channel) overrides, indexed by #eMaterialPaintChannel. A fixed array so every pair has
   * a value and an RNA path whether or not the row has a #channels record for it; a folder, which
   * holds no records, uses it too. The literal length is #PAINT_MATERIAL_CHANNEL_NUM, which
   * `paint_layers.cc` static_asserts.
   */
  MaterialPaintLayerChannelSettings channel_settings[18 /*PAINT_MATERIAL_CHANNEL_NUM*/] = {};
  /**
   * The row's baked cache, or null while nothing is baked. Owned by the row (freed, copied and
   * written with it).
   */
  struct MaterialPaintLayerBake *bake = nullptr;
  /**
   * The material a #MA_PAINT_LAYER_SOURCE_MATERIAL row reads, or null for every other source. A
   * user of the material, reported to the ID walk through the row's dependencies; it never names
   * the owner or a material that reads the owner.
   */
  Material *material = nullptr;
  /**
   * The marker of the row whose result this row's maps were last made from ("Use Row Result"), or
   * nil. Only a reference for the update button: a marker that no longer names a row means the
   * source is gone, and nothing else reads it.
   */
  bUUID row_result_source = {};
  /**
   * The marker of the Anchor Point whose slice the row reads, or nil. Only an Anchor Point Reader
   * uses it: the point itself is a row of the same material, and the slice it publishes is decided
   * by the list it sits in (#MaterialPaintLayer::effects for content,
   * #MaterialPaintLayer::mask_stack for the mask).
   */
  bUUID anchor_point_source = {};
  /**
   * The payload of a Gradient row (#MA_PAINT_LAYER_SOURCE_GENERATOR /
   * #MA_PAINT_LAYER_GENERATOR_GRADIENT), or null for every other source and for every other
   * generator: a generator whose parameters come from its kind's schema holds none. Owned by the
   * row (freed, copied and written with it); a pointer rather than a value because the gradient's
   * #ColorBand would otherwise bloat every row in the file.
   */
  struct MaterialPaintLayerGradient *gradient = nullptr;
  /**
   * The owned payload of a #MA_PAINT_LAYER_SOURCE_CURVE_PATCH row, or null for every other source.
   * Owned by the row (freed, copied and written with it); the IDs it holds are registered in
   * `paint_layer_dependencies` and the row's `foreach_id`.
   */
  MaterialPaintLayerCurvePatch *curve_patch = nullptr;
  /**
   * The frame and parameters of a projected row, or null while #MaterialPaintLayerMapping::space is
   * UV. Owned by the row (freed, copied and written with it); a pointer rather than a value because
   * most rows never project. Appended last so the offsets of the older fields do not move.
   */
  struct MaterialPaintLayerProjection *projection = nullptr;
  /**
   * The object whose space the projection frame is placed in (usually an Empty), or null to use the
   * painted object's own object space. A user of the object, reported through the row's
   * dependencies; the material never needs it to be one of its own users.
   */
  struct Object *projection_object = nullptr;
  /**
   * The contrast of a mask item's coverage as an offset from 1 (0 is identity), so a file written
   * before the option reads unchanged. The actual contrast is this plus one: the coverage is
   * reshaped around its half by `clamp((cov - 0.5) * (1 + offset) + 0.5)`. Appended last so the
   * offsets of the older fields do not move.
   */
  float mask_contrast = 0.0f;
  /**
   * The mesh map copy this row reads: the #MaterialMeshMapSlot::uid of the atlas it samples.
   * Zero is the type's primary atlas; a row pointing at a removed copy contributes nothing rather
   * than silently reading another atlas. It reuses the former tail padding, so the offsets of the
   * fields after it do not move and a file written before the field reads a zero uid.
   */
  int32_t mesh_map_slot_uid = 0;
  /**
   * The owned payload of a #MA_PAINT_LAYER_SOURCE_TEXT row, or null for every other source. Owned
   * by the row (freed, copied and written with it); the Text object it names is a user, reported
   * through the row's dependencies. Appended last so the offsets of the older fields do not move.
   */
  MaterialPaintLayerText *text_decal = nullptr;
  /**
   * The image the row's kind reads from its own slot (a Channel Split's source map), or null while
   * nothing is assigned. A user of the image, reported through the row's dependencies; only a kind
   * whose registry entry reads a slot ever looks at it. Appended last so the offsets of the older
   * fields do not move.
   */
  struct Image *effect_image = nullptr;
  /**
   * #eMaterialPaintLayerMaterialScope: what of #MaterialPaintLayer::material a
   * #MA_PAINT_LAYER_SOURCE_MATERIAL row reads. Zero keeps the whole material, so a file written
   * before the field reads unchanged. Appended last so the offsets of the older fields do not
   * move.
   */
  int8_t material_scope = 0;
  /**
   * #eMaterialPaintLayerSourceRefresh: whether the row follows its source by itself, or waits for
   * the Update Now button. Zero keeps the behaviour rows written before the field read.
   */
  int8_t source_refresh = 0;
  /**
   * #eMaterialPaintLayerCanvasMode: how a FULL-scope Material row shows its source -- live at the
   * active UV, or rendered to the row's maps and read like an image. Zero keeps the live behaviour
   * rows written before the field read. Narrowed rows read their maps whatever this says.
   */
  int8_t material_canvas_mode = 0;
  /**
   * #eMaterialPaintLayerCanvasAspect: the width-to-height ratio a canvas Material row's canvas
   * takes. Zero keeps the source's ratio. Only a canvas row reads it.
   */
  int8_t material_canvas_aspect = 0;
  /** Align the marker below to 8 bytes, as makesdna requires. */
  char _pad_canvas[4] = {};
  /**
   * The marker of the source's stack row a #MA_PAINT_LAYER_MATERIAL_SCOPE_ROW source reads, or nil
   * for every other scope. Only rows of the stack resolve -- a folder and a leaf alike; corrections
   * and mask items are not rows of the stack and cannot be a source of their own. A marker that no
   * longer resolves makes the source stale, like a Use Row Result marker: the maps keep showing
   * what they were last made from, and the status line says the source is gone. The marker is not
   * an ID reference and registers no dependency: the row's #material is the one the ID walk reads.
   */
  bUUID material_row_marker = {};
  /**
   * The side a canvas Material row's canvas is made at, or zero to inherit it: the source's own
   * size (the material's #Material::paint_layers_image_size, or the referenced row's maps for a
   * narrowed row). A plain Material row and every non-Material row keep it zero. Takes precedence
   * over the bake's size while it is set.
   */
  int16_t material_canvas_size = 0;
  /**
   * Of a canvas row whose #material_canvas_aspect is CUSTOM: the canvas width. Zero elsewhere.
   */
  int16_t material_canvas_width = 0;
  /**
   * Of a canvas row whose #material_canvas_aspect is CUSTOM: the canvas height. Zero elsewhere.
   */
  int16_t material_canvas_height = 0;
  /** Keep the struct size a multiple of 8 so an array of rows stays aligned. */
  char _pad_source[2] = {};
  /**
   * The node tree the row's kind reads its answer from (a NODE_GROUP source's content group, a
   * NODE_GROUP filter's per-texel function, a NODE_GROUP generator's pattern), or null for every
   * kind that answers from its own schema. Shared by every instance of the definition: copying a
   * row copies the pointer, the tree stays one definition the instances read. Appended last so the
   * offsets of the older fields do not move.
   */
  struct bNodeTree *kind_tree = nullptr;
};

/**
 * One custom colour an object wears in this material's Object ID map
 * (#Material::mesh_map_id_colors). Without a record the map keeps the stable name-hash colour.
 */
struct MaterialMeshMapIdColor {
  DNA_DEFINE_CXX_METHODS(MaterialMeshMapIdColor)

  struct MaterialMeshMapIdColor *next = nullptr, *prev = nullptr;
  /** The object the colour names; a real user (#IDWALK_CB_USER), so deleting the object nulls the
   * pointer and #BKE_mesh_maps_id_colors_prune then drops the record. */
  struct Object *object = nullptr;
  /** The colour, raw RGB in [0, 1] (no color management), the map's own data space. */
  float color[3] = {1.0f, 1.0f, 1.0f};
  char _pad[4] = {};
};

/** #MaterialMeshMapSlot::flag */
enum eMaterialMeshMapSlotFlag : int8_t {
  /** The slot's atlas gets its own resolution instead of #MaterialMeshMapSettings.resolution. */
  MA_MESH_MAP_SLOT_USE_RESOLUTION = 1 << 0,
  /** The slot's bake gets its own sample count instead of #MaterialMeshMapSettings.samples. */
  MA_MESH_MAP_SLOT_USE_SAMPLES = 1 << 1,
  /** The slot's merge gets its own margin instead of #MaterialMeshMapSettings.margin. */
  MA_MESH_MAP_SLOT_USE_MARGIN = 1 << 2,
  /** The slot's render denoises instead of following #MaterialMeshMapSettings.use_denoise. */
  MA_MESH_MAP_SLOT_USE_DENOISE = 1 << 3,
};
ENUM_OPERATORS(eMaterialMeshMapSlotFlag)

/**
 * One shared atlas of a material: a #MaterialMeshMapSlot per #eMaterialMeshMapType, holding the
 * Image the material's MESH_MAP rows read. The pixels are a material resource because one material
 * is one generated shader shared by every object that uses it.
 *
 * A type also carries copies of its primary slot, appended after it and told apart by #uid. The
 * copies own their own atlases, but they are never bake sources: the Packing channels and the
 * Curvature Normal Filter read the primary (uid 0) atlas of the source type alone.
 */
struct MaterialMeshMapSlot {
  DNA_DEFINE_CXX_METHODS(MaterialMeshMapSlot)

  struct MaterialMeshMapSlot *next = nullptr, *prev = nullptr;
  /** #eMaterialMeshMapType. */
  int8_t type = MA_MESH_MAP_AO;
  /** #eMaterialMeshMapSlotFlag. */
  int8_t flag = 0;
  char _pad[6] = {};
  /**
   * The copy's identity: zero is the type's primary atlas, every copy takes the next value of
   * #Material::mesh_map_slot_uid_next. States and MESH_MAP rows key on it, so a removed copy
   * leaves its readers empty instead of silently reading another copy's atlas.
   */
  int32_t uid = 0;
  /** The copy's own name; empty means the type's label. */
  char name[64] = "";
  /** DNA requires #image at an 8-byte boundary; the name ends at a 4-byte one. */
  char _pad2[4] = {};
  /** The shared atlas for this map type, or null while nothing is baked. */
  struct Image *image = nullptr;
  /** Atlas side used when #MA_MESH_MAP_SLOT_USE_RESOLUTION is set. */
  int resolution_override = 0;
  /** Bake samples used when #MA_MESH_MAP_SLOT_USE_SAMPLES is set. */
  int samples_override = 0;
  /** UV margin in pixels used when #MA_MESH_MAP_SLOT_USE_MARGIN is set. */
  float margin_override = 16.0f;
  /** Denoise state used when #MA_MESH_MAP_SLOT_USE_DENOISE is set. */
  int8_t denoise_override = 0;
  /**
   * The Packing map's R, G and B: #eMaterialMeshMapType values of the scalar maps the channel
   * reads (their R is the value), or #MA_MESH_MAP_PACKING_NONE to leave the channel black.
   *
   * A channel's source is the primary (uid 0) atlas of the named scalar type: the bake resolves
   * it through BKE_mesh_maps_slot_find, so the copies of that type are never read as sources,
   * however their own atlases are filled. This holds on a Packing copy too: its own channel
   * choices compose, but each channel still reads the source type's primary atlas.
   *
   * Sits in the slot's old `_pad3[3]`, so the earlier members keep their sizes.
   */
  int8_t packing_sources[3] = {MA_MESH_MAP_AO, MA_MESH_MAP_CURVATURE, MA_MESH_MAP_THICKNESS};
  /**
   * The smoothed copies of a Curvature atlas beside it: L1..L7, each half the side of the previous
   * one (floored at 4 texels), while L0 is #image itself. Only a #MA_MESH_MAP_CURVATURE slot holds
   * them. The user count follows #image: the slot owns one of each, and
   * #BKE_mesh_maps_curvature_levels_clear releases them with it.
   *
   * The seven is a literal because DNA cannot take the C++ constant
   * (#PAINT_LAYERS_CURVATURE_LEVELS_NUM in `paint_layers_kind.hh`): changing the count is a
   * file-format change, with versioning of older files and the `sizeof` pin in `mesh_maps_bake.cc`
   * to update beside it.
   *
   * The record ends on an 8-byte boundary before this array, so no pad is needed here.
   */
  struct Image *curvature_levels[7] = {};
  /**
   * The identity of the atlas the ladder was built from: the atlas' #ID::session_uid and its
   * #ImageRuntime::pixel_version at the time of the build. The levels are derived state: a load
   * gives the atlas a new session uid and an in-place rebake moves the pixel version, so either
   * mismatch rebuilds the ladder from the atlas instead of trusting the sizes. Zero means "not
   * built yet".
   */
  uint64_t curvature_levels_source_uid = 0;
  uint64_t curvature_levels_source_pixel_version = 0;
};

/**
 * Baking and viewport settings shared by every mesh map of a material. v1 stores the bake controls
 * a per-map bake job reads; the file format and encoding of the atlas Image are decided there.
 */
struct MaterialMeshMapSettings {
  DNA_DEFINE_CXX_METHODS(MaterialMeshMapSettings)

  /** Square side the atlas is allocated at when it is first created. */
  int resolution = 2048;
  /** Cycles samples the mesh map bake renders with. */
  int samples = 32;
  /** Whether the mesh map bake asks Cycles for denoising. */
  int8_t use_denoise = 0;
  /** The bake renders at resolution times this, then the commit boxes down into the atlas. */
  int8_t supersampling = 1;
  char _pad[2] = {};
  /** UV margin in pixels applied while merging a per-object bake into the atlas. */
  float margin = 16.0f;
  /** Ambient-occlusion ray distance; zero means "from the object bounds". */
  float ao_distance = 0.0f;
  /** Edge/bevel ray radius in object-space units. */
  float edge_radius = 0.01f;
  /** CPU rays per texel, shared by the Thickness bake and the Bent Normal bake. */
  int8_t cpu_rays = 8;
  /** #eMaterialMeshMapMarginType. */
  int8_t margin_type = MA_MESH_MAP_MARGIN_ADJACENT_FACES;
  /**
   * Whether the AO node traces everything in the bake world instead of only the object being
   * baked: the high-poly pieces of one source then occlude each other.
   */
  int8_t use_global_ao = 0;
  /**
   * Dilate passes after a merge: each pass fills an empty texel from its written neighbors.
   * Zero keeps the plain margin; more passes push the map further into the background against
   * mip-level seams.
   */
  int8_t dilate_iterations = 0;
  /**
   * #eMaterialMeshMapPositionNormalization. The box and sphere fit the low-poly mesh of each
   * object in the material's shared atlas separately; use the raw position when several objects
   * must share one range.
   */
  int8_t position_normalization = MA_MESH_MAP_POSITION_BOX;
  /**
   * Whether the tangent-space normal map is DirectX-style (green points down). Off bakes the
   * OpenGL convention, which is what the shader's Normal Map node and the fork's viewers read.
   */
  int8_t use_directx_normal = 0;
  /* Appended in place of the v1 tail pad, so the earlier members and their pads keep their sizes
   * and order. The two bytes come before the float so it lands on its 4-byte boundary, and the
   * struct still ends at 36 bytes, so the #Material::mesh_map_slot_uid_next below closes it on the
   * pointer boundary (36 + 4 = 40). */
  /** #eMaterialMeshMapCurvatureMethod. */
  int8_t curvature_method = MA_MESH_MAP_CURVATURE_POINTINESS;
  /** Texel radius the Normal Filter curvature samples along U and V. */
  int8_t curvature_radius = 8;
  /** Multiplier of the Normal Filter curvature's divergence before it maps into [0, 1]. */
  float curvature_scale = 1.0f;
};

/** #MaterialPaintExport::file_type: which file format the export writes, or "the template says". */
enum eMaterialPaintExportFileType : int8_t {
  /** Every output map keeps the format its export template named. Files saved before this setting
   * read as this, so an old file exports exactly as its template describes. */
  MA_PAINT_EXPORT_FILE_TEMPLATE = 0,
  MA_PAINT_EXPORT_FILE_PNG = 1,
  MA_PAINT_EXPORT_FILE_JPEG = 2,
  MA_PAINT_EXPORT_FILE_TARGA = 3,
  MA_PAINT_EXPORT_FILE_OPEN_EXR = 4,
};

/** #MaterialPaintExport::bit_depth: bits per channel the export writes, or "the template says". */
enum eMaterialPaintExportBitDepth : int8_t {
  MA_PAINT_EXPORT_BITS_TEMPLATE = 0,
  MA_PAINT_EXPORT_BITS_8 = 8,
  MA_PAINT_EXPORT_BITS_16 = 16,
  MA_PAINT_EXPORT_BITS_32 = 32,
};

/**
 * The final-texture export settings of a layered material: which export template names the files
 * it writes, where, and the two global overrides a user forces over the template.
 *
 * Zero / empty defaults mean "follow the template", so files saved before this struct existed
 * export unchanged and no versioning code runs. The template itself lives outside DNA as a JSON
 * preset in Blender's datafiles (loaded by #blender::paint_layers_export::templates_load): it
 * describes which channels are packed into which files with which name pattern, and a preset only
 * names channels, so it cannot reference this material's data and needs no file locking.
 */
struct MaterialPaintExport {
  DNA_DEFINE_CXX_METHODS(MaterialPaintExport)

  /** Name of the export template to follow, matching a preset file's `name` field. Empty means
   * the plain per-channel export: one file per active channel, the naming each engine's importer
   * finds only after the user renames it. */
  char template_name[64 /*MAX_NAME*/] = "";
  /** The directory the export writes into, absolute or blend-relative. Empty falls back to a
   * `textures` folder next to the .blend. */
  char filepath[1024 /*FILE_MAX*/] = "";
  /** #eMaterialPaintExportFileType. The global format forced over the template's, or
   * #MA_PAINT_EXPORT_FILE_TEMPLATE. */
  int8_t file_type = MA_PAINT_EXPORT_FILE_TEMPLATE;
  /** #eMaterialPaintExportBitDepth. The global bit depth forced over the template's, or
   * #MA_PAINT_EXPORT_BITS_TEMPLATE. */
  int8_t bit_depth = MA_PAINT_EXPORT_BITS_TEMPLATE;
  /** Keeps the struct a multiple of 8 so it does not shift the Material's own tail padding. */
  char _pad[6] = {};
};

/**
 * One wired channel of a frozen snapshot. The image is the material's own (one user): the shared
 * UDIM map every object samples, or the per-object map when #MaterialPaintLayerFrozen::scope is
 * per-object. #size and #size_y are the tile size the snapshot was written at.
 */
struct MaterialPaintLayerFrozenChannel {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerFrozenChannel)

  struct Image *image = nullptr;
  int size = 0;
  int size_y = 0;
  /** Pads the element to the pointer boundary makesdna requires for the array below. */
  char _pad[8] = {};
};

/**
 * One object's tile block in a per-object frozen snapshot. The object is a persistent ID reference
 * (never #ID.session_uid), so it relinks across save/load and is pruned by `foreach_id`.
 */
struct MaterialPaintLayerFrozenObject {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerFrozenObject)

  struct MaterialPaintLayerFrozenObject *next = nullptr, *prev = nullptr;
  struct Object *object = nullptr;
  /** UDIM tile coordinates: tile number is 1001 + tile[0] + 10 * tile[1]. */
  int tile[2] = {};
  /**
   * The block's size in tiles, appended so older files keep their layout. Zero on a record written
   * before this field existed; the reader derives the size from the object's UVs then, and a record
   * whose object is gone falls back to one tile.
   */
  int block_size[2] = {};
};

/**
 * The material-owned snapshot of a frozen layered stack. The tree is the frozen generated group
 * swapped into the material's instance node; the channel images hold its per-channel results. Both
 * are ID references with one user each (see the material's `foreach_id`), copied with the material
 * and freed with it. Appended to #Material last so no earlier DNA offset moves.
 */
struct MaterialPaintLayerFrozen {
  DNA_DEFINE_CXX_METHODS(MaterialPaintLayerFrozen)

  MaterialPaintLayerFrozenChannel channels[18 /*PAINT_MATERIAL_CHANNEL_NUM*/] = {};
  struct bNodeTree *tree = nullptr;
  /** The stack description hash at freeze time, low word first. */
  uint32_t stack_hash[2] = {};
  /** 0 shared, 1 per object. */
  int8_t scope = 0;
  int8_t _pad_scope[3] = {};
  int16_t size = 0;
  int16_t size_y = 0;
  /* Response state at freeze time, restored on unfreeze. */
  float response_bump_strength = 0.0f;
  float response_bump_distance = 0.0f;
  float response_normal_strength = 0.0f;
  /** Whether the three values above are the folded ones: the deltas were zeroed at freeze time. */
  int8_t response_folded = 0;
  char _pad_response[1] = {};
  /** The view pass the material was showing before freeze forced Combined. */
  int16_t view_pass_prev = 0;
  /** The per-object tile records of a per-object snapshot; empty for a shared one. */
  ListBaseT<MaterialPaintLayerFrozenObject> objects = {nullptr, nullptr};
};

struct Material {
#ifdef __cplusplus
  DNA_DEFINE_CXX_METHODS(Material)
  /** See #ID_Type comment for why this is here. */
  static constexpr ID_Type id_type = ID_MA;
#endif

  ID id;
  /** Animation data (must be immediately after id for utilities to use it). */
  struct AnimData *adt = nullptr;

  eMaterial_Flag flag = {};
  /** Rendering modes for EEVEE. */
  eMaterial_SurfaceRenderMethod surface_render_method = MA_SURFACE_METHOD_DEFERRED;
  char _pad1[1] = {};

  /* Colors from Blender Internal that we are still using. */
  float r = 0.8, g = 0.8, b = 0.8, a = 1.0f;
  float specr = 1.0, specg = 1.0, specb = 1.0;
  DNA_DEPRECATED float alpha = 0;
  DNA_DEPRECATED float ray_mirror = 0;
  float spec = 0.5;
  /** Renamed and inversed to roughness. */
  DNA_DEPRECATED float gloss_mir = 0;
  float roughness = 0.4f;
  float metallic = 0;

  /** Nodes */
  DNA_DEPRECATED char use_nodes = 0;

  /** Preview render. */
  ePreviewType pr_type = MA_SPHERE;
  short pr_texture = 0;
  eMaterial_PreviewFlag pr_flag = {};

  /** Index for render passes. */
  short index = 0;

  /* #Material::use_nodes is deprecated so it's not possible to create an embedded node tree from
   * the UI or Python API by setting `use_nodes = True`. Therefore, #nodetree is required to never
   * be nullptr. */
  struct bNodeTree *nodetree = nullptr;
  struct PreviewImage *preview = nullptr;

  /* Freestyle line settings. */
  float line_col[4] = {};
  short line_priority = 0;
  short vcol_alpha = 0;

  /* Texture painting slots. */
  short paint_active_slot = 0;
  short paint_clone_slot = 0;
  short tot_slots = 0;

  /* Displacement. */
  eMaterial_DisplacementMethod displacement_method = MA_DISPLACEMENT_BUMP;

  /* Thickness. */
  eMaterial_ThicknessMode thickness_mode = MA_THICKNESS_SPHERE;

  /* Transparency. */
  float alpha_threshold = 0.5f;
  float refract_depth = 0;
  eMaterial_BlendMethod blend_method =
      MA_BM_SOLID; /* TODO(fclem): Deprecate once we remove legacy EEVEE. */
  eMaterial_BlendShadow blend_shadow =
      MA_BS_SOLID; /* TODO(fclem): Deprecate once we remove legacy EEVEE. */
  eMaterial_BlendFlag blend_flag = MA_BL_TRANSPARENT_SHADOW;

  /* Volume. */
  eMaterial_VolumeIntersectionMethod volume_intersection_method = MA_VOLUME_ISECT_FAST;

  /* Displacement. */
  float inflate_bounds = 0;

  /**
   * The active paint slot a layered material had before Mask mode moved it to Base Color, plus one;
   * zero when nothing is held. The mask lives in Base Color's slot alone, so Mask mode overrides the
   * user's choice of channel and leaving the mode has to give it back (zero in older files).
   */
  short paint_content_slot = 0;
  char _pad3[2] = {};

  /**
   * Cached slots for texture painting, must be refreshed via
   * BKE_texpaint_slot_refresh_cache before using.
   */
  struct TexPaintSlot *texpaintslot = nullptr;

  /**
   * Cached Principled-socket image resolution for material paint channels.
   * Must be refreshed via #BKE_paint_material_channel_cache_invalidate before using after edits.
   */
  MaterialPaintChannelCache paint_channel_cache[/*PAINT_MATERIAL_CHANNEL_NUM*/ 18] = {};

  /** Runtime cache for GLSL materials. */
  ListBaseT<LinkData> gpumaterial = {nullptr, nullptr};

  /** Grease pencil color. */
  struct MaterialGPencilStyle *gp_style = nullptr;
  struct MaterialLineArt lineart;

  /**
   * The DNA description of the paint layer stack, bottom-to-top. When #MA_PAINT_LAYERED is set,
   * this is the source of truth of what the material is painted with.
   */
  ListBaseT<MaterialPaintLayer> paint_layers = {nullptr, nullptr};
  /** Marker of the active layer; an index is ambiguous, a marker survives reordering. */
  bUUID active_layer_marker = {};
  /** The generated node group holding the stack, see the paint layer generator. */
  struct bNodeTree *paint_layers_tree = nullptr;
  /**
   * Identity of this material as the owner of #paint_layers_tree, stamped on the generated tree so
   * a pointer at a tree that belongs to someone else is never overwritten. Assigned the first time
   * the tree is generated and renewed on a copy.
   */
  bUUID paint_layers_owner_uid = {};
  /** #eMaterialPaintLayersFlag. */
  eMaterialPaintLayersFlag paint_layers_flag = {};
  /* The flag above is a short, and this mask wants a 4-byte boundary; the pad is that gap, so no
   * byte of the struct is left uninitialized by the compiler sliding the field up. */
  char _pad_paint_channels[2] = {};
  /**
   * #eMaterialPaintChannel bitmask of the material's global paint channel set, one bit per channel
   * (`1 << channel`). Zero means "not set": BKE then derives the set from the union of every layer's
   * channel records plus the build default, so an existing file needs no versioning. Base Color is
   * an ordinary channel and may be left out of a stored set; an empty stored set is refused by the
   * setters (the derived one is never empty). Leaving a channel out of the set never removes a
   * layer's record or map; adding one never creates them (a record is created lazily).
   *
   * Wider than the 16 bits it used to be: #PAINT_MATERIAL_CHANNEL_NUM is past 16 now, so the top
   * channels had no bit. An old file's value reads unchanged, its two pad bytes being zero.
   */
  uint32_t paint_layers_channels = 0;
  /**
   * Width and height of the maps the stack creates (256..4096). Zero in older files, which then
   * follow #PaintModeSettings::new_channel_image_size.
   */
  int16_t paint_layers_image_size = 4096;
  /** #eMaterialPaintCompositeDevice. Zero is the GPU so that files saved before it read as GPU. */
  char paint_layers_composite_device = 0;
  /**
   * The side the maps of a Material row are rendered at while the row is being edited, for the
   * Image Editor's composite (#eMaterialPaintPreviewSize). Zero is 2048, so files saved before it
   * read as the default.
   */
  char paint_layers_preview_size = 0;
  /** How long after the last edit the preview renders when it is not immediate (#eMaterialPaintPreviewDelay). */
  char paint_layers_preview_delay = 0;
  /** #eMaterialPaintPreviewFlag. Zero is immediate, which is what files saved before it read as. */
  char paint_layers_preview_flag = 0;
  /**
   * Index into #BKE_paint_layers_view_passes of the pass the 3D Viewport shows this material through
   * while painting; zero is Combined. An index rather than a pass value, so that files saved before
   * the preview existed read as Combined instead of as the first channel.
   */
  int16_t paint_layers_view_pass = 0;
  /**
   * Index into #BKE_paint_layers_view_passes of the pass the last Sculpt Mode exit parked, same
   * encoding as #paint_layers_view_pass; zero is Combined, and means nothing is parked. Written by
   * the mode exit under the Restore Combined on Exit option (which moves the material to Combined
   * for the time outside the mode), and read back -- if the channel can still be shown -- and
   * cleared when the object re-enters Sculpt Mode, so the material resumes the view it had.
   */
  int16_t paint_layers_view_pass_prev = 0;
  /**
   * #eMaterialPaintLayersGradientBake: when an AUTO row's Gradient is baked. Zero is Always, so a
   * file saved before the setting keeps the behavior it was saved with and no versioning reads it.
   */
  int8_t paint_layers_gradient_bake = 0;
  /* The three int16, the four chars and the bake flag above leave the pointer below off its
   * 8-byte boundary; this pad is the gap they need, spelled out so no byte of the struct is left
   * for the compiler to fill silently. */
  char _pad_paint_layers[5] = {};
  /**
   * Stand-in image for the Image Editor's composite when the stack holds no map at all: the
   * composite is found through an #Image, so a material made of Gradient/Fill/Material rows alone
   * needs one to be reachable. Only the size the editor starts from and the material lookup use it;
   * the composite itself is shaded from the stack. Owned by the material (one user).
   */
  struct Image *paint_layers_canvas_image = nullptr;
  /**
   * The Strength of the Bump node the stack owns, stored as the distance from one: the value is
   * `1 + delta`, so zero (what a file written before the field carries) reads as the node's own
   * default and no versioning is needed.
   */
  float paint_layers_bump_strength_delta = 0.0f;
  /**
   * The Distance of the Bump node the stack owns, in Blender metres, stored as the distance from
   * one and read back the same way as #paint_layers_bump_strength_delta.
   */
  float paint_layers_bump_distance_delta = 0.0f;
  /**
   * The Strength of the Normal Map node the stack owns, stored as the distance from one and read
   * back the same way as #paint_layers_bump_strength_delta.
   */
  float paint_layers_normal_strength_delta = 0.0f;
  /* The pointer plus three floats above are 8 + 12 bytes, so the tail is four bytes short of the
   * pointer-size multiple the file format wants. The two pads are not one: this one closes the
   * tail, #_pad_paint_layers aligns the pointer. */
  char _pad_paint_layers_tail[4] = {};
  /**
   * The CPU-composite cache of this material's own node graph, one image per `Source <channel>`
   * (#MA_PAINT_LAYERS_SOURCE_GRAPH), by channel index; null where the channel is not cached. This
   * is a read-only cache, never painted into and never shown as a stack row: the CPU composite
   * starts a channel chain from it instead of the channel's neutral constant, while the render
   * reads the graph directly. Only the channels the graph feeds are carried, and never Normal or
   * Height (the author chain stays on the Principled). Owned by the material (one user); no fake
   * user, like the canvas image above. Zero in older files, which read as "no cache". The literal
   * length is #PAINT_MATERIAL_CHANNEL_NUM, which `paint_layers.cc` static_asserts.
   */
  struct Image *paint_layers_source_images[18 /*PAINT_MATERIAL_CHANNEL_NUM*/] = {};
  /**
   * The content hash of what the graph feeds the `Source <channel>` inputs at the moment the cache
   * above was baked, the validity key of that cache (see
   * #BKE_paint_layers_source_channel_graph_hash). The hash and the array are one claim about the
   * graph and are kept consistent: zero whenever the array carries nothing -- the graph feeds no
   * adopted channel, no cache yet, after a revert, on a copy (so the copy is planned for its first
   * bake instead of being judged fresh with no maps). A mismatch with the live graph marks the
   * cache stale and schedules a re-bake.
   */
  uint64_t paint_layers_source_hash = 0;
  /** The material's mesh map atlases, one primary #MaterialMeshMapSlot per #eMaterialMeshMapType
   * followed by any copies of it. The primary (uid 0) comes first, and the bake sources -- the
   * Packing channels and the Curvature Normal Filter's Tangent Normal atlas -- resolve through it
   * alone: the copies are read only when a row or a bake pair names them by uid. */
  ListBaseT<MaterialMeshMapSlot> mesh_map_slots = {nullptr, nullptr};
  /** Bake/viewport settings shared by every mesh map of this material. A slot can override the
   * resolution, samples and margin per map (#eMaterialMeshMapSlotFlag); everything else is shared. */
  MaterialMeshMapSettings mesh_map_settings;
  /** The next #MaterialMeshMapSlot::uid a copy takes; zero is the primary atlas of each type.
   * It fills the four bytes the tail padding used to occupy. */
  int mesh_map_slot_uid_next = 1;
  /** Custom Object ID colours, one record per object at most (#MaterialMeshMapIdColor). Appended
   * last so the offsets of the older fields do not move. */
  ListBaseT<MaterialMeshMapIdColor> mesh_map_id_colors = {nullptr, nullptr};
  /** Final-texture export: which template names the files, where they go, the global overrides. */
  MaterialPaintExport paint_layers_export = {};
  /**
   * The material's frozen snapshot, or null while the material is not frozen. Owned by the material
   * (one user for the tree and each channel image); see #MaterialPaintLayerFrozen. Appended last so
   * the offsets of the earlier fields do not move.
   */
  struct MaterialPaintLayerFrozen *paint_layers_frozen = nullptr;
  /**
   * Padding, and specifically a *pointer* rather than more bytes.
   *
   * The members above raise this struct's alignment to 8 on 32-bit builds too, so its size must be
   * a multiple of 8 there as well as on 64-bit. The frozen pointer left the 32-bit size at 4 mod 8;
   * a byte pad would move both sizes together and keep the mismatch. One more pointer fixes both at
   * once (32-bit +4, 64-bit +8). This is the case #makesdna reports as "add padding pointer".
   */
  void *_pad_frozen_pointer = nullptr;
};

}  // namespace blender
