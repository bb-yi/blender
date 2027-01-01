/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Composites the denoised path tracing result with the raw radiance for sky pixels.
 */

#pragma once

#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_pathtracing_common.bsl.hh"
#include "eevee_volume_lib.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee::pathtracing {

struct CompositeFragOut {
  [[frag_color(0)]] float4 color;
};

struct CompositeResources {
  [[sampler(0)]] const sampler2D primary_tx;
  [[sampler(1)]] const sampler2D refraction_background_tx;
  [[sampler(2)]] const sampler2D denoised_tx;
  [[sampler(3)]] const usampler2DArray components_tx;
  [[sampler(4)]] const sampler2D hiz_tx;
  [[sampler(5)]] const sampler2D nrd_normal_roughness_tx;
  [[sampler(6)]] const sampler2D transmission_tx;
  [[sampler(7)]] const usampler2D fallback_mask_tx;
  [[uniform(4)]] const PathTracingData &pathtracing_data;
  [[storage(0, read)]] const PathTracingAux (&in_aux_buf)[];
  [[storage(1, read)]] const PrimarySurfaceRecord (&in_primary_surface_buf)[];
  [[image(0, read, SFLOAT_16_16_16_16)]] const image2D in_radiance_img;
  [[image(2, read, SFLOAT_16_16_16_16)]] const image2D in_denoised_spec_img;
  [[image(3, read, SFLOAT_16_16_16_16)]] const image2D in_radiance_spec_img;
  [[image(4, read, SFLOAT_16_16_16_16)]] const image2D in_direct_img;
  [[image(5, read, UNORM_8)]] const image2D in_shadow_img;
  [[image(6, read, SFLOAT_32)]] const image2D in_viewz_img;
  [[image(7, read, SFLOAT_16_16_16_16)]] const image2D in_denoised_diff_sh1_img;
  [[image(1, read, SFLOAT_16_16_16_16)]] const image2D in_denoised_spec_sh1_img;
  [[push_constant]] const float denoising_range;
  [[push_constant]] const float raw_only;
  [[push_constant]] const float debug_view;
  [[push_constant]] const float use_direct;
  [[push_constant]] const float use_diffuse;
  [[push_constant]] const float use_specular;
  [[push_constant]] const float dlss_rcas;
  [[push_constant]] const bool background_resolved;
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
                          float self_vz,
                          bool check_trans = false,
                          bool self_trans = false)
{
  const gbuffer::Header n_header = gbuffer::read_header(n_texel);
  if ((!n_header.is_empty()) != self_surface || n_header.has_npr_payload() != self_npr) {
    return false;
  }
  if (!self_surface) {
    return true;
  }
  if (check_trans && n_header.has_transmission() != self_trans) {
    return false;
  }
  const float nd = texelFetch(srt.hiz_tx, n_texel, 0).r;
  if (nd >= 1.0f - 1e-6f) {
    return false;
  }
  const float n_vz = pt_hiz_linear_view_z(nd, srt.pathtracing_data.curr_view_to_clip);
  return abs(n_vz - self_vz) <= 0.025f * max(self_vz, 0.1f);
}

struct RefractionFilter {
  bool enabled;
  bool opaque;
  bool smooth_glass;
  float3 tint;
  float3 glass;
};

bool pt_same_refraction(CompositeResources &srt,
                        const gbuffer::Reader &reader,
                        int2 q,
                        const RefractionFilter &glass_filter,
                        bool check_tint,
                        uint self_object_id)
{
  if (!glass_filter.enabled && !glass_filter.opaque) {
    return true;
  }
  const uint index = uint(q.y) * uint(imageSize(srt.in_radiance_img).x) + uint(q.x);
  const int4 prim_info = srt.in_primary_surface_buf[index].src_px_prim_pad;
  const bool glass = prim_info.w == 2;
  if (!glass || glass_filter.opaque) {
    return !glass && glass_filter.opaque;
  }
  const float4 b = texelFetch(srt.transmission_tx, q, 0);
  if (b.a < 0.0f) {
    return false;
  }
  if (!check_tint) {
    if (self_object_id != 0u) {
      const int2 raster = prim_info.xy;
      const gbuffer::Header n_header = reader.read_header(raster);
      if (n_header.use_object_id() && reader.read_object_id(raster) != self_object_id) {
        return false;
      }
    }
    return true;
  }
  /* Compare the camera closure, not the virtual receiver used for denoising.
   * The normalized inner product also rejects large changes in transmission strength.
   * It reduces to the normal filter's cosine test for equal magnitudes. */
  const float3 a = glass_filter.tint;
  return 2.0f * dot(a, b.rgb) >= 0.7f * (dot(a, a) + dot(b.rgb, b.rgb));
}

