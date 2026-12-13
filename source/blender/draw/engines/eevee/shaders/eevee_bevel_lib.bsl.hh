/* SPDX-FileCopyrightText: 2019 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_nodetree_lib.bsl.hh"
#include "gpu_shader_math_base.bsl.hh"

float3 bevel_normalize_or(float3 value, float3 fallback)
{
  float len_sq = dot(value, value);
  return (len_sq > 1e-8f) ? value * inversesqrt(len_sq) : fallback;
}

/* Screen-space soft and hard profiles inspired by Malt's Filters/Bevel.glsl (BNPR).
 * Use a symmetric, stratified disk for stable single-sample previews. Distances for
 * both rejection and hard bevel falloff are in view-space units. */
void bevel_eval([[resource_table]] KernelGlobals &kg,
                ShadingData &sd,
                float radius,
                float3 N,
                int samples,
                bool hard,
                bool include_others,
                float3 &result)
{
  float3 base_normal = bevel_normalize_or(sd.N, sd.Ng);
  float3 ref_normal = bevel_normalize_or(N, base_normal);
  result = ref_normal;

#if defined(GPU_FRAGMENT_SHADER) && \
    (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(NPR_SHADER)) && defined(MAT_RAYCAST)
  if (kg.pipe.use_raycast) [[static_branch]] {
    [[resource_table]] const eevee::Raycast &raycast = kg.raycast;
    [[resource_table]] const eevee::HiZ &hiz = kg.hiz;
    int2 size = textureSize(raycast.object_id_tx, 0);
    int2 center = int2(sd.frag_co.xy);
    if (radius <= 1e-8f || any(lessThan(center, int2(0))) || any(greaterThanEqual(center, size))) {
      return;
    }

    /* Hi-Z can be padded. Fetch all three buffers at the same integer texel. */
    float depth = texelFetch(hiz.hiz_tx, center, 0).r;
    if (depth >= 1.0f) {
      return;
    }
    float2 texel_size = 1.0f / float2(size);
    float2 uv = (float2(center) + 0.5f) * texel_size;
    const ViewMatrices view = kg.view_matrices_get(sd);
    float3 center_vP = view.point_screen_to_view(float3(uv, depth));
    float w = view.winmat[2][3] * center_vP.z + view.winmat[3][3];
    float2 scale = abs(float2(view.winmat[0][0], view.winmat[1][1]));
    float2 pixel_radius = scale * float2(size) * (0.5f * radius / max(abs(w), 1e-8f));
    if (max(pixel_radius.x, pixel_radius.y) < 1.0f) {
      return;
    }

    uint center_id = texelFetch(raycast.object_id_tx, center, 0).x;
    float3 center_N = texelFetch(raycast.prepass_normal_tx, center, 0).xyz * 2.0f - 1.0f;
    center_N = bevel_normalize_or(center_N, base_normal);
    float3 normal_sum = center_N;
    float3 closest_N = center_N;
    float closest_sq = radius * radius;
    /* Fourfold rotational symmetry. Four samples on the node give 32 taps. */
    int strata = clamp(samples * 2, 4, 32);
    for (int i = 0; i < strata; i++) {
      float angle = float(i) * 2.39996323f;
      float r = (float(i) + 0.5f) / float(strata);
      float2 dir = float2(cos(angle), sin(angle));
      for (int j = 0; j < 4; j++) {
        float2 offset = dir * r * pixel_radius;
        dir = float2(-dir.y, dir.x);
        int2 pixel = center + int2(round(offset));
        if (any(lessThan(pixel, int2(0))) || any(greaterThanEqual(pixel, size))) {
          continue;
        }
        if (!include_others && texelFetch(raycast.object_id_tx, pixel, 0).x != center_id) {
          continue;
        }
        float sample_depth = texelFetch(hiz.hiz_tx, pixel, 0).r;
        if (sample_depth >= 1.0f) {
          continue;
        }
        float2 sample_uv = (float2(pixel) + 0.5f) * texel_size;
        float3 delta = view.point_screen_to_view(float3(sample_uv, sample_depth)) - center_vP;
        float distance_sq = dot(delta, delta);
        if (distance_sq >= closest_sq) {
          continue;
        }
        float3 sample_N = texelFetch(raycast.prepass_normal_tx, pixel, 0).xyz * 2.0f - 1.0f;
        sample_N = bevel_normalize_or(sample_N, center_N);
        if (!hard) {
          normal_sum += sample_N;
        }
        else if (dot(center_N, sample_N) <= 0.75f) {
          closest_sq = distance_sq;
          closest_N = sample_N;
        }
      }
    }
    if (hard) {
      float influence = 1.0f - sqrt(closest_sq) / radius;
      float3 bisector = bevel_normalize_or(center_N + closest_N, center_N);
      normal_sum = mix(center_N, bisector, influence);
    }
    float3 rounded = bevel_normalize_or(normal_sum, center_N);
    /* Apply only the bevel delta so linked normal maps and back faces keep their orientation. */
    float orientation = dot(center_N, base_normal) < 0.0f ? -1.0f : 1.0f;
    result = bevel_normalize_or(ref_normal + orientation * (rounded - center_N), ref_normal);
  }
#endif
}
