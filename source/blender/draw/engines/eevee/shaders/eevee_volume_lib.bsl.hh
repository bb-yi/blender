/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_shader_shared.hh"
#include "draw_view.bsl.hh"
#include "eevee_camera_lib.bsl.hh"
#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_uniform.bsl.hh"
#include "gpu_shader_math_matrix_transform.bsl.hh"
#include "gpu_shader_math_spherical_harmonics.bsl.hh"

/* Based on Frostbite Unified Volumetric.
 * https://www.ea.com/frostbite/news/physically-based-unified-volumetric-rendering-in-frostbite */

struct UnifiedVolumeProperties {
  [[image(VOLUME_PROP_SCATTERING_IMG_SLOT, read, UFLOAT_11_11_10)]] image3D in_scattering_img;
  [[image(VOLUME_PROP_EXTINCTION_IMG_SLOT, read, UFLOAT_11_11_10)]] image3D in_extinction_img;
  [[image(VOLUME_PROP_EMISSION_IMG_SLOT, read_write, UFLOAT_11_11_10)]] image3D in_emission_img;
  [[image(VOLUME_PROP_PHASE_IMG_SLOT, read, SFLOAT_16)]] image3D in_phase_img;
  [[image(VOLUME_PROP_PHASE_WEIGHT_IMG_SLOT, read_write, SFLOAT_16)]] image3D in_phase_weight_img;
};

bool volume_in_detail_bounds(const eevee::Uniform &uni, int2 texel)
{
  int4 bounds = uni.uniform_buf.volumes.detail_bounds;
  int2 tile = texel / (uni.uniform_buf.volumes.tex_size.xy / uni.uniform_buf.volumes.lighting_size.xy);
  return all(greaterThanEqual(tile, bounds.xy)) && all(lessThan(tile, bounds.zw));
}

float3 volume_finite_light(float3 light)
{
  return select(float3(0.0f), min(light, float3(64512.0f)), lessThanEqual(abs(light), float3(FLT_MAX)));
}

float3 volume_sample_coord(const eevee::Uniform &uni, int3 froxel, float jitter)
{
  return (float3(froxel) + float3(0.5f, 0.5f, 0.5f - jitter)) *
         uni.uniform_buf.volumes.inv_tex_size;
}

float3 volume_lighting_coord(const eevee::Uniform &uni, int3 froxel, float jitter)
{
  float3 uvw = volume_sample_coord(uni, froxel, jitter);
  float half_step = 0.5f / float(uni.uniform_buf.volumes.lighting_size.z);
  uvw.z = clamp(uvw.z, half_step, 1.0f - half_step);
  return uvw;
}

float3 volume_lighting_slice(float3 uvw, float slice, float count)
{
  return float3(uvw.xy, (uvw.z + slice) / count);
}

float3 volume_diffused_light(const eevee::Uniform &uni,
                            sampler3D diffusion_tx,
                            float3 coord,
                            float3 local_light)
{
  float3 extent = float3(textureSize(diffusion_tx, 0) * VOLUME_GROUP_SIZE);
  float3 uvw = coord * float3(uni.uniform_buf.volumes.lighting_size) / extent;
  float3 incoming = textureLod(diffusion_tx, uvw, 0.0f).rgb;
  return max(float3(0.0f), 0.5f * incoming - local_light);
}

float3 volume_multiple_factor(const eevee::Uniform &uni,
                              float strength,
                              float3 scattering,
                              float3 extinction)
{
  return uni.uniform_buf.volumes.multiple_scattering * strength *
         saturate(scattering * safe_rcp(extinction));
}

float3 volume_source(const eevee::Uniform &uni,
                     float3 scattering,
                     float3 emission,
                     float3 direct,
                     float3 indirect)
{
  direct = colorspace::brightness_clamp_max(direct * scattering, uni.uniform_buf.clamp.volume_direct);
  indirect = colorspace::brightness_clamp_max(indirect * scattering,
                                              uni.uniform_buf.clamp.volume_indirect);
  return emission + (direct * uni.uniform_buf.clamp.direct_scale +
                     indirect * uni.uniform_buf.clamp.indirect_scale);
}

/* Per froxel jitter to break slices and flickering.
 * Wrapped so that changing it is easier. */
float volume_froxel_jitter(int2 froxel, float offset)
{
  return random::interleaved_gradient(float2(froxel), 0.0f, offset) - 0.5f;
}

/* Volume froxel texture normalized linear Z to view space Z.
 * Not dependent on projection matrix (as long as drw_view_is_perspective is consistent). */
float volume_z_to_view_z(const eevee::Uniform &uni, const ViewMatrices view, float z)
{
  float near = uni.uniform_buf.volumes.depth_near;
  float far = uni.uniform_buf.volumes.depth_far;
  float distribution = uni.uniform_buf.volumes.depth_distribution;
  if (view.is_perspective()) {
    /* Exponential distribution. */
    return near + (exp2(z / distribution) - 1.0f) / far;
  }
  else {
    /* Linear distribution. */
    return near + (far - near) * z;
  }
}

