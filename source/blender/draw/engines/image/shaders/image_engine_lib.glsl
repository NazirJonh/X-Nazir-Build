/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "image_shader_shared.hh"

#define Z_DEPTH_BORDER 1.0f
#define Z_DEPTH_IMAGE 0.75f

#define FAR_DISTANCE far_near_distances.x
#define NEAR_DISTANCE far_near_distances.y

float4 image_engine_apply_parameters(float4 color,
                                     int flags,
                                     bool is_image_premultiplied,
                                     float4 shuffle_color,
                                     float far_distance,
                                     float near_distance)
{
  float4 result = color;
  if ((flags & IMAGE_DRAW_FLAG_APPLY_ALPHA) != 0) {
    if (!is_image_premultiplied) {
      result.rgb *= result.a;
    }
  }
  if ((flags & IMAGE_DRAW_FLAG_DEPTH) != 0) {
    result = smoothstep(far_distance, near_distance, result);
  }

  if ((flags & IMAGE_DRAW_FLAG_SHUFFLING) != 0) {
    result = float4(dot(result, shuffle_color));
  }
  if ((flags & IMAGE_DRAW_FLAG_SHOW_ALPHA) == 0) {
    result.a = 1.0f;
  }
  return result;
}

/**
 * Composite a straight/premultiplied image colour over the theme's transparency checker, so a
 * partly transparent composite reads as "no data here" rather than as black.
 *
 * \param frag_co: screen-space pixel coordinates, which keeps the cells a fixed size while the
 *                 canvas is zoomed or panned, the way every other alpha checker in Blender does.
 */
float4 image_engine_alpha_checker(float4 color,
                                  float2 frag_co,
                                  bool is_premultiplied,
                                  float4 checker_primary,
                                  float4 checker_secondary,
                                  float checker_size)
{
  const float alpha = clamp(color.a, 0.0f, 1.0f);
  if (alpha >= 1.0f) {
    return color;
  }
  const float3 straight = is_premultiplied ? color.rgb / max(color.a, 1e-6f) : color.rgb;
  const float size = max(checker_size, 1.0f);
  const float parity = mod(floor(frag_co.x / size) + floor(frag_co.y / size), 2.0f);
  const float3 checker = mix(checker_secondary.rgb, checker_primary.rgb, parity);
  return float4(mix(checker, straight, alpha), 1.0f);
}
