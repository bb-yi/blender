/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Full-resolution post-composite temporal anti-aliasing for path tracing sequence renders.
 * Runs on combined_tx after denoiser composition and NPR outlines so silhouettes, thin wires,
 * particles, and non-reconstructed NPR surfaces converge smoothly across frames.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_raytrace_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_velocity_shared.hh"

namespace eevee::pathtracing {

struct TaaResources {
  [[uniform(1)]] const SequenceTaaData &taa_data;
  [[sampler(0)]] const sampler2D in_color_tx;
  [[sampler(1)]] const sampler2D in_history_tx;
  [[sampler(2)]] const sampler2D in_depth_tx;
  [[sampler(3)]] const sampler2D in_vector_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
  [[push_constant]] const bool history_valid;
  [[push_constant]] const float2 jitter_delta;
  [[push_constant]] const float min_blend;
  [[push_constant]] const float2 velocity_scale;
  [[push_constant]] const bool use_deform_mv;
};

float3 taa_safe_linear_rgb(float3 c)
{
  if (any(isnan(c)) || any(isinf(c))) {
    return float3(0.0f);
  }
  return clamp(c, float3(0.0f), float3(65504.0f));
}

float taa_luma(float3 c)
{
  return dot(max(c, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f));
}

float3 taa_tonemap(float3 c)
{
  float3 p = max(c, float3(0.0f));
  return p / (1.0f + taa_luma(p));
}

float3 taa_inv_tonemap(float3 c)
{
  float3 p = max(c, float3(0.0f));
  float l = min(taa_luma(p), 0.9999f);
  return p / max(1.0f - l, 1e-4f);
}

float3 taa_rgb_to_ycocg(float3 c)
{
  float co = c.r - c.b;
  float t = c.b + co * 0.5f;
  float cg = c.g - t;
  float y = t + cg * 0.5f;
  return float3(y, co, cg);
}

float3 taa_ycocg_to_rgb(float3 ycocg)
{
  float t = ycocg.x - ycocg.z * 0.5f;
  float g = ycocg.z + t;
  float b = t - ycocg.y * 0.5f;
  float r = b + ycocg.y;
  return max(float3(r, g, b), float3(0.0f));
}

float3 taa_clip_aabb(float3 aabb_min, float3 aabb_max, float3 q, float3 p)
{
  float3 center = 0.5f * (aabb_max + aabb_min);
  float3 extents = max(0.5f * (aabb_max - aabb_min), float3(1e-6f));
  float3 v_clip = q - center;
  float3 v_unit = abs(v_clip / extents);
  float ma_unit = max(v_unit.x, max(v_unit.y, v_unit.z));
  if (ma_unit > 1.0f) {
    return center + v_clip / ma_unit;
  }
  return q;
}

/* Sharp 5-tap Catmull-Rom history filter (RGBA) clamped to its 2x2 bilinear bounds to avoid ringing. */
float4 taa_sample_history_catmull_rom(sampler2D tex, float2 uv, int2 extent)
{
  float2 f_extent = float2(extent);
  float2 inv_extent = 1.0f / f_extent;
  float2 sample_pos = uv * f_extent;
  float2 tex_pos1 = floor(sample_pos - 0.5f) + 0.5f;
  float2 f = sample_pos - tex_pos1;

  float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
  float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
  float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
  float2 w3 = f * f * (-0.5f + 0.5f * f);

  float2 w12 = w1 + w2;
  float2 offset12 = w2 / max(w12, float2(1e-5f));

  float2 uv0 = clamp((tex_pos1 - 1.0f) * inv_extent, inv_extent * 0.5f, 1.0f - inv_extent * 0.5f);
  float2 uv3 = clamp((tex_pos1 + 2.0f) * inv_extent, inv_extent * 0.5f, 1.0f - inv_extent * 0.5f);
  float2 uv12 = clamp((tex_pos1 + offset12) * inv_extent, inv_extent * 0.5f, 1.0f - inv_extent * 0.5f);

  float4 c10 = max(textureLod(tex, float2(uv12.x, uv0.y), 0.0f), float4(0.0f));
  float4 c01 = max(textureLod(tex, float2(uv0.x, uv12.y), 0.0f), float4(0.0f));
  float4 c11 = max(textureLod(tex, float2(uv12.x, uv12.y), 0.0f), float4(0.0f));
  float4 c21 = max(textureLod(tex, float2(uv3.x, uv12.y), 0.0f), float4(0.0f));
  float4 c12 = max(textureLod(tex, float2(uv12.x, uv3.y), 0.0f), float4(0.0f));

  float w_sum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  float4 cr = (c10 * (w12.x * w0.y) + c01 * (w0.x * w12.y) + c11 * (w12.x * w12.y) +
               c21 * (w3.x * w12.y) + c12 * (w12.x * w3.y)) /
              max(w_sum, 1e-5f);

  int2 b0 = clamp(int2(floor(sample_pos - 0.5f)), int2(0), extent - 1);
  int2 b1 = min(b0 + int2(1, 1), extent - 1);
  float4 n00 = max(texelFetch(tex, b0, 0), float4(0.0f));
  float4 n10 = max(texelFetch(tex, int2(b1.x, b0.y), 0), float4(0.0f));
  float4 n01 = max(texelFetch(tex, int2(b0.x, b1.y), 0), float4(0.0f));
  float4 n11 = max(texelFetch(tex, b1, 0), float4(0.0f));
  float4 b_min = min(min(n00, n10), min(n01, n11));
  float4 b_max = max(max(n00, n10), max(n01, n11));
  return float4(clamp(cr.rgb, b_min.rgb, b_max.rgb),
                saturate(clamp(cr.a, b_min.a, b_max.a)));
}

[[compute, local_size(8, 8, 1)]] void taa_comp(
    [[global_invocation_id]] const uint3 gid,
    [[resource_table]] TaaResources &srt,
    [[resource_table]] const draw::View &views)
{
  const int2 extent = imageSize(srt.out_color_img).xy;
  const int2 px = int2(gid.xy);
  if (any(greaterThanEqual(px, extent))) {
    return;
  }

  const float4 curr = texelFetch(srt.in_color_tx, px, 0);
  const float3 curr_rgb = taa_safe_linear_rgb(curr.rgb);
  const float curr_a = saturate(isnan(curr.a) || isinf(curr.a) ? 0.0f : curr.a);

  if (!srt.history_valid) {
    imageStore(srt.out_color_img, px, float4(curr_rgb, curr_a));
    return;
  }

  /* 3x3 Karis-weighted YCoCg statistics + closest reverse-Z depth velocity dilation. */
  float max_d = -1.0f;
  int2 closest_px = px;
  float3 m1 = float3(0.0f);
  float3 m2 = float3(0.0f);
  float w_sum = 0.0f;
  float3 box_min = float3(1.0e20f);
  float3 box_max = float3(-1.0e20f);
  float a_min = 1.0f;
  float a_max = 0.0f;

  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int2 q = clamp(px + int2(dx, dy), int2(0), extent - 1);
      float d = texelFetch(srt.in_depth_tx, q, 0).r;
      if (d > max_d) {
        max_d = d;
        closest_px = q;
      }
      float4 s = texelFetch(srt.in_color_tx, q, 0);
      float3 c = taa_safe_linear_rgb(s.rgb);
      float sa = saturate(isnan(s.a) || isinf(s.a) ? 0.0f : s.a);
      float3 tm = taa_tonemap(c);
      float3 yc = taa_rgb_to_ycocg(tm);
      float w = 1.0f / (1.0f + taa_luma(c));
      m1 += yc * w;
      m2 += yc * yc * w;
      w_sum += w;
      box_min = min(box_min, yc);
      box_max = max(box_max, yc);
      a_min = min(a_min, sa);
      a_max = max(a_max, sa);
    }
  }
  float inv_w = 1.0f / max(w_sum, 1e-6f);
  float3 mean = m1 * inv_w;
  float3 variance = max(m2 * inv_w - mean * mean, float3(0.0f));
  float3 sigma = sqrt(variance);
  const float local_contrast = max(box_max.x - box_min.x, 0.0f);
  const float gamma = mix(1.25f, 1.85f, smoothstep(0.05f, 0.30f, local_contrast));
  float3 cmin = max(box_min, mean - gamma * sigma);
  float3 cmax = min(box_max, mean + gamma * sigma);

  /* Compute bottom-up pixel motion (previous_px - current_px). */
  const float2 f_extent = float2(extent);
  const float2 inv_extent = 1.0f / f_extent;
  float2 mv_px = float2(0.0f);
  const float4 vp = texelFetch(srt.in_vector_tx, closest_px, 0);
  const bool prev_valid = srt.use_deform_mv && srt.velocity_scale.x != 0.0f &&
                          vp.x != VELOCITY_INVALID && !any(isnan(vp.xy)) && !any(isinf(vp.xy));
  if (prev_valid) {
    /* vector_tx stores bottom-up NDC-scaled deltas; gbuf_unpack flips Y for NRD top-down. */
    mv_px = vp.xy * srt.velocity_scale.x * 100.0f * f_extent;
  }
  else {
    const ViewMatrices view = views.get(0);
    const float2 cuv_d = (float2(closest_px) + 0.5f) * inv_extent;
    float3 wp;
    if (max_d > 0.0f) {
      wp = view.point_screen_to_world(float3(cuv_d, reverse_z::read(max_d)));
    }
    else {
      const float3 ro = view.point_screen_to_world(float3(cuv_d, 0.0f));
      const float3 far_wp = view.point_screen_to_world(float3(cuv_d, 1.0f));
      const float3 dir_raw = far_wp - ro;
      const float3 sky_dir = (dot(dir_raw, dir_raw) > 1e-12f) ? normalize(dir_raw) :
                                                                 float3(0.0f, 0.0f, -1.0f);
      wp = ro + sky_dir * 1.0e4f;
    }
    const float4 prev_c = srt.taa_data.prev_view_to_clip *
                          (srt.taa_data.prev_world_to_view * float4(wp, 1.0f));
    const float4 curr_c = srt.taa_data.curr_view_to_clip *
                          (srt.taa_data.curr_world_to_view * float4(wp, 1.0f));
    if (prev_c.w > 1e-6f && curr_c.w > 1e-6f) {
      float2 puv = prev_c.xy / prev_c.w * 0.5f + 0.5f;
      float2 cuv = curr_c.xy / curr_c.w * 0.5f + 0.5f;
      mv_px = (puv - cuv) * f_extent;
    }
    else {
      imageStore(srt.out_color_img, px, float4(curr_rgb, curr.a));
      return;
    }
  }

  const float2 prev_px = float2(px) + 0.5f + mv_px + srt.jitter_delta;
  const bool in_screen = (prev_px.x >= 0.0f && prev_px.y >= 0.0f &&
                          prev_px.x < f_extent.x && prev_px.y < f_extent.y);
  if (!in_screen) {
    imageStore(srt.out_color_img, px, float4(curr_rgb, curr.a));
    return;
  }

  float2 prev_uv = prev_px * inv_extent;
  float4 hist_rgba = taa_sample_history_catmull_rom(srt.in_history_tx, prev_uv, extent);
  float3 hist_rgb = taa_safe_linear_rgb(hist_rgba.rgb);
  float hist_a = saturate(isnan(hist_rgba.a) || isinf(hist_rgba.a) ? curr_a : hist_rgba.a);
  float3 hist_tm = taa_tonemap(hist_rgb);
  float3 hist_yc = taa_rgb_to_ycocg(hist_tm);
  float3 curr_tm = taa_tonemap(curr_rgb);
  float3 curr_yc = taa_rgb_to_ycocg(curr_tm);

  float3 clipped_yc = taa_clip_aabb(cmin, cmax, hist_yc, mean);
  float clipped_a = clamp(hist_a, a_min, a_max);
  /* Distinguish genuine lighting/shadow shifts (history leaves the 3x3 neighborhood on a flat
   * surface) from high-contrast silhouette edges where 1spp jitter flips coverage every frame. */
  float out_of_box = max(max(cmin.x - hist_yc.x, hist_yc.x - cmax.x), 0.0f);
  float shadow_boost = smoothstep(0.04f, 0.22f, out_of_box) *
                       (1.0f - 0.65f * smoothstep(0.15f, 0.45f, local_contrast)) * 0.60f;
  float motion_boost = saturate(length(mv_px) * 0.015f) * 0.12f;
  float alpha = clamp(srt.min_blend + motion_boost + shadow_boost, srt.min_blend, 0.78f);
  float3 blended_tm = taa_ycocg_to_rgb(mix(clipped_yc, curr_yc, alpha));
  float3 out_rgb = taa_safe_linear_rgb(taa_inv_tonemap(blended_tm));
  float out_a = saturate(mix(clipped_a, curr_a, alpha));

  imageStore(srt.out_color_img, px, float4(out_rgb, out_a));
}

PipelineCompute taa(taa_comp);

}  // namespace eevee::pathtracing