/* View space Z to volume froxel texture normalized linear Z.
 * Not dependent on projection matrix (as long as drw_view_is_perspective is consistent). */
float view_z_to_volume_z(
    const ViewMatrices view, float depth, float near, float far, float distribution)
{
  if (view.is_perspective()) {
    /* Exponential distribution. */
    return distribution * log2(max(1e-8f, 1.0f + (depth - near) * far));
  }
  else {
    /* Linear distribution. */
    return (depth - near) / (far - near);
  }
}
float view_z_to_volume_z(const eevee::Uniform &uni, const ViewMatrices view, float depth)
{
  return view_z_to_volume_z(view,
                            depth,
                            uni.uniform_buf.volumes.depth_near,
                            uni.uniform_buf.volumes.depth_far,
                            uni.uniform_buf.volumes.depth_distribution);
}

/* Perspective volumes slice the froxel grid by planar slices, which under-integrates fog density
 * away from screen center. Each panoramic face covers ~90 degrees FOV, wide enough for that error
 * to visibly thin the fog toward the face corners. Panoramic cameras slice by signed camera
 * distance instead (radial slices, equal thickness at any angle), shared by all 6 faces. */
bool volume_uses_radial_depth(const eevee::Uniform &uni)
{
  return is_panoramic(uni.uniform_buf.camera.type);
}

/* Reconstruct a view-space point at a known view-space Z. */
float3 volume_screen_to_view(float4x4 wininv,
                             const ViewMatrices view,
                             float2 screen_uv,
                             float view_z)
{
  float4 plane = wininv * float4(view.screen_to_ndc(screen_uv), 0.0f, 1.0f);
  return float3(plane.xy * (view.is_perspective() ? view_z / plane.z : 1.0f), view_z);
}

/* Return the signed depth that is used to address a volume Z slice. */
float volume_view_depth_get(const eevee::Uniform &uni, float3 vP)
{
  return volume_uses_radial_depth(uni) ? -length(vP) : vP.z;
}

/* Jittered volume texture normalized coordinates to view space position. */
float3 volume_jitter_to_view(const eevee::Uniform &uni, const ViewMatrices view, float3 coord)
{
  /* Input coordinates are in jittered volume texture space. */
  float view_z = volume_z_to_view_z(uni, view, coord.z);
  float3 vP = volume_screen_to_view(uni.uniform_buf.volumes.wininv_finite, view, coord.xy(), view_z);
  if (volume_uses_radial_depth(uni)) {
    return normalize(vP) * -view_z;
  }
  return vP;
}

float3 volume_shadow_offset(const eevee::Uniform &uni,
                            const ViewMatrices view,
                            float3 uvw,
                            float jitter,
                            float3 view_position)
{
  uvw.z += 2.0f * jitter * uni.uniform_buf.volumes.inv_tex_size.z;
  return view.normal_view_to_world(volume_jitter_to_view(uni, view, uvw) - view_position);
}

/* View space position to jittered volume texture normalized coordinates. */
float3 volume_view_to_jitter(const eevee::Uniform &uni, const ViewMatrices view, float3 vP)
{
  /* Since we use an infinite projection matrix for rendering inside the jittered volumes,
   * we need to use a different matrix to reconstruct positions as the infinite matrix is not
   * always invertible. */
  float4x4 winmat = uni.uniform_buf.volumes.winmat_finite;
  /* View to ndc. */
  float3 ndc_P = view.perspective_divide(winmat * float4(vP, 1.0f));
  /* Here, screen is the same as volume texture UVW space. */
  return float3(view.ndc_to_screen(ndc_P.xy()),
                view_z_to_volume_z(uni, view, volume_view_depth_get(uni, vP)));
}

/* Render screen (UV) to volume texture normalized coordinates (UVW).
 * Expect active view to be the main view. */
float3 volume_screen_to_resolve(const eevee::Uniform &uni, const ViewMatrices view, float3 coord)
{
  coord.xy *= uni.uniform_buf.volumes.coord_scale;
  float view_z = view.depth_screen_to_view(coord.z);
  if (volume_uses_radial_depth(uni)) {
    float3 vP = volume_screen_to_view(uni.uniform_buf.volumes.wininv_finite, view, coord.xy(), view_z);
    coord.z = view_z_to_volume_z(uni, view, volume_view_depth_get(uni, vP));
  }
  else {
    coord.z = view_z_to_volume_z(uni, view, view_z);
  }
  return coord;
}

/* Returns the uvw (normalized coordinate) of a froxel in the previous frame.
 * Returns float3(-1) if history is unavailable. */
