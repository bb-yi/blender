/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Composites the denoised path tracing result with the raw radiance for sky pixels.
 */

#pragma once

#include "eevee_gbuffer_types.bsl.hh"
#include "eevee_pathtracing_common.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee::pathtracing {

struct CompositeFragOut {
  [[frag_color(0)]] float4 color;
};

struct CompositeResources {
  [[sampler(0)]] const sampler2D primary_tx;
  [[sampler(1)]] const usampler2DArray header_tx;
  [[sampler(2)]] const sampler2D denoised_tx;
  [[sampler(3)]] const usampler2DArray components_tx;
  [[sampler(4)]] const sampler2D hiz_tx;
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read)]] const PathTracingAux (&in_aux_buf)[];
  [[image(0, read, SFLOAT_16_16_16_16)]] const image2D in_radiance_img;
  [[image(2, read, SFLOAT_16_16_16_16)]] const image2D in_denoised_spec_img;
  [[image(3, read, SFLOAT_16_16_16_16)]] const image2D in_radiance_spec_img;
  [[image(4, read, SFLOAT_16_16_16_16)]] const image2D in_direct_img;
  [[image(5, read, UNORM_8)]] const image2D in_shadow_img;
  [[image(6, read, SFLOAT_32)]] const image2D in_viewz_img;
  [[push_constant]] const float denoising_range;
  [[push_constant]] const float raw_only;
  [[push_constant]] const float debug_view;
  [[push_constant]] const float use_direct;
  [[push_constant]] const float use_diffuse;
  [[push_constant]] const float use_specular;
  [[push_constant]] const float dlss_rcas;
};

float3 pt_rcas_tonemap(float3 c)
{
  float3 cp = max(c, float3(0.0f));
  float m = max(cp.r, max(cp.g, cp.b));
  return cp / (1.0f + m);
}

float3 pt_rcas_inv_tonemap(float3 c)
{
  float3 cp = max(c, float3(0.0f));
  float m = min(max(cp.r, max(cp.g, cp.b)), 0.9999f);
  return cp / max(1.0f - m, 1e-4f);
}

float3 pt_apply_rcas_5tap(float3 e, float3 b, float3 d, float3 f, float3 h, float sharpness)
{
  float3 e_pos = max(e, float3(0.0f));
  if (sharpness <= 1e-4f) {
    return e_pos;
  }
  float3 eb = pt_rcas_tonemap(b);
  float3 ed = pt_rcas_tonemap(d);
  float3 ee = pt_rcas_tonemap(e_pos);
  float3 ef = pt_rcas_tonemap(f);
  float3 eh = pt_rcas_tonemap(h);

  float3 mn = min(ee, min(min(eb, ed), min(ef, eh)));
  float3 mx = max(ee, max(max(eb, ed), max(ef, eh)));
  float3 hit_min = mn / max(4.0f * mx, float3(1e-5f));
  float3 hit_max = (1.0f - mx) / min(4.0f * mn - 4.0f, float3(-1e-5f));
  float3 lobe = max(-hit_min, hit_max);
  float w = clamp(max(lobe.r, max(lobe.g, lobe.b)), -0.1875f, 0.0f) * sharpness;

  float3 res = (ee + (eb + ed + ef + eh) * w) / max(1.0f + 4.0f * w, 1e-4f);
  return max(pt_rcas_inv_tonemap(res), float3(0.0f));
}

float pt_hiz_linear_view_z(float d, float4x4 P)
{
  /* hiz_tx stores reverse_z::read(depth) in [0, 1], and curr_view_to_clip is already
   * converted to Vulkan/DX [0, 1] depth convention. Do NOT remap d to [-1, 1]. */
  const float denom = d * P[2][3] - P[2][2];
  return abs((P[3][2] - d * P[3][3]) / (abs(denom) > 1e-8f ? denom : 1e-8f));
}