bool pt_volume_same_layer(CompositeResources &srt,
                          const gbuffer::Reader &reader,
                          int2 q,
                          int2 trace_extent,
                          bool is_dlss_rr,
                          bool surface,
                          bool npr,
                          float vz,
                          const RefractionFilter &glass_filter,
                          bool check_tint = true,
                          uint self_object_id = 0u)
{
  if (is_dlss_rr) {
    /* RR stores albedo in the direct image. Use the raster coordinate chosen by unpack,
     * which need not be the trace cell center at a silhouette. */
    const uint index = uint(q.y) * uint(trace_extent.x) + uint(q.x);
    const int2 raster = srt.in_primary_surface_buf[index].src_px_prim_pad.xy;
    return pt_dlss_same_surface(srt, raster, surface, npr, vz) &&
           pt_same_refraction(srt, reader, q, glass_filter, check_tint, self_object_id);
  }
  const float depth = imageLoad(srt.in_direct_img, q).a;
  return (depth > 0.0f) == surface && abs(depth - vz) <= 0.015f * max(vz, 0.1f) &&
         pt_same_refraction(srt, reader, q, glass_filter, check_tint, self_object_id);
}

RefractionFilter pt_refraction_filter(CompositeResources &srt,
                                       const gbuffer::Reader &reader,
                                       int2 texel)
{
  const gbuffer::Layers gbuf = reader.read_layers(texel);
  const uint3 bins = gbuf.header.bin_index_per_layer();
  RefractionFilter result;
  result.tint = float3(0.0f);
  result.glass = float3(0.0f);
  result.enabled = false;
  result.opaque = false;
  result.smooth_glass = true;
  for (int i = 0; i < 3; i++) {
    if (i < int(gbuf.header.closure_len())) {
      const ClosureUndetermined cl = gbuf.layer[i];
      const bool glass = cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID ||
                         cl.type == CLOSURE_BSDF_THIN_GLASS_TRANSMISSION_ID;
      if (glass || cl.type == CLOSURE_BSDF_TRANSLUCENT_ID) {
        const float3 color = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_NPR_COMPONENTS) != 0u ?
                                 reader.read_npr_radiance(texel, GBUF_NPR_COLOR_LAYER + bins[i]) :
                                 cl.color;
        result.tint += color;
        if (glass) {
          result.enabled = true;
          result.smooth_glass = result.smooth_glass && cl.data.x < 0.02f;
          result.glass += color;
        }
      }
    }
  }
  return result;
}

/* No ray hit this layer. Approximate straight transmission from the saved background,
 * never from a neighbouring refractor. primary_tx contains only emission and coverage. */
float4 pt_unsampled_refraction(CompositeResources &srt, int2 texel, float3 transmission)
{
  const float4 primary = texelFetch(srt.primary_tx, texel, 0);
  float3 background = texelFetch(srt.refraction_background_tx, texel, 0).rgb;
  if (srt.background_resolved) {
    /* The layer resolve will apply the camera segment again over new coverage. */
    [[resource_table]] const UnifiedVolumeData &volumes = resource_table_get(UnifiedVolumeData);
    const float2 uv = (float2(texel) + 0.5f) *
                      volumes.uniforms.uniform_buf.volumes.main_view_extent_inv;
    const float depth = texelFetch(srt.hiz_tx, texel, 0).r;
    background = volumes.resolve(float3(uv, depth)).remove_scattering(background);
  }
  /* The snapshot already includes the light channel strengths. */
  const float3 transmitted = transmission * background;
  return float4(pt_safe_linear_rgb(primary.rgb * srt.use_direct + transmitted * srt.use_specular),
                primary.a);
}

[[vertex]] void composite_vert([[vertex_id]] const int vert_id, [[position]] float4 &out_pos)
{
  fullscreen_vertex(vert_id, out_pos);
}

