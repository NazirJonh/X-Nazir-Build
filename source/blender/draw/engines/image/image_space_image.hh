/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw_engine
 */

#pragma once

#include "ED_image.hh"

#include "DNA_screen_types.h"

#include "image_private.hh"
#include "image_shader_shared.hh"

namespace blender::image_engine {

class SpaceImageAccessor : public AbstractSpaceAccessor {
  SpaceImage *sima;

 public:
  SpaceImageAccessor(SpaceImage *sima) : sima(sima) {}

  blender::Image *get_image(Main * /*bmain*/) override
  {
    return ED_space_image(sima);
  }

  ImageUser *get_image_user() override
  {
    return &sima->iuser;
  }

  ImBuf *acquire_image_buffer(blender::Image * /*image*/, void **lock) override
  {
    if (ED_space_image_has_gpu_combined(sima)) {
      /* The engine reads the buffer only for its properties, and the GPU path draws the pixels:
       * the real one is a full CPU shading of the preview. */
      if (ImBuf *stand_in = ED_space_image_gpu_combined_stand_in()) {
        *lock = nullptr;
        return stand_in;
      }
    }
    return ED_space_image_acquire_buffer(sima, lock, 0, false);
  }

  void release_buffer(blender::Image * /*image*/, ImBuf *image_buffer, void *lock) override
  {
    ED_space_image_release_buffer(sima, image_buffer, lock);
  }

  bool has_display_override() const override
  {
    return ED_space_image_has_composite(sima);
  }

  ImBuf *acquire_display_override_buffer(Main *bmain,
                                         uint64_t *r_revision,
                                         rcti *r_changed_region = nullptr) override
  {
    return ED_space_image_acquire_composite_buffer(bmain, sima, r_revision, r_changed_region);
  }

  void release_display_override_buffer(ImBuf *image_buffer) override
  {
    ED_space_image_release_buffer(sima, image_buffer, nullptr);
  }

  bool has_gpu_display_override() const override
  {
    return ED_space_image_has_gpu_combined(sima);
  }

  bool update_gpu_display_override(Main *bmain,
                                   gpu::Texture *texture,
                                   const float3x3 &texel_to_uv) override
  {
    return ED_space_image_update_gpu_combined(bmain, sima, texture, texel_to_uv);
  }

  int2 get_canvas_size() const override
  {
    int width = 0;
    int height = 0;
    ED_space_image_get_size(sima, &width, &height);
    return int2(width, height);
  }

  void get_shader_parameters(ShaderParameters &r_shader_parameters, ImBuf *image_buffer) override
  {
    const int sima_flag = sima->flag & ED_space_image_get_display_channel_mask(image_buffer);
    if ((sima_flag & SI_USE_ALPHA) != 0) {
      /* Show RGBA */
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_SHOW_ALPHA | IMAGE_DRAW_FLAG_APPLY_ALPHA;
    }
    else if ((sima_flag & SI_SHOW_ALPHA) != 0) {
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_SHUFFLING;
      r_shader_parameters.shuffle = float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    else if ((sima_flag & SI_SHOW_ZBUF) != 0) {
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_DEPTH | IMAGE_DRAW_FLAG_SHUFFLING;
      r_shader_parameters.shuffle = float4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    else if ((sima_flag & SI_SHOW_R) != 0) {
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_SHUFFLING;
      if (IMB_alpha_affects_rgb(image_buffer)) {
        r_shader_parameters.flags |= IMAGE_DRAW_FLAG_APPLY_ALPHA;
      }
      r_shader_parameters.shuffle = float4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    else if ((sima_flag & SI_SHOW_G) != 0) {
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_SHUFFLING;
      if (IMB_alpha_affects_rgb(image_buffer)) {
        r_shader_parameters.flags |= IMAGE_DRAW_FLAG_APPLY_ALPHA;
      }
      r_shader_parameters.shuffle = float4(0.0f, 1.0f, 0.0f, 0.0f);
    }
    else if ((sima_flag & SI_SHOW_B) != 0) {
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_SHUFFLING;
      if (IMB_alpha_affects_rgb(image_buffer)) {
        r_shader_parameters.flags |= IMAGE_DRAW_FLAG_APPLY_ALPHA;
      }
      r_shader_parameters.shuffle = float4(0.0f, 0.0f, 1.0f, 0.0f);
    }
    else /* RGB */ {
      if (IMB_alpha_affects_rgb(image_buffer)) {
        r_shader_parameters.flags |= IMAGE_DRAW_FLAG_APPLY_ALPHA;
      }
    }

    /* A paint-stack composite shows what the stack covers; where it leaves the canvas uncovered
     * the editor draws the transparency checker rather than black. A channel pass that is being
     * inspected as data (the shuffling modes above) is left alone: its alpha is the value under
     * the cursor, not coverage. */
    if (ED_space_image_has_composite(sima) &&
        (r_shader_parameters.flags & IMAGE_DRAW_FLAG_SHUFFLING) == 0)
    {
      r_shader_parameters.flags |= IMAGE_DRAW_FLAG_ALPHA_CHECKER;
    }
  }

  bool use_tile_drawing() const override
  {
    return (sima->flag & SI_DRAW_TILE) != 0;
  }

  bool use_display_window() const override
  {
    return sima->mode == SI_MODE_VIEW;
  }

  float get_zoom() const override
  {
    return this->sima->zoom;
  }

  float get_aspect_ratio() const override
  {
    float2 aspect_ratio;
    ED_space_image_get_aspect(this->sima, &aspect_ratio.x, &aspect_ratio.y);
    return aspect_ratio.y;
  }

  float2 get_pan_offset() const override
  {
    /* The offsets are stored with zooming, so retrieve original offsets by multiplying the zoom.
     * Furthermore, take the negatives since we want the offset of the image, not the space. */
    return -float2(sima->xof, sima->yof) * sima->zoom;
  }

  float get_canvas_rotation() const override
  {
    /* Rotation is only supported in some modes, and is a no-op otherwise. */
    if (sima->rotation != 0.0f && ED_space_image_rotation_supported(sima)) {
      return sima->rotation;
    }
    return 0.0f;
  }

  float2 get_canvas_rotation_pivot() const override
  {
    return float2(sima->rotation_pivot);
  }
};

}  // namespace blender::image_engine