bool pt_dlss_same_surface(CompositeResources &srt,
                          int2 n_texel,
                          bool self_surface,
                          bool self_npr,
                          float self_vz)
{
  const gbuffer::Header n_header = gbuffer::Header::from_data(
      texelFetch(srt.header_tx, int3(n_texel, 0), 0).r);
  if ((!n_header.is_empty()) != self_surface || n_header.has_npr_payload() != self_npr) {
    return false;
  }
  if (!self_surface) {
    return true;
  }
  const float nd = texelFetch(srt.hiz_tx, n_texel, 0).r;
  if (nd >= 1.0f - 1e-6f) {
    return false;
  }
  const float n_vz = pt_hiz_linear_view_z(nd, srt.pathtracing_data.curr_view_to_clip);
  return abs(n_vz - self_vz) <= 0.025f * max(self_vz, 0.1f);
}

bool pt_volume_same_layer(CompositeResources &srt,
                          int2 q,
                          int2 trace_extent,
                          int2 extent,
                          bool is_dlss_rr,
                          bool surface,
                          bool npr,
                          float vz)
{
  if (is_dlss_rr) {
    /* RR uses the direct image for its albedo guide. Look up the raster sample
     * used for dithered coverage in gbuf_unpack instead. */
    const float2 uv = (float2(q) + 0.5f) / float2(trace_extent);
    const int2 raster = min(int2(uv * float2(extent)), extent - 1);
    return pt_dlss_same_surface(srt, raster, surface, npr, vz);
  }
  const float depth = imageLoad(srt.in_direct_img, q).a;
  return (depth > 0.0f) == surface && abs(depth - vz) <= 0.015f * max(vz, 0.1f);
}

[[vertex]] void composite_vert([[vertex_id]] const int vert_id, [[position]] float4 &out_pos)
{
  fullscreen_vertex(vert_id, out_pos);
}

