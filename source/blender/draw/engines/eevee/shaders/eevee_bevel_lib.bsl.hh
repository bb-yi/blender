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

/* Screen-space sampling follows Malt's Filters/Bevel.glsl (BNPR). Keep both distance
 * rejection and hard bevel falloff in view-space units. */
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
    /* Vary the kernel across pixels and render samples so edge crossings do not form bands. */
    float sample_index = float(kg.sampling.sampling_buf.sample_index);
    for (int i = 0; i < samples; i++) {
      float2 offset = random::pcg_4d(float4(uv, sample_index, float(i))).xy;
      offset /= max(1.0f, length(offset));
      offset = offset * 2.0f - 1.0f;
      if (!hard) {
        /* Malt's default soft distribution exponent is two. */
        offset *= abs(offset);
      }
      float2 sample_co = float2(center) + 0.5f + offset * pixel_radius;
      if (any(lessThan(sample_co, float2(0))) || any(greaterThanEqual(sample_co, float2(size)))) {
        continue;
      }
      int2 pixel = int2(sample_co);
      if (!include_others && texelFetch(raycast.object_id_tx, pixel, 0).x != center_id) {
        continue;
      }
      float sample_depth = texelFetch(hiz.hiz_tx, pixel, 0).r;
      if (sample_depth >= 1.0f) {
        continue;
      }
      float2 sample_uv = sample_co * texel_size;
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
