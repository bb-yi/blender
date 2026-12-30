/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Render buffers are textures that are filled during a view rendering.
 * Their content is then added to the accumulation buffers of the film class.
 * They are short lived and can be reused when doing multi view rendering.
 */

#pragma once

#include "DRW_render.hh"

#include "eevee_renderbuffers_shared.hh"

namespace blender::eevee {

class Instance;

class RenderBuffers {
 public:
  RenderBuffersInfoData &data;

  static constexpr gpu::TextureFormat color_format = gpu::TextureFormat::SFLOAT_16_16_16_16;
  static constexpr gpu::TextureFormat float_format = gpu::TextureFormat::SFLOAT_16;
  static constexpr gpu::TextureFormat depth_format = gpu::TextureFormat::SFLOAT_32_DEPTH_UINT_8;
  static constexpr gpu::TextureFormat object_id_format = gpu::TextureFormat::UINT_16;
  static constexpr gpu::TextureFormat prepass_normal_format = gpu::TextureFormat::UNORM_10_10_10_2;
  static constexpr gpu::TextureFormat nrd_normal_roughness_format =
      gpu::TextureFormat::UNORM_10_10_10_2;
  static constexpr gpu::TextureFormat nrd_viewz_format = gpu::TextureFormat::SFLOAT_32;
  static constexpr gpu::TextureFormat nrd_validation_format = gpu::TextureFormat::UNORM_8_8_8_8;

  Texture depth_tx;
  TextureFromPool stencil_value_tx;
  TextureFromPool stencil_surface_value_tx;
  TextureFromPool stencil_surface_depth_tx;
  TextureFromPool combined_tx;

  /* PT guide, denoiser, and direct-light buffers. These remain 1x1 when PT is disabled. */
  TextureFromPool nrd_normal_roughness_tx;
  TextureFromPool dlss_normal_roughness_tx;
  TextureFromPool nrd_viewz_tx;
  TextureFromPool nrd_diffuse_tx;
  TextureFromPool nrd_specular_tx;
  TextureFromPool nrd_motion_tx;
  TextureFromPool nrd_output_tx;
  TextureFromPool nrd_output_specular_tx;
  bool nrd_use_sh = false;
  TextureFromPool nrd_diffuse_sh1_tx;
  TextureFromPool nrd_specular_sh1_tx;
  TextureFromPool nrd_output_diffuse_sh1_tx;
  TextureFromPool nrd_output_specular_sh1_tx;
  TextureFromPool nrd_validation_tx;
  TextureFromPool nrd_direct_tx;
  /* PT direct-light split for the camera-hit NPR Tree contract. */
  TextureFromPool nrd_direct_diffuse_tx;
  TextureFromPool nrd_direct_specular_tx;
  TextureFromPool nrd_indirect_diffuse_tx;
  TextureFromPool nrd_indirect_specular_tx;
  /* Full-resolution camera lighting (four RGB9E5 lobes) and its reprojection guides. */
  Texture pt_components_tx{"PathTracing.Components"};
  TextureFromPool nrd_shadow_tx;
  TextureFromPool nrd_shadow_output_tx;

  // TextureFromPool mist_tx; /* Derived from depth_tx during accumulation. */
  TextureFromPool vector_tx;

  /* One screen-space crop for the visible Image Extend pixels. Keep the previous
   * crop only for interactive reprojection. Never change Z or the vector pass. */
  struct ExtensionMotion {
    Texture current{"NPR.Motion"};
    Texture previous{"NPR.MotionHistory"};
    Texture dummy{"NPR.MotionDummy"};
    gpu::Texture *input = nullptr;
    gpu::Texture *history = nullptr;
    int2 origin = int2(-1);
    int2 history_origin = int2(-1);

    void begin_sample();
    void allocate(int2 offset, int2 size);
    void finish_sample(bool keep_history);
  } extension_motion;
  TextureFromPool raycast_depth_tx;
  TextureFromPool object_id_tx;
  TextureFromPool hwrt_receiver_id_tx;
  TextureFromPool prepass_normal_tx;
  /* Raycasts keep mesh normals and IDs across the World depth composition. */
  gpu::Texture *raycast_normal_tx = nullptr;
  gpu::Texture *raycast_object_id_tx = nullptr;
  TextureFromPool cryptomatte_tx;
  TextureFromPool outline_color_tx;
  TextureFromPool outline_info_tx;
  /* Auxiliary views exchange these with persistent capture-owned buffers. */
  Texture rp_color_tx;
  Texture rp_value_tx;

 private:
  Instance &inst_;
  TextureFromPool raycast_normal_snapshot_tx_{"Raycast.Normal"};
  TextureFromPool raycast_object_id_snapshot_tx_{"Raycast.ObjectID"};
  Framebuffer raycast_fb_{"Raycast.MeshPrepass"};
  bool raycast_fb_configured_ = false;

  int2 extent_;
  int emission_pass_id_ = -1;

 public:
  RenderBuffers(Instance &inst, RenderBuffersInfoData &data) : data(data), inst_(inst) {};

  /** WARNING: RenderBuffers and Film use different storage types for AO and Shadow. */
  static ePassStorageType pass_storage_type(eViewLayerEEVEEPassType pass_type)
  {
    switch (pass_type) {
      case EEVEE_RENDER_PASS_DEPTH:
      case EEVEE_RENDER_PASS_MIST:
      case EEVEE_RENDER_PASS_SHADOW:
      case EEVEE_RENDER_PASS_AO:
      case EEVEE_RENDER_PASS_DENOISING_DEPTH:
      case EEVEE_RENDER_PASS_DENOISING_ROUGHNESS:
        return PASS_STORAGE_VALUE;
      case EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT:
      case EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET:
      case EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL:
        return PASS_STORAGE_CRYPTOMATTE;
      default:
        return PASS_STORAGE_COLOR;
    }
  }

  void init();
  int source_layer(int source) const;
  bool needs_prepass_normal() const;

  /* Acquire render buffers and return the number of persistent textures recreated. */
  int acquire(int2 extent);
  void release();

  void raycast_use_prepass();
  void raycast_snapshot_prepass();
  gpu::FrameBuffer *raycast_mesh_framebuffer();

  /* Return the size of the allocated render buffers. Undefined if called before `acquire()`. */
  int2 extent_get() const
  {
    return extent_;
  }

  gpu::TextureFormat vector_tx_format();
};

}  // namespace blender::eevee
