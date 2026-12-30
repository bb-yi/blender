/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Optional NVIDIA NRD denoiser bridge for the Vulkan backend.
 */

#pragma once

#include "GPU_texture.hh"

namespace blender::gpu {

struct NrdDenoiseInput {
  /* 稳定的视口/实例标识（例如 PathTracingModule*），禁止使用池化纹理指针，
   * 因为 RenderBuffers 的 TextureFromPool 指针可能跨帧轮换。 */
  const void *viewport_id = nullptr;
  Texture *color = nullptr;
  Texture *specular = nullptr;
  Texture *normal_roughness = nullptr;
  Texture *viewz = nullptr;
  Texture *motion = nullptr;
  Texture *output = nullptr;
  Texture *output_specular = nullptr;
  /* Optional SH1 directional buffers (RGBA16F) for REBLUR_SH denoisers. */
  Texture *color_sh1 = nullptr;
  Texture *specular_sh1 = nullptr;
  Texture *output_sh1 = nullptr;
  Texture *output_specular_sh1 = nullptr;
  bool use_sh = false;
  /* SIGMA shadow: packed sun penumbra in, denoised shadow in [0,1] out. */
  Texture *shadow = nullptr;
  Texture *shadow_output = nullptr;
  /* World-space direction to the sun. SIGMA assumes a directional light. */
  float sun_direction[3] = {0.0f, 0.0f, 0.0f};
  bool has_sun = false;
  /* Optional NRD debug overlay (RGBA8). Only bound when EEVEE_PT_NRD_VALIDATE is set. */
  Texture *validation = nullptr;
  int width = 0;
  int height = 0;
  float view_z_scale = 1.0f;
  float denoising_range = 1e6f;
  /* Material ID in the two-bit normal/roughness alpha field, or -1 if unused. */
  int strand_material_id = -1;
  /* Camera jitter in pixels, in [-0.5, 0.5], as expected by NRD. */
  float camera_jitter[2] = {0.0f, 0.0f};
  float camera_jitter_prev[2] = {0.0f, 0.0f};
  /* Frame delta in milliseconds (<= 0 falls back to 16.67 ms / 60 Hz reference step). */
  float frame_time_delta_ms = 0.0f;
  /* One-shot image renders can recycle the integration, never the history. */
  bool is_still_render = false;
  bool reset_history = false;
  const float *view_to_clip = nullptr;
  const float *world_to_view = nullptr;
};

bool nrd_denoise(const NrdDenoiseInput &input);
void nrd_destroy_viewport(const void *viewport_id);
void nrd_shutdown();

}  // namespace blender::gpu
