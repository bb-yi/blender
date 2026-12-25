/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared code between host and client code-bases.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

struct [[host_shared]] ScreenThicknessParameters {
  float thickness_ndc_scale;
  float thickness_ndc_bias;
  float thickness_vs_scale;
  float thickness_vs_bias;

  /* Return the depth buffer Z thickness of a pixel at a given view space Z depth. */
  static ScreenThicknessParameters build(float4x4 winmat,
                                         float avg_pixel_radius_unit,
                                         float min_pixel_thickness,
                                         float min_constant_thickness)
  {
    ScreenThicknessParameters params;
    avg_pixel_radius_unit *= min_pixel_thickness;
    if (winmat[3][3] == 0.0f) {
      /* Perspective pixels increase footprint with the distance. */
      params.thickness_vs_scale = avg_pixel_radius_unit;
      params.thickness_vs_bias = -min_constant_thickness;
      params.thickness_ndc_scale = winmat[3][2];
      params.thickness_ndc_bias = 0.0f;
      /* Convert from NDC to screen range. */
      params.thickness_ndc_scale *= 0.5f;
    }
    else {
      /* Orthographic pixels have fixed footprint. */
      params.thickness_vs_scale = 0.0f;
      params.thickness_vs_bias = 1.0f; /* Avoid NaN. */
      params.thickness_ndc_scale = 0.0f;
      params.thickness_ndc_bias = -(avg_pixel_radius_unit + min_constant_thickness) * winmat[2][2];
      /* Convert from NDC to screen range. */
      params.thickness_ndc_bias *= 0.5f;
    }
    return params;
  }

  /* Return the depth buffer Z thickness of a pixel at a given view space Z depth. */
  float pixel_depth_thickness_at(float vs_z) const
  {
    float vs_thickness = vs_z * thickness_vs_scale + thickness_vs_bias;
    /* NDC offset from view space offset.
     * From http://terathon.com/gdc07_lengyel.pdf (slide 24) */
    float ndc_thickness = vs_thickness / (vs_z * (vs_z + vs_thickness));
    return ndc_thickness * thickness_ndc_scale + thickness_ndc_bias;
  }
};

struct [[host_shared]] RayTraceData {
  /** ViewProjection matrix used to render the previous frame. */
  float4x4 history_persmat;
  /** ViewProjection matrix used to denoise the previous frame. */
  float4x4 denoise_history_persmat;
  /** Input resolution. */
  int2 full_resolution;
  /** Inverse of input resolution to get screen UVs. */
  float2 full_resolution_inv;
  /** Scale and bias to go from ray-trace resolution to input resolution. */
  int2 trace_pixel_offset;
  int trace_pixel_scale;
  /** View space thickness the objects. */
  float thickness;
  /** Scale and bias to go from fast GI resolution to input resolution. */
  int2 fast_gi_resolution_bias;
  int fast_gi_resolution_scale;
  /** Bias to the full-screen buffer LOD to account for radiance buffer top down-scaling factor. */
  float fast_gi_lod_bias;
  /** Scale to apply to full-screen UVs to remove padding. */
  float2 fast_gi_uv_scale;
  /** Determine how fast the sample steps are getting bigger. */
  float quality;
  /** Maximum roughness for which we will trace a ray. */
  float roughness_mask_scale;
  float roughness_mask_bias;
  /** If set to true will bypass spatial denoising. */
  bool32_t skip_denoise;
  /** If set to false will bypass tracing for refractive closures. */
  bool32_t trace_refraction;
  /** Closure being ray-traced. */
  int closure_index;
  /** If true, consider backface hit as valid. Otherwise, use ray miss pipeline. */
  bool32_t use_backface_hit;
  /** Amount of frontface lighting to use for backface hits. */
  float backface_hit_scale;
  uint _pad1;
  uint _pad2;

  struct ScreenThicknessParameters fast_gi_thickness;
  struct ScreenThicknessParameters ray_thickness;
};

/* Material shadow replay uses phases 1 and 2 for hit collection and shading. */
#define MATERIAL_SHADOW_PHASE_RECEIVER_BOUNDS 3

enum [[host_shared]] eHardwareShadowHitFlag : uint32_t {
  SHADOW_TINT_HIT_FRONT_FACING = 1u << 0,
  SHADOW_TINT_HIT_SELF = 1u << 1,
};

/** Dynamic transmissive hit and the constant attenuation since the preceding dynamic hit. */
struct [[host_shared]] HardwareShadowTintHit {
  /* Scene entry, primitive, ray index with flags in the low two bits, next hit (one-based). */
  uint4 identity;
  /* Barycentric coordinates, uncovered fraction, transmission scale. */
  float4 barycentric;
  /* World-space ray origin. */
  float4 origin;
  float4 before_visibility;
  float4 before_self;
  float4 transmission;
};

struct [[host_shared]] HardwareShadowTintRay {
  /* First hit (one-based), effective sample count. */
  uint4 range;
  float4 tail_visibility;
  float4 tail_self;
  float4 fallback;
};

struct [[host_shared]] AOData {
  float2 pixel_size;
  float distance;
  float lod_factor;

  float thickness_near;
  float thickness_far;
  float angle_bias;
  float gi_distance;

  float lod_factor_ao;
  float _pad0;
  float _pad1;
  float _pad2;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee

namespace blender {

struct Image;

namespace gpu {
class StorageBuf;
}

struct GPUHardwareRaytraceShadowAlpha {
  Image *image = nullptr;
  char uv_attribute[32] = {};
  float4 uv_x = float4(1, 0, 0, 0);
  float4 uv_y = float4(0, 1, 0, 0);
  uint64_t image_update = 0;
  uint32_t extension = 0;
  bool nearest = false;

  bool operator==(const GPUHardwareRaytraceShadowAlpha &) const = default;
};

static constexpr uint32_t GPU_HARDWARE_RAYTRACE_THIN_WALLED = 1u << 0;
/** The primary shadow pass can replay the GPU material at this transmissive hit. */
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_DYNAMIC_SHADOW_TINT = 1u << 8;
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA = 1u << 9;
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_CONSTANT_SHADOW_ALPHA = 1u << 10;
static constexpr uint32_t GPU_HARDWARE_RAYTRACE_SHADOW_ONLY_SHELL = 1u << 11;

struct GPUHardwareRaytraceShadowMaterial {
  float4 color_alpha = float4(1.0f);
  float4 params = float4(1.0f, 0.0f, 0.0f, 1.0f); /* Roughness, metallic, transmission, IOR. */
  uint32_t flags = 0u;

  bool operator==(const GPUHardwareRaytraceShadowMaterial &) const = default;
};

struct GPUHardwareRaytraceShadowTintCapture {
  gpu::StorageBuf *hits = nullptr;
  gpu::StorageBuf *rays = nullptr;
  gpu::StorageBuf *count = nullptr;
  int2 offset = int2(0);
  int2 extent = int2(0);
  int samples = 1;
  int hit_capacity = 0;
  bool allow_batch = false;
  gpu::StorageBuf *indirect_dispatch = nullptr;
  gpu::StorageBuf *indirect_bounds = nullptr;
};

}  // namespace blender
#endif