float3 volume_history_uvw_get(const eevee::Uniform &uni, const ViewMatrices view, int3 froxel)
{
  /* We can't re-project by a simple matrix multiplication. We first need to remap to the view Z,
   * then transform, then remap back to Volume range. */
  float3 uvw = (float3(froxel) + 0.5f) * uni.uniform_buf.volumes.inv_tex_size;
  float3 vs_P;
  if (volume_uses_radial_depth(uni)) {
    vs_P = volume_jitter_to_view(uni, view, uvw);
  }
  else {
    float view_z = volume_z_to_view_z(uni, view, uvw.z);
    vs_P = volume_screen_to_view(uni.uniform_buf.volumes.wininv_stable, view, uvw.xy(), view_z);
  }

  /* Transform to previous camera view space. */
  float3 vs_P_history = transform_point(uni.uniform_buf.volumes.curr_view_to_past_view, vs_P);

  /* View to NDC. */
  float4 hs_P_history = uni.uniform_buf.volumes.history_winmat_stable * float4(vs_P_history, 1.0f);
  if (hs_P_history.w <= 0.0f || any(greaterThan(abs(hs_P_history.xy), float2(hs_P_history.w)))) {
    return float3(-1.0f);
  }
  float3 ndc_P_history = view.perspective_divide(hs_P_history);

  float3 uvw_history;
  uvw_history.xy = view.ndc_to_screen(ndc_P_history.xy());
  uvw_history.z = view_z_to_volume_z(view,
                                     volume_view_depth_get(uni, vs_P_history),
                                     uni.uniform_buf.volumes.history_depth_near,
                                     uni.uniform_buf.volumes.history_depth_far,
                                     uni.uniform_buf.volumes.history_depth_distribution);

  if (uvw_history.z < 0.0f || uvw_history.z > 1.0f) {
    return float3(-1.0f);
  }
  return uvw_history;
}

float volume_phase_function_isotropic()
{
  return 1.0f / (4.0f * M_PI);
}

float volume_phase_function(float3 V, float3 L, float g)
{
  /* Henyey-Greenstein. */
  float cos_theta = clamp(dot(V, L), -1.0f, 1.0f);
  g = clamp(g, -1.0f + 1e-3f, 1.0f - 1e-3f);
  float sqr_g = g * g;
  return (1 - sqr_g) / max(1e-8f, 4.0f * M_PI * pow(1 + sqr_g - 2 * g * cos_theta, 3.0f / 2.0f));
}

SphericalHarmonicL1<float4> volume_phase_function_as_sh_L1(float3 V, float g)
{
  /* Compute rotated zonal harmonic.
   * From Bartlomiej Wronsky
   * "Volumetric Fog: Unified compute shader based solution to atmospheric scattering" page 55
   * SIGGRAPH 2014
   * https://bartwronski.files.wordpress.com/2014/08/bwronski_volumetric_fog_siggraph2014.pdf
   */
  SphericalHarmonicL1<float4> sh;
  sh.L0.M0 = spherical_harmonics::L0_M0_coef(V) * float4(1.0f);
  sh.L1.Mn1 = spherical_harmonics::L1_Mn1_coef(V) * float4(g);
  sh.L1.M0 = spherical_harmonics::L1_M0_coef(V) * float4(g);
  sh.L1.Mp1 = spherical_harmonics::L1_Mp1_coef(V) * float4(g);
  return sh;
}

struct VolumeResolveSample {
  float3 transmittance;
  float3 scattering;

  float3 remove_scattering(float3 color) const
  {
    const float3 epsilon = float3(1.0e-4f);
    return mix(float3(0.0f),
               (color - scattering) / max(transmittance, epsilon),
               greaterThan(transmittance, epsilon));
  }
};

struct UnifiedVolumeData {
  [[resource_table]] eevee::Uniform uniforms;
  [[resource_table]] draw::View views;

  [[sampler(VOLUME_TRANSMITTANCE_TEX_SLOT)]] sampler3D volume_transmittance_tx;
  [[sampler(VOLUME_SCATTERING_TEX_SLOT)]] sampler3D volume_scattering_tx;

  VolumeResolveSample resolve(float3 ndc_P) const
  {
    float3 coord = volume_screen_to_resolve(uniforms, views.get(0), ndc_P);

    /* Volumes objects have the same aliasing problems has shadow maps.
     * To fix this we need a quantization bias (the size of a step in Z) and a slope bias
     * (multiplied by the size of a froxel in 2D). */
    coord.z -= uniforms.uniform_buf.volumes.inv_tex_size.z;
    /* TODO(fclem): Slope bias. */

    VolumeResolveSample volume;
    volume.scattering = texture(volume_scattering_tx, coord).rgb;
    volume.transmittance = texture(volume_transmittance_tx, coord).rgb;
    return volume;
  }
};