[[fragment]] void composite_frag([[frag_coord]] const float4 frag_co,
                                 [[resource_table]] CompositeResources &srt,
                                 [[out]] CompositeFragOut &frag_out)
{
  const int2 texel = int2(frag_co.xy);
  const gbuffer::Header header = gbuffer::Header::from_data(
      texelFetch(srt.header_tx, int3(texel, 0), 0).r);
  const bool surface = !header.is_empty();
  /* The light passes apply these factors separately. Leave emission and coverage alone. */
  const float direct_scale = srt.pathtracing_data.direct_scale;
  const float indirect_scale = srt.pathtracing_data.indirect_scale;
  if (!surface && (srt.pathtracing_data.pad0 & PT_DATA_FLAG_REFRACTION_LAYER) != 0u) {
    frag_out.color = texelFetch(srt.primary_tx, texel, 0);
    return;
  }
  const int2 extent = textureSize(srt.primary_tx, 0).xy;
  const int2 trace_extent = imageSize(srt.in_radiance_img).xy;
  const float2 uv_norm = (float2(texel) + 0.5f) / float2(extent);
  const bool is_dlss_rr = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_DLSS_RR_MODE) != 0u;
  const bool volume = (srt.pathtracing_data.pad0 & (PT_DATA_FLAG_HAS_VOLUMES |
                                                   PT_DATA_FLAG_RASTER_VOLUME)) ==
                      PT_DATA_FLAG_HAS_VOLUMES;
  int2 trace_texel = clamp(
      int2(uv_norm * float2(trace_extent)), int2(0), trace_extent - 1);
  /* The full-resolution coverage sample and the nearest trace sample can hit
   * different layers. Reconstruct the camera medium from the closest ray that
   * terminates on the same layer, including rays that reach the background. */
  const bool scaled = any(notEqual(extent, trace_extent));
  if (scaled && volume && srt.debug_view < 0.5f &&
      (srt.pathtracing_data.pad0 & PT_DATA_FLAG_REFRACTION_LAYER) == 0u &&
      (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_HAS_DEFERRED_ALPHA) != 0u)
  {
    const float vz = surface ?
                         min(pt_hiz_linear_view_z(texelFetch(srt.hiz_tx, texel, 0).r,
                                                  srt.pathtracing_data.curr_view_to_clip),
                             65504.0f) :
                         0.0f;
    const bool npr = header.has_npr_payload();
    const int2 center = trace_texel;
    if (!pt_volume_same_layer(srt, center, trace_extent, extent, is_dlss_rr, surface, npr, vz)) {
      const float2 pos = uv_norm * float2(trace_extent) - 0.5f;
      float best = 1e10f;
      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          const int2 q = clamp(center + int2(dx, dy), int2(0), trace_extent - 1);
          const float2 offset = float2(q) - pos;
          const float dist = dot(offset, offset);
          if (dist < best && any(notEqual(q, center)) &&
              pt_volume_same_layer(srt, q, trace_extent, extent, is_dlss_rr, surface, npr, vz))
          {
            best = dist;
            trace_texel = q;
          }
        }
      }
    }
  }
  const int2 trace_nrd_texel = int2(trace_texel.x, trace_extent.y - 1 - trace_texel.y);
  /* RR reconstructs at unjittered display centers. Sample that plate at the current
   * raster position so coverage, NPR and refraction share a grid until Film resolves it.
   * The denoiser texture is top-down, while the projection shift is bottom-up. */
  const float2 inv_extent = 1.0f / float2(extent);
  const float2 raster_uv = uv_norm - srt.pathtracing_data.curr_jitter * inv_extent;
  const float2 rr_uv = float2(raster_uv.x, 1.0f - raster_uv.y);
  const uint aux_index = uint(trace_texel.y) * uint(trace_extent.x) + uint(trace_texel.x);
  const PathTracingAux aux = srt.in_aux_buf[aux_index];
  const bool is_sc = (aux.emission.w > 1.5f);
  const bool alpha_composed = (aux.emission.w < -0.5f);
  const bool film_transp = (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_FILM_TRANSPARENT) != 0u;
  /* Coverage and pre-shaded strokes belong to the raster sample. RR cannot reconstruct
   * their color from a coarser stochastic coverage mask or a neighboring lit surface. */
  const bool shared_lighting = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_SHARED_LIGHTING) != 0u;
  /* A camera medium attenuates only the unoccluded background. Raster volumes
   * resolve after this pass and already account for their own transparency. */
  const float camera_tr = volume && film_transp ? saturate(aux.emission.w) : 1.0f;
  const bool force_raw = (srt.raw_only != 0.0f) ||
                         ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_RAW_ONLY) != 0u);
  const bool has_deferred_alpha =
      (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_HAS_DEFERRED_ALPHA) != 0u;
  const bool pt_direct_reconstruct =
      is_dlss_rr && !force_raw && srt.debug_view < 0.5f && !film_transp && !shared_lighting &&
      (srt.pathtracing_data.pad0 &
       (PT_DATA_FLAG_NPR_COMPONENTS | PT_DATA_FLAG_REFRACTION_LAYER)) == 0u &&
      (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_DIRECT_RECONSTRUCT) != 0u;
  const bool full_beauty_channels =
      srt.use_direct >= 0.5f && srt.use_diffuse >= 0.5f && srt.use_specular >= 0.5f;
  const bool unlit = header.bin_type(0) == gbuffer::GBUF_UNLIT;
  /* An analytically composited foreground can cover an unlit or empty raster sample.
   * Keep un-peeled raster dithered alpha on the raster plate so RR cannot suppress
   * stochastic coverage; non-alpha sky/unlit stays on the reconstructed plate for
   * silhouette alignment with direct 1:1 Film accumulation. */
  if (srt.debug_view < 0.5f && !is_sc && !alpha_composed && (surface || !volume) &&
      (shared_lighting || header.has_npr_payload() ||
       (!volume && (unlit || !surface) &&
        !(pt_direct_reconstruct && full_beauty_channels && !has_deferred_alpha))))
  {
    const float4 primary = texelFetch(srt.primary_tx, texel, 0);
    float3 radiance = surface ? primary.rgb * srt.use_direct : primary.rgb;
    if (header.has_surface_diffusion()) {
      for (int bin = 0; bin < 3; bin++) [[unroll]] {
        const ClosureType type = gbuffer::mode_to_closure_type(header.bin_type(uchar(bin)));
        if (type != CLOSURE_NONE_ID) {
          const bool diffuse = gbuffer::is_diffuse_family(type);
          radiance += rgb9e5_decode(texelFetch(
              srt.header_tx, int3(texel, GBUF_DIFFUSION_DIRECT_LAYER + bin), 0).r) *
              srt.use_direct * direct_scale;
          radiance += rgb9e5_decode(texelFetch(
              srt.header_tx, int3(texel, GBUF_DIFFUSION_INDIRECT_LAYER + bin), 0).r) *
              (diffuse ? srt.use_diffuse : srt.use_specular) * indirect_scale;
        }
      }
    }
    else if (surface && !unlit) {
      const uint4 light = texelFetch(srt.components_tx, int3(texel, 0), 0);
      radiance += (rgb9e5_decode(light.x) + rgb9e5_decode(light.z)) * srt.use_direct * direct_scale +
                  rgb9e5_decode(light.y) * srt.use_diffuse * indirect_scale +
                  rgb9e5_decode(light.w) * srt.use_specular * indirect_scale;
    }
    if (header.has_npr_payload()) {
      radiance += rgb9e5_decode(texelFetch(
          srt.header_tx, int3(texel, GBUF_NPR_RIM_LAYER), 0).r) * srt.use_direct;
    }
    if (volume && shared_lighting) {
      radiance = radiance * imageLoad(srt.in_direct_img, trace_texel).rgb +
                 srt.in_aux_buf[aux_index].emission.rgb;
    }
    if (!surface && !volume && film_transp) {
      radiance = float3(0.0f);
    }
    frag_out.color = float4(radiance, primary.a * camera_tr);
    return;
  }

  /* DLSS-RR 输入在 pt 侧已乘曝光，输出端统一乘倒数还原物理亮度 1:1 */
  const float dlss_inv_exp = 1.0f / max(srt.pathtracing_data.pt_tuning_f.w, 1e-4f);
  const float4 denoised = is_dlss_rr ? textureLod(srt.denoised_tx, rr_uv, 0.0f) :
                                      texelFetch(srt.denoised_tx, trace_nrd_texel, 0);
  /* Camera coverage belongs to the full-resolution Eevee surface, including holdouts and
   * transparent film. The denoisers use alpha for guides and cannot reconstruct coverage. */
  const float4 primary = texelFetch(srt.primary_tx, texel, 0);
  const float transmittance = primary.a * camera_tr;
  if (is_dlss_rr && srt.debug_view < 0.5f) {
    float3 dlss_rgb;
    if (force_raw) {
      const float3 raw = imageLoad(srt.in_radiance_img, trace_nrd_texel).rgb;
      dlss_rgb = max(raw, float3(0.0f)) * dlss_inv_exp;
    }
    else if (pt_direct_reconstruct) {
      /* OIDN3 outputs un-jittered linear HDR display-center pixels at out_width x out_height.
       * Fetch 1:1 without the -curr_jitter 2x2 bilinear re-shift or RCAS to eliminate double-blur. */
      const int2 display_nrd_texel = int2(texel.x, extent.y - 1 - texel.y);
      const float3 center_rgb = texelFetch(srt.denoised_tx, display_nrd_texel, 0).rgb;
      dlss_rgb = max(center_rgb, float3(0.0f)) * dlss_inv_exp;
    }
    else {
      const float self_d = texelFetch(srt.hiz_tx, texel, 0).r;
      const float self_vz = surface ?
                                pt_hiz_linear_view_z(self_d, srt.pathtracing_data.curr_view_to_clip) :
                                0.0f;
      const bool self_npr = header.has_npr_payload();
      const float2 rr_px_f = rr_uv * float2(extent) - 0.5f;
      const int2 b0 = int2(floor(rr_px_f));
      const float2 fr = clamp(rr_px_f - float2(b0), float2(0.0f), float2(1.0f));
      float3 acc = float3(0.0f);
      float w_sum = 0.0f;
      for (int dy = 0; dy <= 1; dy++) {
        for (int dx = 0; dx <= 1; dx++) {
          const int2 q = clamp(b0 + int2(dx, dy), int2(0), extent - 1);
          const int2 q_raster = clamp(
              int2(round(float2(q.x, extent.y - 1 - q.y) + srt.pathtracing_data.curr_jitter)),
              int2(0),
              extent - 1);
          if (pt_dlss_same_surface(srt, q_raster, surface, self_npr, self_vz)) {
            const float bil_w = ((dx == 0) ? (1.0f - fr.x) : fr.x) *
                                ((dy == 0) ? (1.0f - fr.y) : fr.y);
            acc += texelFetch(srt.denoised_tx, q, 0).rgb * bil_w;
            w_sum += bil_w;
          }
        }
      }
      const float3 center_rgb = (w_sum > 1e-5f) ?
                                    (acc / w_sum) :
                                    texelFetch(srt.denoised_tx,
                                               clamp(int2(round(rr_px_f)), int2(0), extent - 1),
                                               0)
                                        .rgb;
      if (srt.dlss_rcas > 1e-4f) {
        const float2 dx = float2(inv_extent.x, 0.0f);
        const float2 dy = float2(0.0f, inv_extent.y);
        const float3 rc_b = pt_dlss_same_surface(
                                srt, clamp(texel + int2(0, 1), int2(0), extent - 1), surface, self_npr, self_vz) ?
                                textureLod(srt.denoised_tx, rr_uv - dy, 0.0f).rgb :
                                center_rgb;
        const float3 rc_d = pt_dlss_same_surface(
                                srt, clamp(texel + int2(-1, 0), int2(0), extent - 1), surface, self_npr, self_vz) ?
                                textureLod(srt.denoised_tx, rr_uv - dx, 0.0f).rgb :
                                center_rgb;
        const float3 rc_f = pt_dlss_same_surface(
                                srt, clamp(texel + int2(1, 0), int2(0), extent - 1), surface, self_npr, self_vz) ?
                                textureLod(srt.denoised_tx, rr_uv + dx, 0.0f).rgb :
                                center_rgb;
        const float3 rc_h = pt_dlss_same_surface(
                                srt, clamp(texel + int2(0, -1), int2(0), extent - 1), surface, self_npr, self_vz) ?
                                textureLod(srt.denoised_tx, rr_uv + dy, 0.0f).rgb :
                                center_rgb;
        dlss_rgb = pt_apply_rcas_5tap(center_rgb, rc_b, rc_d, rc_f, rc_h, srt.dlss_rcas) *
                   dlss_inv_exp;
      }
      else {
        dlss_rgb = max(center_rgb, float3(0.0f)) * dlss_inv_exp;
      }
    }
    if (is_sc && film_transp) {
      const float sc_tr = clamp(dot(dlss_rgb, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f, 1.0f);
      const float3 sc_bounce = max(aux.psr_throughput.rgb, float3(0.0f));
      frag_out.color = float4(sc_bounce, sc_tr);
      return;
    }
    if (!surface && film_transp && !is_sc) {
      if (!volume) {
        dlss_rgb = float3(0.0f);
      }
      else {
        const float3 raw_bg = imageLoad(srt.in_radiance_img, trace_nrd_texel).rgb;
        if (max(max(raw_bg.r, raw_bg.g), raw_bg.b) <= 1e-6f &&
            max(max(aux.emission.r, aux.emission.g), aux.emission.b) <= 1e-6f)
        {
          dlss_rgb = float3(0.0f);
        }
      }
    }
    if (surface && (film_transp || volume)) {
      const float3 camera_emission_tr = aux.diff_factor.rgb;
      dlss_rgb += pt_safe_linear_rgb(primary.rgb) * camera_emission_tr * srt.use_direct;
    }
    if (volume && !is_sc) {
      dlss_rgb += rgb9e5_decode(floatBitsToUint(aux.diff_factor.w));
    }
    frag_out.color = float4(pt_safe_linear_rgb(dlss_rgb), clamp(transmittance, 0.0f, 1.0f));
    return;
  }

  const float4 raw = imageLoad(srt.in_radiance_img, trace_nrd_texel);
  const float4 raw_spec = imageLoad(srt.in_radiance_spec_img, trace_nrd_texel);
  const float4 denoised_spec = imageLoad(srt.in_denoised_spec_img, trace_nrd_texel);
  const float3 diff_factor = pt_safe_linear_rgb(aux.diff_factor.rgb);
  const float3 spec_factor = pt_safe_linear_rgb(aux.spec_factor.rgb);
  const float3 direct_emission = pt_safe_linear_rgb(aux.emission.rgb);
  const float4 direct = imageLoad(srt.in_direct_img, trace_texel);
  const float viewz = imageLoad(srt.in_viewz_img, trace_nrd_texel).r;
  const bool center_raw = force_raw || abs(viewz) >= srt.denoising_range;
  if (srt.debug_view > 0.5f) {
    float3 debug_color = float3(0.0f);
    const float mode = srt.debug_view;
    if (is_dlss_rr) {
      // DLSS-RR 下模式 6 (SpecHitDist) 与模式 8+ (Direct/Guide) 均已在 Slang 写入 raw 通道，
      // 避免去读取绑定给 NRD SIGMA 的 UNORM_8 阴影贴图
      if (mode < 1.5f) {
        debug_color = denoised.rgb * dlss_inv_exp;
      }
      else if (mode < 2.5f) {
        debug_color = imageLoad(srt.in_direct_img, trace_nrd_texel).rgb;
      }
      else if (mode < 3.5f) {
        debug_color = raw.rgb * dlss_inv_exp;
      }
      else if (mode < 4.5f) {
        debug_color = raw_spec.rgb;
      }
      else if (mode >= 5.5f && mode < 6.5f) {
        debug_color = raw.rgb;
      }
      else if (mode >= 7.5f) {
        debug_color = raw.rgb;
      }
      else {
        debug_color = denoised.rgb * dlss_inv_exp;
      }
      frag_out.color = float4(debug_color, 0.0f);
      return;
    }
    if (mode < 1.5f) {
      debug_color = pt_safe_linear_rgb(denoised.rgb) * diff_factor;
    }
    else if (mode < 2.5f) {
      debug_color = pt_safe_linear_rgb(denoised_spec.rgb) * spec_factor;
    }
    else if (mode < 3.5f) {
      debug_color = pt_safe_linear_rgb(raw.rgb) * diff_factor;
    }
    else if (mode < 4.5f) {
      debug_color = pt_safe_linear_rgb(raw_spec.rgb) * spec_factor;
    }
    else if (mode < 5.5f) {
      const float hd = max(raw.a, 0.0f);
      debug_color = float3(hd / (hd + 1.0f));
    }
    else if (mode < 6.5f) {
      const float hd = max(raw_spec.a, 0.0f);
      debug_color = float3(hd / (hd + 1.0f));
    }
    else if (mode < 7.5f) {
      debug_color = pt_safe_linear_rgb(denoised.rgb) * diff_factor +
                    pt_safe_linear_rgb(denoised_spec.rgb) * spec_factor;
    }
    else if (mode < 8.5f) {
      debug_color = direct.rgb + direct_emission;
    }
    else {
      debug_color = direct.rgb;
    }
    frag_out.color = float4(debug_color, 0.0f);
    return;
  }

  /* NRD 低分辨率追踪时做 2x2 深度感知双边上采样，消除 50%/67% 模式下的硬锯齿 */
  float3 composed_diff;
  float3 composed_spec;
  float3 upsampled_direct;
  float3 upsampled_emission;

  const bool effective_sky = !surface && !volume && !alpha_composed;
  const bool split_world_sun = srt.pathtracing_data.world_env_params.w > 0.0f;
  bool use_center = !scaled;
  if (scaled) {
    const float2 fpos = uv_norm * float2(trace_extent) - 0.5f;
    const int2 b0 = clamp(int2(floor(fpos)), int2(0), trace_extent - 1);
    const float2 fr = clamp(fpos - float2(b0), float2(0.0f), float2(1.0f));
    const float self_d = texelFetch(srt.hiz_tx, texel, 0).r;
    /* Reconstruct coverage on the raster surface. Different rays through one
     * pane of glass can have unrelated virtual depths and guide albedos. */
    const bool ref_sky = !surface;
    const float vz_ref = ref_sky ? 0.0f :
                                   min(pt_hiz_linear_view_z(
                                           self_d, srt.pathtracing_data.curr_view_to_clip),
                                       65504.0f);
    const bool transmission = header.has_transmission();

    float w_sum = 0.0f;
    float3 acc_diff = float3(0.0f);
    float3 acc_spec = float3(0.0f);
    float3 acc_dir = float3(0.0f);
    float3 acc_emis = float3(0.0f);

    for (int dy = 0; dy <= 1; dy++) {
      for (int dx = 0; dx <= 1; dx++) {
        const int2 st = clamp(b0 + int2(dx, dy), int2(0), trace_extent - 1);
        const int2 st_nrd = int2(st.x, trace_extent.y - 1 - st.y);
        const float4 st_direct = imageLoad(srt.in_direct_img, st);
        if ((st_direct.a == 0.0f) != ref_sky) {
          continue;
        }
        const float vz_rel = abs(st_direct.a - vz_ref) / max(vz_ref, 0.1f);
        if (vz_rel > 0.015f) {
          continue;
        }
        const uint st_aux_idx = uint(st.y) * uint(trace_extent.x) + uint(st.x);
        const PathTracingAux st_aux = srt.in_aux_buf[st_aux_idx];
        const float alb_dist = dot(abs(st_aux.diff_factor.rgb - diff_factor), float3(1.0f));
        const float bil_w = ((dx == 0) ? (1.0f - fr.x) : fr.x) *
                            ((dy == 0) ? (1.0f - fr.y) : fr.y);
        const float w = bil_w * exp(-vz_rel * 80.0f - (transmission ? 0.0f : alb_dist * 4.0f));
        if (w <= 1e-6f) {
          continue;
        }

        /* NRD skips distant virtual hits, including reflections on nearby surfaces. */
        const bool st_raw = force_raw ||
                            abs(imageLoad(srt.in_viewz_img, st_nrd).r) >= srt.denoising_range;
        const float3 st_diff_src = st_raw ?
                                       imageLoad(srt.in_radiance_img, st_nrd).rgb :
                                       texelFetch(srt.denoised_tx, st_nrd, 0).rgb;
        const float3 st_spec_src = st_raw ?
                                       imageLoad(srt.in_radiance_spec_img, st_nrd).rgb :
                                       imageLoad(srt.in_denoised_spec_img, st_nrd).rgb;
        const float st_sh_p = st_raw ? 1.0f : imageLoad(srt.in_shadow_img, st_nrd).r;
        const float st_shadow = (isnan(st_sh_p) || isinf(st_sh_p)) ?
                                    1.0f :
                                    clamp(st_sh_p * st_sh_p, 0.0f, 1.0f);
        /* 关键修复：sun_fraction 必须按邻域样本各自乘完阴影再混合！ */
        const float sun_weight = split_world_sun ? 0.0f : clamp(st_aux.diff_factor.a, 0.0f, 1.0f);
        const float3 st_dir_lit = pt_safe_linear_rgb(st_direct.rgb) * mix(1.0f, st_shadow, sun_weight);
        const float3 st_diff_fac = pt_safe_linear_rgb(st_aux.diff_factor.rgb);
        const float3 st_spec_fac = pt_safe_linear_rgb(st_aux.spec_factor.rgb);

        acc_diff += pt_safe_linear_rgb(pt_safe_linear_rgb(st_diff_src) * st_diff_fac) * w;
        if (split_world_sun) {
          acc_diff += rgb9e5_decode(floatBitsToUint(st_aux.diff_factor.w)) * w;
        }
        acc_spec += pt_safe_linear_rgb(pt_safe_linear_rgb(st_spec_src) * st_spec_fac) * w;
        acc_dir += pt_safe_linear_rgb(st_dir_lit) * w;
        acc_emis += pt_safe_linear_rgb(st_aux.emission.rgb) * w;
        w_sum += w;
      }
    }

    if (w_sum > 1e-6f) {
      const float inv_w = 1.0f / w_sum;
      composed_diff = pt_safe_linear_rgb(acc_diff * inv_w);
      composed_spec = pt_safe_linear_rgb(acc_spec * inv_w);
      upsampled_direct = pt_safe_linear_rgb(acc_dir * inv_w);
      upsampled_emission = pt_safe_linear_rgb(acc_emis * inv_w);
    }
    else if (shared_lighting && ref_sky && volume && direct.a > 0.0f) {
      /* No sky tap survived the depth test. The center holds a surface segment,
       * whose direct buffer stores RGB camera throughput, not light. */
      const float3 segment = pt_safe_linear_rgb(primary.rgb) * direct.rgb + direct_emission;
      frag_out.color = float4(pt_safe_linear_rgb(segment), clamp(transmittance, 0.0f, 1.0f));
      return;
    }
    else {
      use_center = true;
    }
  }
  if (use_center) {
    composed_diff = pt_safe_linear_rgb(
        pt_safe_linear_rgb(center_raw ? raw.rgb : denoised.rgb) * diff_factor);
    if (split_world_sun) {
      composed_diff += rgb9e5_decode(floatBitsToUint(aux.diff_factor.w));
    }
    composed_spec = pt_safe_linear_rgb(
        pt_safe_linear_rgb(center_raw ? raw_spec.rgb : denoised_spec.rgb) *
        spec_factor);
    const float shadow_packed = imageLoad(srt.in_shadow_img, trace_nrd_texel).r;
    const float sh_c = (center_raw || isnan(shadow_packed) || isinf(shadow_packed)) ?
                           1.0f :
                           clamp(shadow_packed * shadow_packed, 0.0f, 1.0f);
    const float sun_weight = split_world_sun ? 0.0f : clamp(aux.diff_factor.a, 0.0f, 1.0f);
    upsampled_direct = pt_safe_linear_rgb(direct.rgb) * mix(1.0f, sh_c, sun_weight);
    upsampled_emission = direct_emission;
  }

  float3 radiance = float3(0.0f);
  if (srt.use_diffuse != 0.0f) {
    radiance += composed_diff * (effective_sky ? 1.0f : indirect_scale);
  }
  if (srt.use_specular != 0.0f) {
    radiance += composed_spec * indirect_scale;
  }
  if (srt.use_direct != 0.0f) {
    radiance += upsampled_direct * direct_scale + upsampled_emission;
  }
  radiance = pt_safe_linear_rgb(radiance);

  if (is_sc && film_transp) {
    const float sc_tr = clamp(dot(composed_diff, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f, 1.0f);
    const float3 sc_bounce = pt_safe_linear_rgb(composed_spec);
    frag_out.color = float4(sc_bounce, sc_tr);
    return;
  }

  if (!surface && film_transp && !is_sc) {
    if (!volume) {
      radiance = float3(0.0f);
    }
    else {
      const float3 raw_bg = pt_safe_linear_rgb(raw.rgb);
      if (max(max(raw_bg.r, raw_bg.g), raw_bg.b) <= 1e-6f &&
          max(max(aux.emission.r, aux.emission.g), aux.emission.b) <= 1e-6f)
      {
        radiance = float3(0.0f);
      }
    }
  }

  frag_out.color = float4(pt_safe_linear_rgb(radiance), clamp(transmittance, 0.0f, 1.0f));
}

PipelineGraphic composite(composite_vert, composite_frag);

}  // namespace eevee::pathtracing