[[fragment]] void composite_frag([[frag_coord]] const float4 frag_co,
                                 [[resource_table]] CompositeResources &srt,
                                 [[resource_table]] const ::gbuffer::Reader &reader,
                                 [[resource_table]] const UnifiedVolumeData &volumes,
                                 [[out]] CompositeFragOut &frag_out)
{
  const int2 texel = int2(frag_co.xy);
  const gbuffer::Header header = reader.read_header(texel);
  const bool surface = !header.is_empty();
  /* The light passes apply these factors separately. Leave emission and coverage alone. */
  const float direct_scale = srt.pathtracing_data.direct_scale;
  const float indirect_scale = srt.pathtracing_data.indirect_scale;
  const bool refractor = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_REFRACTION_LAYER) != 0u;
  if (!surface && refractor) {
    frag_out.color = texelFetch(srt.primary_tx, texel, 0);
    return;
  }
  const int2 extent = textureSize(srt.primary_tx, 0).xy;
  const int2 trace_extent = imageSize(srt.in_radiance_img).xy;
  const float2 uv_norm = (float2(texel) + 0.5f) / float2(extent);
  const bool is_dlss_rr = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_DLSS_RR_MODE) != 0u;
  const bool coverage_reuse =
      (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_COVERAGE_REUSE) != 0u;
  const bool is_fallback_reuse = coverage_reuse &&
                                 (texelFetch(srt.fallback_mask_tx, texel, 0).r != 0u);
  const bool volume = !coverage_reuse &&
                      ((srt.pathtracing_data.pad0 & (PT_DATA_FLAG_HAS_VOLUMES |
                                                     PT_DATA_FLAG_RASTER_VOLUME)) ==
                       PT_DATA_FLAG_HAS_VOLUMES);
  int2 trace_texel = clamp(
      int2(uv_norm * float2(trace_extent)), int2(0), trace_extent - 1);
  /* The full-resolution coverage sample and the nearest trace sample can hit
   * different layers. Reconstruct the camera medium from the closest ray that
   * terminates on the same layer, including rays that reach the background. */
  const bool scaled = any(notEqual(extent, trace_extent));
  const bool alpha_volume = volume &&
                            (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_HAS_DEFERRED_ALPHA) != 0u;
  RefractionFilter glass_filter;
  glass_filter.enabled = false;
  glass_filter.opaque = false;
  glass_filter.smooth_glass = false;
  glass_filter.tint = float3(0.0f);
  glass_filter.glass = float3(0.0f);
  const bool check_transmission = surface && !header.has_npr_payload() && header.has_transmission();
  glass_filter.opaque = scaled && surface && !refractor && !header.has_npr_payload() &&
                        !header.has_transmission();
  bool rr_glass_edge = false;
  if (!coverage_reuse && srt.debug_view < 0.5f &&
      ((scaled && (refractor || alpha_volume || glass_filter.opaque || check_transmission)) ||
       (is_dlss_rr && check_transmission)))
  {
    const float vz = surface ?
                         min(pt_hiz_linear_view_z(texelFetch(srt.hiz_tx, texel, 0).r,
                                                  srt.pathtracing_data.curr_view_to_clip),
                             65504.0f) :
                         0.0f;
    const bool npr = header.has_npr_payload();
    const uint self_object_id = header.use_object_id() ? reader.read_object_id(texel) : 0u;
    if (check_transmission) {
      glass_filter = pt_refraction_filter(srt, reader, texel);
    }
    const int2 center = trace_texel;
    bool matched = true;
    const bool center_geom_match = !scaled && is_dlss_rr && check_transmission &&
                                   pt_volume_same_layer(srt,
                                                        reader,
                                                        center,
                                                        trace_extent,
                                                        is_dlss_rr,
                                                        surface,
                                                        npr,
                                                        vz,
                                                        glass_filter,
                                                        false,
                                                        self_object_id);
    if (!center_geom_match &&
        !pt_volume_same_layer(srt,
                              reader,
                              center,
                              trace_extent,
                              is_dlss_rr,
                              surface,
                              npr,
                              vz,
                              glass_filter,
                              true,
                              self_object_id))
    {
      const float2 pos = uv_norm * float2(trace_extent) - 0.5f;
      float best = 1e10f;
      /* Thin opaque features can skip the entire nearest trace footprint. */
      const int radius = (glass_filter.opaque && !is_dlss_rr && !volume) ? 4 : 1;
      for (int dy = -radius; dy <= radius; dy++) {
        for (int dx = -radius; dx <= radius; dx++) {
          const int2 q = clamp(center + int2(dx, dy), int2(0), trace_extent - 1);
          const float2 offset = float2(q) - pos;
          const float dist = dot(offset, offset);
          if (dist < best && any(notEqual(q, center)) &&
              pt_volume_same_layer(srt,
                                   reader,
                                   q,
                                   trace_extent,
                                   is_dlss_rr,
                                   surface,
                                   npr,
                                   vz,
                                   glass_filter,
                                   true,
                                   self_object_id))
          {
            best = dist;
            trace_texel = q;
          }
        }
      }
      /* The search excludes center, so an unchanged coordinate means no match. */
      matched = any(notEqual(trace_texel, center));
      if (refractor && !npr && !matched) {
        frag_out.color = pt_unsampled_refraction(srt, texel, glass_filter.glass);
        return;
      }
    }
    /* A thin pane has no same-layer support along at least one axis. Keep its
     * matched camera ray. At an ordinary silhouette the interior neighbour still
     * supports reconstruction, so exposing the noisy ray would cause shimmer.
     * Check geometric continuity (object ID + depth + glass flag) without comparing
     * stochastic RGB closure tint so continuous glass stays denoised by DLSS-RR. */
    if (is_dlss_rr && matched && glass_filter.enabled && glass_filter.smooth_glass) {
      rr_glass_edge = any(notEqual(trace_texel, center));
      for (int axis = 0; axis < 2 && !rr_glass_edge; axis++) {
        const int2 offset = axis == 0 ? int2(1, 0) : int2(0, 1);
        const int2 a = clamp(center + offset, int2(0), trace_extent - 1);
        const int2 b = clamp(center + offset * -1, int2(0), trace_extent - 1);
        rr_glass_edge = !pt_volume_same_layer(srt,
                                              reader,
                                              a,
                                              trace_extent,
                                              is_dlss_rr,
                                              surface,
                                              npr,
                                              vz,
                                              glass_filter,
                                              false,
                                              self_object_id) &&
                        !pt_volume_same_layer(srt,
                                              reader,
                                              b,
                                              trace_extent,
                                              is_dlss_rr,
                                              surface,
                                              npr,
                                              vz,
                                              glass_filter,
                                              false,
                                              self_object_id);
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
  PathTracingAux aux;
  if (!coverage_reuse) {
    aux = srt.in_aux_buf[aux_index];
  }
  else {
    const bool rr_has_deferred_alpha =
        (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_HAS_DEFERRED_ALPHA) != 0u &&
        srt.debug_view < 0.5f;
    const bool rr_film_transp =
        (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_FILM_TRANSPARENT) != 0u;
    const float rr_em_tr = (is_dlss_rr && rr_has_deferred_alpha && rr_film_transp) ? 1.0f : 0.0f;
    aux.diff_factor = float4(rr_em_tr, rr_em_tr, rr_em_tr, 0.0f);
    aux.spec_factor = float4(1.0f, 1.0f, 1.0f, 0.0f);
    aux.emission = float4(0.0f);
    aux.psr_throughput = float4(0.0f);
  }
  const bool is_sc = !coverage_reuse && (aux.emission.w > 1.5f);
  const bool alpha_composed = !coverage_reuse && (aux.emission.w < -0.5f);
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
  /* Do not read a joint reconstruction across a change of signal. The opposite
   * side of a dithered NPR foreground only contains indirect radiance. */
  const bool rr_boundary = (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_NPR_RR) != 0u &&
                           !force_raw && !refractor && surface && !header.has_npr_payload() &&
                           !check_transmission && reader.has_npr_neighbor(texel, extent);
  /* An analytically composited foreground can cover an unlit or empty raster sample.
   * Keep un-peeled raster dithered alpha on the raster plate so RR cannot suppress
   * stochastic coverage; non-alpha sky/unlit stays on the reconstructed plate for
   * silhouette alignment with direct 1:1 Film accumulation. */
  if (srt.debug_view < 0.5f && !is_sc && !alpha_composed && (surface || !volume) &&
      (is_fallback_reuse || shared_lighting || header.has_npr_payload() || rr_boundary ||
       (!volume && (unlit || !surface) &&
        !(pt_direct_reconstruct && full_beauty_channels && !has_deferred_alpha && !surface))))
  {
    const float4 primary = texelFetch(srt.primary_tx, texel, 0);
    float3 radiance = surface ? primary.rgb * srt.use_direct : primary.rgb;
    if (header.has_surface_diffusion()) {
      for (int bin = 0; bin < 3; bin++) [[unroll]] {
        const ClosureType type = gbuffer::mode_to_closure_type(header.bin_type(uchar(bin)));
        if (type != CLOSURE_NONE_ID) {
          const bool diffuse = gbuffer::is_diffuse_family(type);
          radiance += rgb9e5_decode(texelFetch(
              reader.gbuf_header_tx, int3(texel, GBUF_DIFFUSION_DIRECT_LAYER + bin), 0).r) *
              srt.use_direct * direct_scale;
          radiance += rgb9e5_decode(texelFetch(
              reader.gbuf_header_tx, int3(texel, GBUF_DIFFUSION_INDIRECT_LAYER + bin), 0).r) *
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
          reader.gbuf_header_tx, int3(texel, GBUF_NPR_RIM_LAYER), 0).r) * srt.use_direct;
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
  /* Camera coverage belongs to the full-resolution Eevee surface, including holdouts and
   * transparent film. The denoisers use alpha for guides and cannot reconstruct coverage. */
  const float4 primary = texelFetch(srt.primary_tx, texel, 0);
  const float transmittance = primary.a * camera_tr;
  if (is_dlss_rr && srt.debug_view < 0.5f) {
    float3 dlss_rgb;
    if (force_raw || (rr_glass_edge && !pt_direct_reconstruct)) {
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
      const bool self_trans = header.has_transmission();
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
          if (pt_dlss_same_surface(srt, q_raster, surface, self_npr, self_vz, true, self_trans)) {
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
                                srt, clamp(texel + int2(0, 1), int2(0), extent - 1), surface, self_npr, self_vz, true, self_trans) ?
                                textureLod(srt.denoised_tx, rr_uv - dy, 0.0f).rgb :
                                center_rgb;
        const float3 rc_d = pt_dlss_same_surface(
                                srt, clamp(texel + int2(-1, 0), int2(0), extent - 1), surface, self_npr, self_vz, true, self_trans) ?
                                textureLod(srt.denoised_tx, rr_uv - dx, 0.0f).rgb :
                                center_rgb;
        const float3 rc_f = pt_dlss_same_surface(
                                srt, clamp(texel + int2(1, 0), int2(0), extent - 1), surface, self_npr, self_vz, true, self_trans) ?
                                textureLod(srt.denoised_tx, rr_uv + dx, 0.0f).rgb :
                                center_rgb;
        const float3 rc_h = pt_dlss_same_surface(
                                srt, clamp(texel + int2(0, -1), int2(0), extent - 1), surface, self_npr, self_vz, true, self_trans) ?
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
  const float viewz = imageLoad(srt.in_viewz_img, trace_nrd_texel).r;
  const bool center_raw = force_raw || (!is_dlss_rr && abs(viewz) >= srt.denoising_range);
  const float4 denoised = center_raw ? raw :
                          is_dlss_rr ? textureLod(srt.denoised_tx, rr_uv, 0.0f) :
                                       texelFetch(srt.denoised_tx, trace_nrd_texel, 0);
  const float4 denoised_spec = (is_dlss_rr || center_raw) ?
                                   raw_spec :
                                   imageLoad(srt.in_denoised_spec_img, trace_nrd_texel);
  const uint flags = srt.pathtracing_data.vol_pad2;
  const bool nrd_sh = (flags & PT_DATA_FLAG2_NRD_SH) != 0u;
  float3 view_dir_w = float3(0.0f, 0.0f, 1.0f);
  if (nrd_sh) {
    const float2 ndc = uv_norm * 2.0f - 1.0f;
    const float4x4 P = srt.pathtracing_data.curr_view_to_clip;
    const float4x4 W2V = srt.pathtracing_data.curr_world_to_view;
    const bool is_persp = (P[3][3] < 0.5f);
    const float3 ray_v = is_persp ?
                             float3(ndc.x / max(abs(P[0][0]), 1e-5f) * (P[0][0] < 0.0f ? -1.0f : 1.0f),
                                    ndc.y / max(abs(P[1][1]), 1e-5f) * (P[1][1] < 0.0f ? -1.0f : 1.0f),
                                    -1.0f) :
                             float3(0.0f, 0.0f, -1.0f);
    const float3x3 w2v_r = float3x3(W2V[0].xyz, W2V[1].xyz, W2V[2].xyz);
    view_dir_w = nrd_safe_normalize(transpose(w2v_r) * (-ray_v));
    if (dot(view_dir_w, view_dir_w) < 1e-6f) {
      view_dir_w = float3(0.0f, 0.0f, 1.0f);
    }
  }
  const float3 diff_factor = pt_safe_linear_rgb(aux.diff_factor.rgb);
  const float3 spec_factor = pt_safe_linear_rgb(aux.spec_factor.rgb);
  const float3 direct_emission = pt_safe_linear_rgb(aux.emission.rgb);
  const float4 direct = imageLoad(srt.in_direct_img, trace_texel);
  if (srt.debug_view > 0.5f) {
    float3 debug_color = float3(0.0f);
    const float mode = srt.debug_view;
    if (is_dlss_rr) {
      /* DLSS-RR / OIDN3 outputs a joint reconstructed Beauty buffer rather than separate
       * diffuse/specular denoised passes. Avoid misreporting guide albedos (in_specular_img /
       * in_direct_img) as lighting channels. Mode 6 (SpecHitDist) and 8+ write raw guides. */
      if (mode < 1.5f) {
        debug_color = denoised.rgb * dlss_inv_exp;
      }
      else if (mode < 2.5f) {
        /* Joint reconstruction has no standalone denoised specular pass. */
        debug_color = denoised.rgb * dlss_inv_exp;
      }
      else if (mode < 3.5f) {
        debug_color = raw.rgb * dlss_inv_exp;
      }
      else if (mode < 4.5f) {
        /* Joint reconstruction has no standalone raw specular lighting pass. */
        debug_color = float3(0.0f);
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
    const bool denoised_sum = mode >= 6.5f && mode < 7.5f;
    if (mode < 2.5f || denoised_sum) {
      const bool show_diff = mode < 1.5f || denoised_sum;
      const bool show_spec = mode >= 1.5f;
      if (nrd_sh && !center_raw) {
        const float4 nr_c = nrd_decode_normal_roughness_101010(
            texelFetch(srt.nrd_normal_roughness_tx, trace_nrd_texel, 0).xyz);
        if (show_diff) {
          const NrdSG dsg = nrd_unpack_sh(
              denoised, imageLoad(srt.in_denoised_diff_sh1_img, trace_nrd_texel).rgb);
          debug_color = nrd_sg_resolve_diffuse(dsg, nr_c.xyz) * diff_factor;
        }
        if (show_spec) {
          const NrdSG ssg = nrd_unpack_sh(
              denoised_spec, imageLoad(srt.in_denoised_spec_sh1_img, trace_nrd_texel).rgb);
          debug_color += nrd_sg_resolve_specular(ssg, nr_c.xyz, view_dir_w, nr_c.w) * spec_factor;
        }
      }
      else {
        if (show_diff) {
          debug_color = ycocg_to_linear(denoised.rgb) * diff_factor;
        }
        if (show_spec) {
          debug_color += ycocg_to_linear(denoised_spec.rgb) * spec_factor;
        }
      }
    }
    else if (mode < 3.5f) {
      debug_color = ycocg_to_linear(raw.rgb) * diff_factor;
    }
    else if (mode < 4.5f) {
      debug_color = ycocg_to_linear(raw_spec.rgb) * spec_factor;
    }
    else if (mode < 5.5f) {
      debug_color = float3(raw.a);
    }
    else if (mode < 6.5f) {
      debug_color = float3(raw_spec.a);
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
  const bool sigma_sun = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_SIGMA_SUN) != 0u;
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
    float3 ref_n = ref_sky ?
                       float3(0.0f, 0.0f, 1.0f) :
                       nrd_decode_normal_roughness_101010(
                           texelFetch(srt.nrd_normal_roughness_tx, trace_nrd_texel, 0).xyz)
                           .xyz;

    /* The nearest trace texel may be on the far side of a stripe or silhouette.
     * Filter the demodulated signal against the actual raster closure. */
    float3 ref_factor = diff_factor;
    bool raster_diffuse = false;
    if (glass_filter.opaque && !is_sc && !alpha_composed && !shared_lighting && !force_raw &&
        !volume && !is_dlss_rr && (srt.pathtracing_data.pad0 & PT_DATA_FLAG_NPR_COMPONENTS) == 0u)
    {
      const gbuffer::Layers gbuf = reader.read_layers(texel);
      float3 albedo = float3(0.0f);
      for (int i = 0; i < int(header.closure_len()); i++) {
        const ClosureUndetermined cl = gbuf.layer[i];
        if (cl.type == CLOSURE_BSDF_DIFFUSE_ID) {
          albedo += cl.color;
          ref_n = cl.N;
          raster_diffuse = true;
        }
      }
      if (raster_diffuse) {
        ref_factor = mix(float3(0.02f), float3(1.0f), saturate(albedo));
      }
    }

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
        if (vz_rel > 0.015f || !pt_same_refraction(srt, reader, st, glass_filter, true, 0u)) {
          continue;
        }
        const float3 st_n = ref_sky ?
                                ref_n :
                                nrd_decode_normal_roughness_101010(
                                    texelFetch(srt.nrd_normal_roughness_tx, st_nrd, 0).xyz)
                                    .xyz;
        const float ndot = ref_sky ? 1.0f : saturate(dot(ref_n, st_n));
        if (!ref_sky && ndot < 0.7f) {
          continue;
        }
        const uint st_aux_idx = uint(st.y) * uint(trace_extent.x) + uint(st.x);
        const PathTracingAux st_aux = srt.in_aux_buf[st_aux_idx];
        const bool st_is_sc = (st_aux.emission.w == 2.0f);
        if (st_is_sc != is_sc) {
          continue;
        }
        const float alb_dist = dot(abs(st_aux.diff_factor.rgb - ref_factor), float3(1.0f));
        const float bil_w = ((dx == 0) ? (1.0f - fr.x) : fr.x) *
                            ((dy == 0) ? (1.0f - fr.y) : fr.y);
        const float w = bil_w * exp(-vz_rel * 80.0f - (transmission ? 0.0f : alb_dist * 4.0f) -
                                    18.0f * (1.0f - ndot));
        if (w <= 1e-6f) {
          continue;
        }

        /* NRD skips distant virtual hits, including reflections on nearby surfaces. */
        const float st_vz = imageLoad(srt.in_viewz_img, st_nrd).r;
        const bool st_raw = force_raw || abs(st_vz) >= srt.denoising_range;
        const float4 st_diff_src = st_raw ?
                                       imageLoad(srt.in_radiance_img, st_nrd) :
                                       texelFetch(srt.denoised_tx, st_nrd, 0);
        const float4 st_spec_src = st_raw ?
                                       imageLoad(srt.in_radiance_spec_img, st_nrd) :
                                       imageLoad(srt.in_denoised_spec_img, st_nrd);
        const float st_sh_p = (st_raw || !sigma_sun) ? 1.0f : imageLoad(srt.in_shadow_img, st_nrd).r;
        const float st_shadow = (isnan(st_sh_p) || isinf(st_sh_p)) ?
                                    1.0f :
                                    clamp(st_sh_p * st_sh_p, 0.0f, 1.0f);
        /* 关键修复：sun_fraction 必须按邻域样本各自乘完阴影再混合！ */
        const float sun_weight = split_world_sun ? 0.0f : clamp(st_aux.diff_factor.a, 0.0f, 1.0f);
        const float3 st_dir_lit = pt_safe_linear_rgb(st_direct.rgb) * mix(1.0f, st_shadow, sun_weight);
        const float3 st_diff_fac = pt_safe_linear_rgb(st_aux.diff_factor.rgb);
        const float3 st_spec_fac = pt_safe_linear_rgb(st_aux.spec_factor.rgb);

        float3 st_diff_lin;
        float3 st_spec_lin;
        if (nrd_sh && !st_raw) {
          const float4 nr_c = nrd_decode_normal_roughness_101010(
              texelFetch(srt.nrd_normal_roughness_tx, st_nrd, 0).xyz);
          const NrdSG dsg = nrd_unpack_sh(
              st_diff_src, imageLoad(srt.in_denoised_diff_sh1_img, st_nrd).rgb);
          const NrdSG ssg = nrd_unpack_sh(
              st_spec_src, imageLoad(srt.in_denoised_spec_sh1_img, st_nrd).rgb);
          const int2 max_nrd = trace_extent - 1;
          const int2 pe = clamp(st_nrd + int2(1, 0), int2(0), max_nrd);
          const int2 pw = clamp(st_nrd + int2(-1, 0), int2(0), max_nrd);
          const int2 pn = clamp(st_nrd + int2(0, 1), int2(0), max_nrd);
          const int2 ps = clamp(st_nrd + int2(0, -1), int2(0), max_nrd);
          const float2 rej = nrd_sg_rejitter(
              dsg,
              ssg,
              view_dir_w,
              nr_c.w,
              st_vz,
              imageLoad(srt.in_viewz_img, pe).r,
              imageLoad(srt.in_viewz_img, pw).r,
              imageLoad(srt.in_viewz_img, pn).r,
              imageLoad(srt.in_viewz_img, ps).r,
              nr_c.xyz,
              nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, pe, 0).xyz).xyz,
              nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, pw, 0).xyz).xyz,
              nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, pn, 0).xyz).xyz,
              nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, ps, 0).xyz).xyz);
          st_diff_lin = nrd_sg_resolve_diffuse(dsg, nr_c.xyz) * rej.x;
          st_spec_lin = nrd_sg_resolve_specular(ssg, nr_c.xyz, view_dir_w, nr_c.w) * rej.y;
        }
        else {
          st_diff_lin = ycocg_to_linear(st_diff_src.rgb);
          st_spec_lin = ycocg_to_linear(st_spec_src.rgb);
        }

        const float3 modulation = raster_diffuse ? ref_factor : st_diff_fac;
        acc_diff += pt_safe_linear_rgb(st_diff_lin * modulation) * w;
        if (split_world_sun) {
          acc_diff += rgb9e5_decode(floatBitsToUint(st_aux.diff_factor.w)) * w;
        }
        acc_spec += pt_safe_linear_rgb(st_spec_lin * st_spec_fac) * w;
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
    float3 c_diff_lin;
    float3 c_spec_lin;
    if (nrd_sh && !center_raw) {
      const float4 nr_c = nrd_decode_normal_roughness_101010(
          texelFetch(srt.nrd_normal_roughness_tx, trace_nrd_texel, 0).xyz);
      const NrdSG dsg = nrd_unpack_sh(
          denoised, imageLoad(srt.in_denoised_diff_sh1_img, trace_nrd_texel).rgb);
      const NrdSG ssg = nrd_unpack_sh(
          denoised_spec, imageLoad(srt.in_denoised_spec_sh1_img, trace_nrd_texel).rgb);
      const int2 max_nrd = trace_extent - 1;
      const int2 pe = clamp(trace_nrd_texel + int2(1, 0), int2(0), max_nrd);
      const int2 pw = clamp(trace_nrd_texel + int2(-1, 0), int2(0), max_nrd);
      const int2 pn = clamp(trace_nrd_texel + int2(0, 1), int2(0), max_nrd);
      const int2 ps = clamp(trace_nrd_texel + int2(0, -1), int2(0), max_nrd);
      const float2 rej = nrd_sg_rejitter(
          dsg,
          ssg,
          view_dir_w,
          nr_c.w,
          viewz,
          imageLoad(srt.in_viewz_img, pe).r,
          imageLoad(srt.in_viewz_img, pw).r,
          imageLoad(srt.in_viewz_img, pn).r,
          imageLoad(srt.in_viewz_img, ps).r,
          nr_c.xyz,
          nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, pe, 0).xyz).xyz,
          nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, pw, 0).xyz).xyz,
          nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, pn, 0).xyz).xyz,
          nrd_decode_normal_roughness_101010(texelFetch(srt.nrd_normal_roughness_tx, ps, 0).xyz).xyz);
      c_diff_lin = nrd_sg_resolve_diffuse(dsg, nr_c.xyz) * rej.x;
      c_spec_lin = nrd_sg_resolve_specular(ssg, nr_c.xyz, view_dir_w, nr_c.w) * rej.y;
    }
    else {
      const float3 c_diff_src = denoised.rgb;
      const float3 c_spec_src = denoised_spec.rgb;
      c_diff_lin = ycocg_to_linear(c_diff_src);
      c_spec_lin = ycocg_to_linear(c_spec_src);
    }
    composed_diff = pt_safe_linear_rgb(c_diff_lin * diff_factor);
    if (split_world_sun) {
      composed_diff += rgb9e5_decode(floatBitsToUint(aux.diff_factor.w));
    }
    composed_spec = pt_safe_linear_rgb(c_spec_lin * spec_factor);
    const float shadow_packed = (center_raw || !sigma_sun) ?
                                    1.0f :
                                    imageLoad(srt.in_shadow_img, trace_nrd_texel).r;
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
      const float3 raw_bg = ycocg_to_linear(raw.rgb);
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
