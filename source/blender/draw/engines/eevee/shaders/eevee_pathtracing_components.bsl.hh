/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_pathtracing_common.bsl.hh"
#include "eevee_renderpass.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

namespace eevee::pathtracing {

struct ComponentResources {
  [[sampler(0)]] const sampler2D depth_tx;
  [[sampler(1)]] const sampler2D diffuse_direct_tx;
  [[sampler(2)]] const sampler2D diffuse_indirect_tx;
  [[sampler(3)]] const sampler2D specular_direct_tx;
  [[sampler(4)]] const sampler2D specular_indirect_tx;
  [[sampler(5)]] const sampler2D motion_tx;
  [[sampler(6)]] const sampler2D normal_tx;
  [[sampler(7)]] const sampler2D diffuse_tx;
  [[sampler(8)]] const sampler2D specular_tx;
  [[sampler(9)]] const sampler2D transmission_tx;
  [[sampler(10)]] const usampler2DArray history_tx;
  [[sampler(11)]] const sampler2D shadow_tx;
  [[sampler(12)]] const sampler2D diffuse_indirect_sh1_tx;
  [[sampler(13)]] const sampler2D specular_indirect_sh1_tx;
  [[sampler(14)]] const sampler2D nrd_normal_roughness_tx;
  [[sampler(15)]] const usampler2DArray cache_guide_tx;
  [[sampler(16)]] const sampler2D rr_indirect_tx;
  [[storage(0, read)]] const PathTracingAux (&in_aux_buf)[];
  [[storage(1, read)]] const PrimarySurfaceRecord (&in_primary_surface_buf)[];
  [[image(2, write, UINT_32_32_32_32)]] uimage2DArray components_img;
  [[image(3, write, UINT_32)]] uimage2DArray diffusion_header_img;
  [[image(4, write, UINT_32_32_32_32)]] uimage2DArray cache_guide_img;
  [[image(5, read_write, UINT_32)]] uimage2D fallback_mask_img;
  [[push_constant]] const bool diffusion_pass;
  [[push_constant]] const bool use_lighting;
  [[push_constant]] const bool global_lighting;
  [[push_constant]] const bool denoise;
  [[push_constant]] const bool shared_lighting;
  [[push_constant]] const bool use_sh;
  [[push_constant]] const bool filter_direct;
  [[push_constant]] const bool sigma_sun;
  [[push_constant]] const bool split_world_sun;
  [[push_constant]] const float2 jitter_delta;
  [[push_constant]] const float2 rr_jitter;
  [[push_constant]] const float rr_inv_exposure;
  [[push_constant]] const bool rr_accumulating;
  [[push_constant]] const bool oidn3;
  [[push_constant]] const bool use_history;
  [[push_constant]] const bool refraction_layer;
  [[push_constant]] const bool weight_albedo;
  [[push_constant]] const bool use_restir;
  [[push_constant]] const int reuse_mode;
  [[push_constant]] const bool write_cache;
};

/* Keep the order identical to RenderBuffersInfoData::filter_light. Store the four radiances
 * independently, including when the final denoiser only accepts a single HDR image. */
struct CameraLighting {
  float3 diffuse_direct;
  float3 diffuse_indirect;
  float3 specular_direct;
  float3 specular_indirect;

  uint4 pack() const
  {
    return uint4(rgb9e5_encode(diffuse_direct),
                 rgb9e5_encode(diffuse_indirect),
                 rgb9e5_encode(specular_direct),
                 rgb9e5_encode(specular_indirect));
  }
};

/* Relative differences distinguish a tiny Principled mix from both full BSDF and emission. */
float lobe_difference(float3 a, float3 b)
{
  return reduce_max(abs(a - b)) / max(reduce_max(max(a, b)), 1e-8f);
}

void store_light_passes([[resource_table]] RenderPassOutput &passes,
                        [[resource_table]] const Uniform &uni,
                        int2 px,
                        bool hybrid,
                        float3 diffuse,
                        float3 specular,
                        CameraLighting light)
{
  const RenderBuffersInfoData &rp = uni.uniform_buf.render_pass;
  if (hybrid) {
    diffuse += passes.load_color(px, rp.diffuse_color_id).rgb;
    specular += passes.load_color(px, rp.specular_color_id).rgb;
    light.diffuse_direct += passes.load_color(px, rp.diffuse_light_id).rgb;
    light.specular_direct += passes.load_color(px, rp.specular_light_id).rgb;
  }
  const float cd = uni.uniform_buf.clamp.surface_direct;
  const float ci = uni.uniform_buf.clamp.surface_indirect;
  const float sd = uni.uniform_buf.clamp.direct_scale;
  const float si = uni.uniform_buf.clamp.indirect_scale;
  const float3 dd = colorspace::brightness_clamp_max(light.diffuse_direct, cd) * sd;
  const float3 di = colorspace::brightness_clamp_max(light.diffuse_indirect, ci) * si;
  const float3 sd_light = colorspace::brightness_clamp_max(light.specular_direct, cd) * sd;
  const float3 si_light = colorspace::brightness_clamp_max(light.specular_indirect, ci) * si;
  passes.store_color(px, rp.filter_light.x, float4(dd, 1.0f));
  passes.store_color(px, rp.filter_light.y, float4(di, 1.0f));
  passes.store_color(px, rp.filter_light.z, float4(sd_light, 1.0f));
  passes.store_color(px, rp.filter_light.w, float4(si_light, 1.0f));
  passes.store_color(px, rp.diffuse_color_id, float4(diffuse, 1.0f));
  passes.store_color(px, rp.specular_color_id, float4(specular, 1.0f));
  passes.store_color(px, rp.diffuse_light_id, float4(dd + di, 1.0f));
  passes.store_color(px, rp.specular_light_id, float4(sd_light + si_light, 1.0f));
}

[[compute, local_size(8, 8, 1)]] void components_comp(
    [[global_invocation_id]] const uint3 gid,
    [[resource_table]] ComponentResources &srt,
    [[resource_table]] RenderPassOutput &passes,
    [[resource_table]] const draw::View &views,
    [[resource_table]] const Uniform &uni,
    [[resource_table]] const ::gbuffer::Reader &reader)
{
  const int2 px = int2(gid.xy);
  const int2 size = textureSize(srt.depth_tx, 0);
  if (any(greaterThanEqual(px, size))) {
    return;
  }
  if (srt.diffusion_pass && !reader.read_header(px).has_surface_diffusion()) {
    return;
  }
  if (srt.reuse_mode == 2 && imageLoad(srt.fallback_mask_img, px).r == 0u) {
    return;
  }
  const gbuffer::Layers gbuf = reader.read_layers(px);
  if (gbuf.header.is_empty()) {
    if (srt.reuse_mode == 0 && srt.write_cache) {
      imageStore(srt.cache_guide_img, int3(px, 0), uint4(0u));
      imageStore(srt.cache_guide_img, int3(px, 1), uint4(0u));
    }
    if (srt.reuse_mode == 1) {
      imageStore(srt.components_img, int3(px, 0), uint4(0u));
      imageStore(srt.fallback_mask_img, px, uint4(0u));
      return;
    }
    if (srt.use_lighting && !srt.refraction_layer && srt.reuse_mode == 0) {
      imageStore(srt.components_img, int3(px, 0), uint4(0u));
      if (srt.denoise) {
        imageStore(srt.components_img, int3(px, 1), uint4(0u));
      }
    }
    return;
  }

  CameraLighting light;
  light.diffuse_direct = float3(0.0f);
  light.diffuse_indirect = float3(0.0f);
  light.specular_direct = float3(0.0f);
  light.specular_indirect = float3(0.0f);
  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(px) + 0.5f) / float2(size);
  const float depth = reverse_z::read(texelFetch(srt.depth_tx, px, 0).r);
  const float3 position = view.point_screen_to_world(float3(uv, depth));
  const float z = abs(view.point_world_to_view(position).z -
                      (view.is_perspective() ? 0.0f : view.near()));
  const uint3 bins = gbuf.header.bin_index_per_layer();
  float3 diffuse = float3(0.0f);
  float3 specular = float3(0.0f);
  float3 diffuse_add = float3(0.0f);
  float3 specular_add = float3(0.0f);
  float3 weighted_albedo = float3(0.0f);
  float3 diffuse_weight = float3(0.0f);
  float3 specular_weight = float3(0.0f);
  float3 diffuse_physical = float3(0.0f);
  float3 specular_physical = float3(0.0f);
  float3 trans_self = float3(0.0f);
  uint glass_kind = 0u;
  float glass_ior_sum = 0.0f;
  float glass_ior_w = 0.0f;
  float3 normal = float3(0.0f);
  float roughness = 0.0f;
  float spec_roughness = 0.0f;
  bool translucent = false;
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < gbuf.header.closure_len() && gbuf.layer[i].type != CLOSURE_NONE_ID) {
      ClosureUndetermined cl = gbuf.layer[i];
      if (srt.use_lighting && !gbuf.header.has_npr_payload()) {
        cl.color = reader.read_npr_radiance(px, GBUF_NPR_COLOR_LAYER + bins[i]);
      }
      float w = reduce_add(cl.color);
      float r = closure_apparent_roughness_get(cl);
      roughness += r * w;
      normal += cl.N * w;
      weighted_albedo += smoothstep(0.0f, 0.15f, r * r) * cl.color;
      if (gbuffer::is_diffuse_family(cl.type)) {
        translucent = translucent || cl.type == CLOSURE_BSDF_TRANSLUCENT_ID;
        diffuse += cl.color;
        diffuse_add += cl.npr.additive;
        if (cl.npr.enabled) {
          diffuse_add += cl.color * cl.npr.multiplier;
        }
        else {
          diffuse_physical += cl.color;
        }
        diffuse_weight += cl.color * cl.npr.indirect_weight;
        if (srt.diffusion_pass) {
          light.diffuse_direct += reader.read_npr_radiance(px, GBUF_DIFFUSION_DIRECT_LAYER + bins[i]);
          light.diffuse_indirect += reader.read_npr_radiance(px, GBUF_DIFFUSION_INDIRECT_LAYER + bins[i]);
        }
      }
      else {
        specular += cl.color;
        if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID ||
            cl.type == CLOSURE_BSDF_THIN_GLASS_TRANSMISSION_ID)
        {
          trans_self += cl.color;
          if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) {
            glass_kind = 1u;
            const float gw = max(w, 1e-6f);
            glass_ior_sum += max(cl.data.y, 1.0f) * gw;
            glass_ior_w += gw;
          }
          else if (glass_kind == 0u) {
            glass_kind = 2u;
          }
        }
        spec_roughness += r * w;
        specular_add += cl.npr.additive;
        if (cl.npr.enabled) {
          specular_add += cl.color * cl.npr.multiplier;
        }
        else {
          specular_physical += cl.color;
        }
        specular_weight += cl.color * cl.npr.indirect_weight;
        if (srt.diffusion_pass) {
          light.specular_direct += reader.read_npr_radiance(px, GBUF_DIFFUSION_DIRECT_LAYER + bins[i]);
          light.specular_indirect += reader.read_npr_radiance(px, GBUF_DIFFUSION_INDIRECT_LAYER + bins[i]);
        }
      }
    }
  }
  if (srt.diffusion_pass) {
    store_light_passes(passes, uni, px, gbuf.header.has_hybrid_light_passes(), diffuse, specular, light);
    return;
  }
  normal = length(normal) < 1e-5f ? gbuf.surface_N() : normalize(normal);
  const float3 spec_refl_cur = max(specular - trans_self, float3(0.0f));
  const float glass_ior = (glass_kind == 1u && glass_ior_w > 0.0f) ? (glass_ior_sum / glass_ior_w) :
                                                                     1.45f;
  const uint glass_ior_q = (glass_kind == 1u) ?
                               uint(clamp((glass_ior - 1.0f) * 2048.0f + 0.5f, 0.0f, 8191.0f)) :
                               0u;
  const uint glass_meta_bits = ((glass_kind & 3u) << 1u) | ((glass_ior_q & 8191u) << 3u);
  roughness /= max(reduce_add(diffuse + specular), 1e-8f);
  const RenderBuffersInfoData &rp = uni.uniform_buf.render_pass;
  passes.store_color(px, rp.normal_id, float4(normal, 1.0f));
  passes.store_color(px, rp.position_id, float4(position, 1.0f));
  float3 view_normal = view.normal_world_to_view(normal);
  view_normal.z *= -1.0f;
  passes.store_color(px, rp.denoising_normal_id, float4(view_normal, 1.0f));
  passes.store_value(px, rp.denoising_roughness_id, roughness);
  const float3 diff_albedo = srt.weight_albedo ? weighted_albedo : diffuse;
  passes.store_color(px, rp.denoising_diffuse_albedo_id, float4(diff_albedo, 1.0f));
  passes.store_color(px,
                     rp.denoising_specular_albedo_id,
                     float4(diffuse + specular - diff_albedo, 1.0f));
  if (!srt.use_lighting && srt.reuse_mode == 0) {
    return;
  }
  if (srt.reuse_mode == 1) {
    const uint object_id = gbuf.header.use_object_id() ? reader.read_object_id(px) : 0u;
    const float spec_r_norm = spec_roughness / max(reduce_add(specular), 1e-8f);
    const float rough_relax = smoothstep(0.35f, 0.85f, roughness);
    const bool sharp_spec = (spec_r_norm < 0.20f) && (reduce_max(specular) > 0.05f);
    const float min_ndot = sharp_spec ? 0.85f : mix(0.65f, 0.15f, rough_relax);
    const float normal_edge_exp = mix(18.0f, 3.0f, rough_relax);
    const bool is_unlit = (gbuf.header.bin_type(0) == gbuffer::GBUF_UNLIT) ||
                          (reduce_max(diffuse + specular) <= 1e-6f);
    const bool need_d = reduce_max(diffuse) > 1e-6f;
    const bool need_s = reduce_max(specular) > 1e-6f;
    const float2 coord0 = float2(px) + srt.jitter_delta;
    const int2 base0 = int2(floor(coord0 + 0.5f));
    float w_geom = 0.0f;
    float w_d = 0.0f;
    float w_s = 0.0f;
    float vis_acc = 0.0f;
    float3 dd_acc = float3(0.0f), di_acc = float3(0.0f);
    float3 sd_acc = float3(0.0f), si_acc = float3(0.0f);
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        const int2 q = clamp(base0 + int2(dx, dy), int2(0), size - 1);
        const uint4 g0 = texelFetch(srt.cache_guide_tx, int3(q, 0), 0);
        if (g0.x == 0u) {
          continue;
        }
        if (gbuf.header.use_object_id() && g0.z != object_id) {
          continue;
        }
        if (((g0.w & 1u) != 0u) != gbuf.header.has_npr_payload()) {
          continue;
        }
        const uint glass_kind0 = (g0.w >> 1u) & 3u;
        if (glass_kind0 != glass_kind) {
          continue;
        }
        if (glass_kind == 1u) {
          const float ior0 = 1.0f + float((g0.w >> 3u) & 8191u) / 2048.0f;
          if (abs(ior0 - glass_ior) > 0.06f) {
            continue;
          }
        }
        const float z0 = uintBitsToFloat(g0.x);
        const float dz = abs(z0 - z) / max(z, 0.1f);
        if (dz > 0.025f) {
          continue;
        }
        const float4 nr0 = unpackUnorm4x8(g0.y);
        const float3 n0 = nr0.xyz * 2.0f - 1.0f;
        const float ndot = saturate(dot(normal, n0));
        if (ndot < min_ndot) {
          continue;
        }
        if (sharp_spec && abs(nr0.w - spec_r_norm) > 0.12f) {
          continue;
        }
        const uint4 g1 = texelFetch(srt.cache_guide_tx, int3(q, 1), 0);
        const float3 d0 = rgb9e5_decode(g1.x);
        const float3 sr0 = rgb9e5_decode(g1.y);
        const float3 tr0 = rgb9e5_decode(g1.w);
        const float d_delta = lobe_difference(d0, diffuse);
        const bool d_ok = is_unlit || !need_d || (d_delta <= 0.8f);
        float s_delta = 0.0f;
        bool s_ok = false;
        if (glass_kind != 0u) {
          const bool need_sr = reduce_max(spec_refl_cur) > 1e-5f;
          const bool need_tr = reduce_max(trans_self) > 1e-5f;
          const float sr_delta = need_sr ? lobe_difference(sr0, spec_refl_cur) : 0.0f;
          const float tr_delta = need_tr ? lobe_difference(tr0, trans_self) : 0.0f;
          s_delta = max(sr_delta, tr_delta);
          s_ok = is_unlit || !need_s ||
                 ((!need_tr || tr_delta <= 0.65f) && (!need_sr || sr_delta <= 0.8f));
        }
        else {
          s_delta = lobe_difference(sr0, specular);
          s_ok = is_unlit || !need_s || (s_delta <= 0.8f);
        }
        if (!d_ok && !s_ok) {
          continue;
        }
        const float2 step_px = float2(q) - coord0;
        const float d2 = dot(step_px, step_px);
        const float gw = exp(-0.5f * d2 - 80.0f * dz - normal_edge_exp * (1.0f - ndot));
        w_geom += gw;
        vis_acc += gw * (float(g0.w >> 16u) / 65535.0f);
        if (srt.global_lighting || gbuf.header.has_npr_payload()) {
          const uint4 old_l = texelFetch(srt.history_tx, int3(q, 0), 0);
          if (d_ok && need_d) {
            const float3 ds = (reduce_max(d0) > 1e-5f) ?
                                  min(diffuse / max(d0, float3(1e-5f)), float3(4.0f)) :
                                  float3(1.0f);
            const float dw = gw * exp(-6.0f * d_delta);
            dd_acc += rgb9e5_decode(old_l.x) * ds * dw;
            di_acc += rgb9e5_decode(old_l.y) * ds * dw;
            w_d += dw;
          }
          if (s_ok && need_s) {
            /* Do not cross-channel re-tint mixed glass using combined specular / s0. */
            const float3 ss = (glass_kind != 0u) ?
                                  float3(1.0f) :
                                  ((reduce_max(sr0) > 1e-5f) ?
                                       min(specular / max(sr0, float3(1e-5f)), float3(4.0f)) :
                                       float3(1.0f));
            const float sw = gw * exp(-6.0f * s_delta -
                                      (sharp_spec ? 12.0f * abs(nr0.w - spec_r_norm) : 0.0f));
            sd_acc += rgb9e5_decode(old_l.z) * ss * sw;
            si_acc += rgb9e5_decode(old_l.w) * ss * sw;
            w_s += sw;
          }
        }
      }
    }
    const bool matched = is_unlit ?
                             (w_geom > 1e-5f) :
                             ((w_geom > 1e-5f) &&
                              ((!srt.global_lighting && !gbuf.header.has_npr_payload()) ||
                               ((!need_d || w_d > 1e-5f) && (!need_s || w_s > 1e-5f))));
    if (!matched) {
      imageStore(srt.fallback_mask_img, px, uint4(1u));
      imageStore(srt.components_img, int3(px, 0), uint4(0u));
      return;
    }
    imageStore(srt.fallback_mask_img, px, uint4(0u));
    if (!srt.global_lighting && !gbuf.header.has_npr_payload()) {
      return;
    }
    const float inv_g = 1.0f / max(w_geom, 1e-8f);
    passes.store_value(px, rp.shadow_id, clamp(vis_acc * inv_g, 0.0f, 1.0f));
    light.diffuse_direct = (w_d > 0.0f) ? pt_safe_linear_rgb(dd_acc / w_d) : float3(0.0f);
    light.diffuse_indirect = (w_d > 0.0f) ? pt_safe_linear_rgb(di_acc / w_d) : float3(0.0f);
    light.specular_direct = (w_s > 0.0f) ? pt_safe_linear_rgb(sd_acc / w_s) : float3(0.0f);
    light.specular_indirect = (w_s > 0.0f) ? pt_safe_linear_rgb(si_acc / w_s) : float3(0.0f);
    imageStore(srt.components_img, int3(px, 0), light.pack());
    if (gbuf.header.has_surface_diffusion()) {
      for (int i = 0; i < 3; i++) [[unroll]] {
        if (i < gbuf.header.closure_len() && gbuf.layer[i].type != CLOSURE_NONE_ID) {
          const ClosureUndetermined cl = gbuf.layer[i];
          const bool diff = gbuffer::is_diffuse_family(cl.type);
          const float3 share = cl.color / max(diff ? diffuse : specular, float3(1e-8f));
          const float3 direct = cl.npr.enabled ? cl.npr.multiplier * cl.color :
                                (diff ? light.diffuse_direct : light.specular_direct) * share;
          const float3 indirect = diff ? light.diffuse_indirect : light.specular_indirect;
          imageStore(srt.diffusion_header_img,
                     int3(px, GBUF_DIFFUSION_DIRECT_LAYER + bins[i]),
                     uint4(rgb9e5_encode(direct + cl.npr.additive)));
          imageStore(srt.diffusion_header_img,
                     int3(px, GBUF_DIFFUSION_INDIRECT_LAYER + bins[i]),
                     uint4(rgb9e5_encode(indirect * share * cl.npr.indirect_weight)));
        }
      }
      return;
    }
    if (!gbuf.header.has_npr_payload()) {
      light.diffuse_direct += diffuse_add;
      light.specular_direct += specular_add;
    }
    store_light_passes(
        passes, uni, px, gbuf.header.has_hybrid_light_passes(), diffuse, specular, light);
    return;
  }
  if (srt.reuse_mode == 2) {
    const bool is_unlit = (gbuf.header.bin_type(0) == gbuffer::GBUF_UNLIT) ||
                          (reduce_max(diffuse + specular) <= 1e-6f);
    if (!is_unlit) {
      const float4 direct = texelFetch(srt.diffuse_direct_tx, px, 0);
      const float4 highlight = texelFetch(srt.specular_direct_tx, px, 0);
      light.diffuse_direct = pt_safe_linear_rgb(direct.rgb);
      light.specular_direct = pt_safe_linear_rgb(highlight.rgb);
      light.diffuse_indirect = pt_safe_linear_rgb(texelFetch(srt.diffuse_indirect_tx, px, 0).rgb);
      light.specular_indirect = pt_safe_linear_rgb(texelFetch(srt.specular_indirect_tx, px, 0).rgb);
      float vis_fb = clamp(direct.a, 0.0f, 1.0f);
      if (glass_kind != 0u) {
        /* P2: Surface-constrained 3x3 gather over freshly traced fallback glass neighbors +
         * cached local specular-indirect firefly ceiling so sparse fallback never bypasses
         * variance suppression with raw 1-spp spikes. */
        const uint self_oid = gbuf.header.use_object_id() ? reader.read_object_id(px) : 0u;
        const bool self_npr = gbuf.header.has_npr_payload();
        const bool self_trans = gbuf.header.has_transmission();
        float w_sum = 1.0f;
        float3 dd_acc = light.diffuse_direct;
        float3 di_acc = light.diffuse_indirect;
        float3 sd_acc = light.specular_direct;
        float3 si_acc = light.specular_indirect;
        float vis_acc = vis_fb;
        const float3 luma_w = float3(0.2126f, 0.7152f, 0.0722f);
        float3 si_peak = light.specular_indirect;
        float si_peak_w = 1.0f;
        float si_peak_l = dot(si_peak, luma_w);
        for (int dy = -1; dy <= 1; dy++) {
          for (int dx = -1; dx <= 1; dx++) {
            if (dx == 0 && dy == 0) {
              continue;
            }
            const int2 q = px + int2(dx, dy);
            if (any(lessThan(q, int2(0))) || any(greaterThanEqual(q, size))) {
              continue;
            }
            if (imageLoad(srt.fallback_mask_img, q).r == 0u) {
              continue;
            }
            const gbuffer::Header qh = reader.read_header(q);
            if (qh.is_empty() || qh.has_npr_payload() != self_npr ||
                qh.has_transmission() != self_trans)
            {
              continue;
            }
            if (gbuf.header.use_object_id() && reader.read_object_id(q) != self_oid) {
              continue;
            }
            const float dq = reverse_z::read(texelFetch(srt.depth_tx, q, 0).r);
            const float2 uvq = (float2(q) + 0.5f) / float2(size);
            const float3 pq = view.point_screen_to_world(float3(uvq, dq));
            const float zq = abs(view.point_world_to_view(pq).z -
                                 (view.is_perspective() ? 0.0f : view.near()));
            const float dz = abs(zq - z) / max(z, 0.1f);
            if (dz > 0.025f) {
              continue;
            }
            const float3 nq = texelFetch(srt.normal_tx, q, 0).xyz;
            const float ndot = saturate(dot(normal, nq));
            if (ndot < 0.85f) {
              continue;
            }
            const float d2 = float(dx * dx + dy * dy);
            const float w = exp(-0.5f * d2 - 60.0f * dz - 16.0f * (1.0f - ndot));
            const float4 d_q = texelFetch(srt.diffuse_direct_tx, q, 0);
            const float3 dd_q = pt_safe_linear_rgb(d_q.rgb);
            const float3 di_q = pt_safe_linear_rgb(texelFetch(srt.diffuse_indirect_tx, q, 0).rgb);
            const float3 sd_q = pt_safe_linear_rgb(texelFetch(srt.specular_direct_tx, q, 0).rgb);
            const float3 si_q = pt_safe_linear_rgb(texelFetch(srt.specular_indirect_tx, q, 0).rgb);
            dd_acc += dd_q * w;
            di_acc += di_q * w;
            sd_acc += sd_q * w;
            si_acc += si_q * w;
            vis_acc += clamp(d_q.a, 0.0f, 1.0f) * w;
            w_sum += w;
            const float lq = dot(si_q, luma_w);
            if (lq > si_peak_l) {
              si_peak = si_q;
              si_peak_w = w;
              si_peak_l = lq;
            }
          }
        }
        const float rest_w = w_sum - si_peak_w;
        if (rest_w > 0.25f * w_sum && si_peak_w > 0.0f) {
          const float3 rest_si = max(si_acc - si_peak * si_peak_w, float3(0.0f));
          const float rest_l = dot(rest_si / rest_w, luma_w);
          const float si_cap = max(rest_l * 2.5f, 0.05f);
          if (si_peak_l > si_cap) {
            si_acc -= si_peak * (1.0f - si_cap / si_peak_l) * si_peak_w;
          }
        }
        const float inv_w = 1.0f / max(w_sum, 1e-8f);
        light.diffuse_direct = pt_safe_linear_rgb(dd_acc * inv_w);
        light.diffuse_indirect = pt_safe_linear_rgb(di_acc * inv_w);
        light.specular_direct = pt_safe_linear_rgb(sd_acc * inv_w);
        light.specular_indirect = pt_safe_linear_rgb(si_acc * inv_w);
        vis_fb = clamp(vis_acc * inv_w, 0.0f, 1.0f);
      }
      if (!gbuf.header.has_npr_payload()) {
        /* Hue-preserving firefly ceiling against same-object denoised cache across all 4
         * lighting components so sparse 1-spp fallback draws (including reservoir-amplified
         * SSS/glass switches that bypass NRD/DLSS-RR) cannot inject HDR spikes into Glare. */
        const uint self_oid = gbuf.header.use_object_id() ? reader.read_object_id(px) : 0u;
        const float3 luma_w = float3(0.2126f, 0.7152f, 0.0722f);
        const float2 coord0 = float2(px) + srt.jitter_delta;
        const int2 base0 = int2(floor(coord0 + 0.5f));
        float c_w = 0.0f;
        float c_tot_l_sum = 0.0f;
        float c_tot_l_max = 0.0f;
        float c_tot_c_max = 0.0f;
        for (int dy = -2; dy <= 2; dy++) {
          for (int dx = -2; dx <= 2; dx++) {
            const int2 q = clamp(base0 + int2(dx, dy), int2(0), size - 1);
            const uint4 g0 = texelFetch(srt.cache_guide_tx, int3(q, 0), 0);
            if (g0.x == 0u) {
              continue;
            }
            if (gbuf.header.use_object_id() && g0.z != self_oid) {
              continue;
            }
            if ((g0.w & 1u) != 0u) {
              continue;
            }
            const float z0 = uintBitsToFloat(g0.x);
            if (abs(z0 - z) / max(z, 0.1f) > 0.04f) {
              continue;
            }
            const float3 n0 = unpackUnorm4x8(g0.y).xyz * 2.0f - 1.0f;
            if (dot(normal, n0) < 0.60f) {
              continue;
            }
            const uint4 old_l = texelFetch(srt.history_tx, int3(q, 0), 0);
            const float3 c_tot = rgb9e5_decode(old_l.x) + rgb9e5_decode(old_l.y) +
                                 rgb9e5_decode(old_l.z) + rgb9e5_decode(old_l.w);
            const float cl = dot(c_tot, luma_w);
            const float cc = reduce_max(c_tot);
            c_tot_l_sum += cl;
            c_tot_l_max = max(c_tot_l_max, cl);
            c_tot_c_max = max(c_tot_c_max, cc);
            c_w += 1.0f;
          }
        }
        if (c_w > 0.0f) {
          const float3 cur_tot = light.diffuse_direct + light.diffuse_indirect +
                                 light.specular_direct + light.specular_indirect;
          const float cur_l = dot(cur_tot, luma_w);
          const float cur_c = reduce_max(cur_tot);
          const float c_l_cap = max(max((c_tot_l_sum / c_w) * 2.5f, c_tot_l_max * 1.5f), 0.05f);
          const float c_c_cap = max(c_tot_c_max * 2.0f, 0.08f);
          float scale = 1.0f;
          if (cur_l > c_l_cap && cur_l > 1e-6f) {
            scale = min(scale, c_l_cap / cur_l);
          }
          if (cur_c > c_c_cap && cur_c > 1e-6f) {
            scale = min(scale, c_c_cap / cur_c);
          }
          if (scale < 1.0f) {
            light.diffuse_direct *= scale;
            light.diffuse_indirect *= scale;
            light.specular_direct *= scale;
            light.specular_indirect *= scale;
          }
        }
      }
      passes.store_value(px, rp.shadow_id, vis_fb);
    }
    else {
      passes.store_value(px, rp.shadow_id, 1.0f);
    }
    if (gbuf.header.has_npr_payload() && !gbuf.header.has_surface_diffusion()) {
      const float3 inv_diffuse = 1.0f / max(diffuse, float3(1e-8f));
      const float3 inv_specular = 1.0f / max(specular, float3(1e-8f));
      light.diffuse_direct = light.diffuse_direct * diffuse_physical * inv_diffuse + diffuse_add;
      light.specular_direct =
          light.specular_direct * specular_physical * inv_specular + specular_add;
      light.diffuse_indirect *= diffuse_weight * inv_diffuse;
      light.specular_indirect *= specular_weight * inv_specular;
    }
    imageStore(srt.components_img, int3(px, 0), light.pack());
    if (gbuf.header.has_surface_diffusion()) {
      for (int i = 0; i < 3; i++) [[unroll]] {
        if (i < gbuf.header.closure_len() && gbuf.layer[i].type != CLOSURE_NONE_ID) {
          const ClosureUndetermined cl = gbuf.layer[i];
          const bool diff = gbuffer::is_diffuse_family(cl.type);
          const float3 share = cl.color / max(diff ? diffuse : specular, float3(1e-8f));
          const float3 d_val = cl.npr.enabled ? cl.npr.multiplier * cl.color :
                               (diff ? light.diffuse_direct : light.specular_direct) * share;
          const float3 i_val = diff ? light.diffuse_indirect : light.specular_indirect;
          imageStore(srt.diffusion_header_img,
                     int3(px, GBUF_DIFFUSION_DIRECT_LAYER + bins[i]),
                     uint4(rgb9e5_encode(d_val + cl.npr.additive)));
          imageStore(srt.diffusion_header_img,
                     int3(px, GBUF_DIFFUSION_INDIRECT_LAYER + bins[i]),
                     uint4(rgb9e5_encode(i_val * share * cl.npr.indirect_weight)));
        }
      }
      return;
    }
    if (!gbuf.header.has_npr_payload()) {
      light.diffuse_direct += diffuse_add;
      light.specular_direct += specular_add;
    }
    store_light_passes(
        passes, uni, px, gbuf.header.has_hybrid_light_passes(), diffuse, specular, light);
    return;
  }
  const bool rr_npr = srt.rr_inv_exposure > 0.0f && gbuf.header.has_npr_payload();
  /* Reused GI paths are correlated across samples. Keep the temporal estimator for them. */
  const bool integrate_rr = rr_npr && srt.rr_accumulating && !srt.use_restir;
  if (!srt.global_lighting && !gbuf.header.has_npr_payload() &&
      !(srt.rr_inv_exposure > 0.0f && reader.has_npr_neighbor(px, size))) {
    if (srt.write_cache) {
      const uint object_id = gbuf.header.use_object_id() ? reader.read_object_id(px) : 0u;
      const float sr = spec_roughness / max(reduce_add(specular), 1e-8f);
      imageStore(srt.cache_guide_img,
                 int3(px, 0),
                 uint4(floatBitsToUint(z),
                       packUnorm4x8(float4(normal * 0.5f + 0.5f, clamp(sr, 0.0f, 1.0f))),
                       object_id,
                       glass_meta_bits | (65535u << 16u)));
      imageStore(srt.cache_guide_img,
                 int3(px, 1),
                 uint4(rgb9e5_encode(diffuse),
                       rgb9e5_encode(spec_refl_cur),
                       floatBitsToUint(roughness),
                       rgb9e5_encode(trans_self)));
    }
    if (srt.denoise) {
      imageStore(srt.components_img, int3(px, 1), uint4(0u));
    }
    return;
  }

  const int2 trace_size = textureSize(srt.motion_tx, 0);
  const float2 coord = uv * float2(trace_size) - 0.5f;
  const bool scaled = any(notEqual(size, trace_size));
  const bool filter_indirect = srt.denoise && !srt.shared_lighting;
  const bool gather = srt.filter_direct || filter_indirect;
  const int2 base = gather ? int2(floor(coord + 0.5f)) : int2(floor(coord));
  const uint object_id = gbuf.header.use_object_id() ? reader.read_object_id(px) : 0u;
  const float3 spec_refl_self = max(specular - trans_self, float3(0.0f));
  spec_roughness /= max(reduce_add(specular), 1e-8f);
  const float sharp = 1.0f - smoothstep(0.04f, 0.45f, spec_roughness);
  const float rough_relax = smoothstep(0.35f, 0.85f, roughness);
  const float min_ndot = mix(0.65f, 0.15f, rough_relax);
  const float normal_edge_exp = mix(18.0f, 3.0f, rough_relax);
  float visibility = 0.0f;
  float3 motion = float3(0.0f);
  float best_weight = 0.0f;
  float layer_samples = 0.0f;
  float2 indirect_moment = float2(0.0f);
  float4 weights = float4(0.0f);
  float2 direct_moment = float2(0.0f);
  float3 dd_peak0 = float3(0.0f), dd_peak1 = float3(0.0f);
  float dd_peak0_w = 0.0f, dd_peak1_w = 0.0f;
  float dd_peak0_l = -1.0f, dd_peak1_l = -1.0f;
  float3 sd_peak0 = float3(0.0f), sd_peak1 = float3(0.0f);
  float sd_peak0_w = 0.0f, sd_peak1_w = 0.0f;
  float sd_peak0_l = -1.0f, sd_peak1_l = -1.0f;
  float3 d_peak0 = float3(0.0f), d_peak1 = float3(0.0f);
  float d_peak0_w = 0.0f, d_peak1_w = 0.0f;
  float d_peak0_l = -1.0f, d_peak1_l = -1.0f;
  float3 s_peak0 = float3(0.0f), s_peak1 = float3(0.0f);
  float s_peak0_w = 0.0f, s_peak1_w = 0.0f;
  float s_peak0_l = -1.0f, s_peak1_l = -1.0f;
  /* Reconstruct noisy local lights over a 5x5 footprint. REBLUR and deterministic light
   * only need the bilinear footprint. Test the actual raster texel used by gbuf_unpack. */
  const int width = 5;
  const int count = reduce_max(diffuse + specular) > 0.0f ?
                        (gather ? width * width : (scaled ? 4 : 1)) : 0;
  /* Only the 5x5 core determines coverage, variance, direct light and visibility.
   * Sparse layers can use two rings. With solid coverage, only lobes competing for
   * the same RR colour channel need additional samples to estimate their ratio. */
  const bool split_rr = rr_npr && reduce_max(diffuse * specular) > 0.0f;
  const int inner_radius = width / 2 + 1;
  const int outer_radius = inner_radius + 1;
  const int taps = rr_npr && count != 0 ? count + 8 * (inner_radius + outer_radius) : count;
  for (int i = 0; i < taps; i++) {
    const bool outer = i >= count;
    float sample_weight = 1.0f;
    int2 offset = gather ? int2(i % width, i / width) - width / 2 : int2(i & 1, i >> 1);
    if (outer) {
      const bool last_ring = i >= count + 8 * inner_radius;
      const bool solid = layer_samples >= float(count);
      if (layer_samples == 0.0f || (solid && (!split_rr || i >= count + 4)) ||
          (last_ring && layer_samples > 0.8f * float(count))) {
        break;
      }
      const int radius = (solid || last_ring) ? outer_radius : inner_radius;
      const int index = i - count - (last_ring ? 8 * inner_radius : 0);
      const int side = solid ? index : index / (2 * radius);
      const int t = solid ? radius / 2 : index % (2 * radius) - radius;
      offset = (side & 1) == 0 ? int2(t, -radius) : int2(radius, t);
      if (side >= 2) {
        offset = -offset;
      }
      /* One tap per quadrant represents a pair of outer samples on a solid surface.
       * Stagger alternate taps to cover more of a dithered layer at the same tap count. */
      if (solid) {
        sample_weight = 2.0f;
      }
      else if ((index & 1) == 0) {
        offset += int2(sign(float2(offset))) * 2;
      }
    }
    const int2 p = (scaled || gather) ? clamp(base + offset, int2(0), trace_size - 1) : px;
    const float2 step_px = float2(p) - coord;
    const float2 bilinear = max(1.0f - abs(step_px), float2(0.0f));
    const float bil = scaled ? bilinear.x * bilinear.y : (all(equal(px, p)) ? 1.0f : 0.0f);
    const float4 mv = texelFetch(srt.motion_tx, p, 0);
    float edge_d = 1.0f;
    float edge_s = 1.0f;
    float kernel = 1.0f;
    float glossy = 1.0f;
    float3 diff_scale = float3(1.0f);
    float3 spec_scale = float3(1.0f);
    if (scaled || gather) {
      const PrimarySurfaceRecord ps = srt.in_primary_surface_buf[uint(p.y) * uint(trace_size.x) + uint(p.x)];
      const int2 source = (ps.src_px_prim_pad.w != 0) ?
                              clamp(ps.src_px_prim_pad.xy, int2(0), size - 1) :
                              int2((float2(p) + 0.5f) / float2(trace_size) * float2(size));
      if (gbuf.header.use_object_id() && reader.read_object_id(source) != object_id) {
        continue;
      }
      if (!all(equal(source, px)) &&
          reader.read_header(source).has_npr_payload() != gbuf.header.has_npr_payload())
      {
        continue;
      }
      const float dz = abs(abs(mv.w) - z) / max(z, 0.1f);
      const float4 nr = texelFetch(srt.normal_tx, p, 0);
      const float ndot = saturate(dot(normal, nr.xyz));
      /* A sampled texel already belongs to the current surface, even if its coat and
       * base normals differ. Never reject it on the basis of the aggregate normal. */
      const bool own = all(equal(source, px)) && (!scaled || dz <= 0.025f);
      if (!own && (dz > 0.025f || ndot < min_ndot)) {
        continue;
      }
      const float3 trans = texelFetch(srt.transmission_tx, p, 0).rgb;
      const float3 d = texelFetch(srt.diffuse_tx, p, 0).rgb + (translucent ? trans : float3(0.0f));
      const float3 s = texelFetch(srt.specular_tx, p, 0).rgb + (translucent ? float3(0.0f) : trans);
      const float diff_delta = lobe_difference(d, diffuse);
      const float spec_delta = lobe_difference(s, specular);
      const bool diff_ok = own || (diff_delta <= 0.8f);
      const bool spec_ok = own || (spec_delta <= 0.8f);
      if (!diff_ok && !spec_ok) {
        continue;
      }
      diff_scale = min(diffuse / max(d, float3(1e-8f)), float3(4.0f));
      spec_scale = min(specular / max(s, float3(1e-8f)), float3(4.0f));
      const float geom_exp = -80.0f * dz - normal_edge_exp * (1.0f - ndot);
      edge_d = own ? 1.0f : (diff_ok ? exp(geom_exp - 6.0f * diff_delta) : 0.0f);
      edge_s = own ? 1.0f : (spec_ok ? exp(geom_exp - 6.0f * spec_delta) : 0.0f);
      if (gather) {
        const float d2 = dot(step_px, step_px);
        kernel = exp((filter_indirect ? -0.30f : -0.32f) * d2);
        glossy = exp(-sharp * (2.5f * d2 + 24.0f * (1.0f - ndot)) -
                     6.0f * abs(nr.w - spec_roughness));
      }
    }
    /* The lobe ratio needs a representative set of paths, including rare emitter hits.
     * Preserve the narrower angular and roughness filter on glossy reflections. */
    const float indirect_kernel = rr_npr ? sample_weight : kernel;
    const float iw = edge_d * (filter_indirect ? indirect_kernel : bil);
    const float rw = edge_s * (filter_indirect ? indirect_kernel * glossy : bil);
    if (outer) {
      const float3 di = pt_safe_linear_rgb(texelFetch(srt.diffuse_indirect_tx, p, 0).rgb);
      const float3 si = pt_safe_linear_rgb(texelFetch(srt.specular_indirect_tx, p, 0).rgb);
      light.diffuse_indirect += di * diff_scale * iw;
      light.specular_indirect += si * spec_scale * rw;
      weights.y += iw;
      weights.w += rw;
      continue;
    }
    const float dw = edge_d * (srt.filter_direct ? kernel : bil);
    const float sw = edge_s * (srt.filter_direct ? kernel * glossy : bil);
    weights += float4(dw, iw, sw, rw);
    const int2 nrd_px = int2(p.x, trace_size.y - 1 - p.y);
    const float4 direct = texelFetch(srt.diffuse_direct_tx, p, 0);
    const float4 highlight = texelFetch(srt.specular_direct_tx, p, 0);
    float shadow = 1.0f;
    if (srt.shared_lighting && highlight.a > 0.5f) {
      const float sigma = srt.sigma_sun ? texelFetch(srt.shadow_tx, nrd_px, 0).r : 0.0f;
      shadow = (isnan(sigma) || isinf(sigma)) ? 1.0f : (srt.sigma_sun ? sigma * sigma : direct.a);
    }
    visibility += clamp((highlight.a > 0.5f ? shadow : direct.a), 0.0f, 1.0f) * dw;
    const float3 dd = pt_safe_linear_rgb(direct.rgb) * diff_scale * shadow;
    const float3 sd = pt_safe_linear_rgb(highlight.rgb) * spec_scale * shadow;
    light.diffuse_direct += dd * dw;
    light.specular_direct += sd * sw;
    if (srt.filter_direct) {
      if (dw > 0.0f) {
        const float ddl = dot(dd, float3(0.2126f, 0.7152f, 0.0722f));
        if (ddl > dd_peak0_l) {
          dd_peak1 = dd_peak0;
          dd_peak1_w = dd_peak0_w;
          dd_peak1_l = dd_peak0_l;
          dd_peak0 = dd;
          dd_peak0_w = dw;
          dd_peak0_l = ddl;
        }
        else if (ddl > dd_peak1_l) {
          dd_peak1 = dd;
          dd_peak1_w = dw;
          dd_peak1_l = ddl;
        }
      }
      if (sw > 0.0f) {
        const float sdl = dot(sd, float3(0.2126f, 0.7152f, 0.0722f));
        if (sdl > sd_peak0_l) {
          sd_peak1 = sd_peak0;
          sd_peak1_w = sd_peak0_w;
          sd_peak1_l = sd_peak0_l;
          sd_peak0 = sd;
          sd_peak0_w = sw;
          sd_peak0_l = sdl;
        }
        else if (sdl > sd_peak1_l) {
          sd_peak1 = sd;
          sd_peak1_w = sw;
          sd_peak1_l = sdl;
        }
      }
    }
    const float2 energy = float2(reduce_add(dd), reduce_add(sd));
    direct_moment += energy * energy * float2(dw, sw);
    if (iw > 0.0f || rw > 0.0f) {
      float3 di = float3(0.0f);
      float3 si = float3(0.0f);
      bool p_split_glass = false;
      if (srt.shared_lighting) {
        const PathTracingAux aux = srt.in_aux_buf[uint(p.y * trace_size.x + p.x)];
        float3 di_raw;
        float3 si_raw;
        if (srt.use_sh) {
          const float4 nr_c = nrd_decode_normal_roughness_101010(
              texelFetch(srt.nrd_normal_roughness_tx, nrd_px, 0).xyz);
          const float3 v_dir = nrd_safe_normalize(
              view.is_perspective() ? (view.viewinv[3].xyz - position) : view.viewinv[2].xyz);
          const NrdSG dsg = nrd_unpack_sh(texelFetch(srt.diffuse_indirect_tx, nrd_px, 0),
                                          texelFetch(srt.diffuse_indirect_sh1_tx, nrd_px, 0).rgb);
          const NrdSG ssg = nrd_unpack_sh(texelFetch(srt.specular_indirect_tx, nrd_px, 0),
                                          texelFetch(srt.specular_indirect_sh1_tx, nrd_px, 0).rgb);
          di_raw = nrd_sg_resolve_diffuse(dsg, nr_c.xyz);
          si_raw = nrd_sg_resolve_specular(ssg, nr_c.xyz, v_dir, nr_c.w);
        }
        else {
          di_raw = ycocg_to_linear(texelFetch(srt.diffuse_indirect_tx, nrd_px, 0).rgb);
          si_raw = ycocg_to_linear(texelFetch(srt.specular_indirect_tx, nrd_px, 0).rgb);
        }
        di = pt_safe_linear_rgb(di_raw * pt_safe_linear_rgb(aux.diff_factor.rgb));
        if (srt.split_world_sun) {
          di += rgb9e5_decode(floatBitsToUint(aux.diff_factor.w));
        }
        si = pt_safe_linear_rgb(si_raw * pt_safe_linear_rgb(aux.spec_factor.rgb));
        p_split_glass = !srt.use_restir && !translucent && aux.psr_throughput.w > 0.5f &&
                        reduce_max(diffuse) <= 1e-6f && reduce_max(trans_self) > 1e-6f;
      }
      else {
        di = pt_safe_linear_rgb(texelFetch(srt.diffuse_indirect_tx, p, 0).rgb);
        si = pt_safe_linear_rgb(texelFetch(srt.specular_indirect_tx, p, 0).rgb);
      }
      float3 di_s = di * diff_scale;
      float3 si_s = si * spec_scale;
      if (p_split_glass) {
        const float3 trans_p = texelFetch(srt.transmission_tx, p, 0).rgb;
        const float3 spec_refl_p = texelFetch(srt.specular_tx, p, 0).rgb;
        const float3 trans_scale = min(trans_self / max(trans_p, float3(1e-8f)), float3(4.0f));
        const float3 spec_refl_scale = min(spec_refl_self / max(spec_refl_p, float3(1e-8f)),
                                           float3(4.0f));
        di_s = float3(0.0f);
        si_s = si * spec_refl_scale + di * trans_scale;
      }
      light.diffuse_indirect += di_s * iw;
      light.specular_indirect += si_s * rw;
      /* Do not discard the two strongest returns when estimating the RR lobe ratio.
       * They can be the only paths that reached a small emitter. */
      if (rr_npr) {
        const float energy = reduce_add(di_s + si_s);
        indirect_moment += float2(energy, energy * energy);
        layer_samples += 1.0f;
      }
      else if (filter_indirect) {
        if (iw > 0.0f) {
          const float dl = dot(di_s, float3(0.2126f, 0.7152f, 0.0722f));
          if (dl > d_peak0_l) {
            d_peak1 = d_peak0;
            d_peak1_w = d_peak0_w;
            d_peak1_l = d_peak0_l;
            d_peak0 = di_s;
            d_peak0_w = iw;
            d_peak0_l = dl;
          }
          else if (dl > d_peak1_l) {
            d_peak1 = di_s;
            d_peak1_w = iw;
            d_peak1_l = dl;
          }
        }
        if (rw > 0.0f) {
          const float sl = dot(si_s, float3(0.2126f, 0.7152f, 0.0722f));
          if (sl > s_peak0_l) {
            s_peak1 = s_peak0;
            s_peak1_w = s_peak0_w;
            s_peak1_l = s_peak0_l;
            s_peak0 = si_s;
            s_peak0_w = rw;
            s_peak0_l = sl;
          }
          else if (sl > s_peak1_l) {
            s_peak1 = si_s;
            s_peak1_w = rw;
            s_peak1_l = sl;
          }
        }
      }
    }
    if (max(dw, sw) > best_weight) {
      motion = mv.xyz;
      best_weight = max(dw, sw);
    }
  }
  if (srt.filter_direct) {
    const float dd_rest_w = weights.x - dd_peak0_w - dd_peak1_w;
    if (dd_rest_w > 0.25f * weights.x && dd_peak0_w > 0.0f) {
      const float3 dd_rest = max(
          light.diffuse_direct - dd_peak0 * dd_peak0_w - dd_peak1 * dd_peak1_w, float3(0.0f));
      const float dd_rest_l = dot(dd_rest / dd_rest_w, float3(0.2126f, 0.7152f, 0.0722f));
      const float dd_cap = max(dd_rest_l * 4.0f, 1e-4f);
      if (dd_peak0_l > dd_cap) {
        const float s0 = dd_cap / dd_peak0_l;
        const float e0 = reduce_add(dd_peak0);
        const float e0_n = e0 * s0;
        light.diffuse_direct -= dd_peak0 * (1.0f - s0) * dd_peak0_w;
        direct_moment.x = max(direct_moment.x - (e0 * e0 - e0_n * e0_n) * dd_peak0_w, 0.0f);
      }
      if (dd_peak1_w > 0.0f && dd_peak1_l > dd_cap) {
        const float s1 = dd_cap / dd_peak1_l;
        const float e1 = reduce_add(dd_peak1);
        const float e1_n = e1 * s1;
        light.diffuse_direct -= dd_peak1 * (1.0f - s1) * dd_peak1_w;
        direct_moment.x = max(direct_moment.x - (e1 * e1 - e1_n * e1_n) * dd_peak1_w, 0.0f);
      }
    }
    const float sd_rest_w = weights.z - sd_peak0_w - sd_peak1_w;
    if (sd_rest_w > 0.25f * weights.z && sd_peak0_w > 0.0f) {
      const float3 sd_rest = max(
          light.specular_direct - sd_peak0 * sd_peak0_w - sd_peak1 * sd_peak1_w, float3(0.0f));
      const float sd_rest_l = dot(sd_rest / sd_rest_w, float3(0.2126f, 0.7152f, 0.0722f));
      const float sd_cap = max(sd_rest_l * 3.0f, 1e-4f);
      if (sd_peak0_l > sd_cap) {
        const float s0 = sd_cap / sd_peak0_l;
        const float e0 = reduce_add(sd_peak0);
        const float e0_n = e0 * s0;
        light.specular_direct -= sd_peak0 * (1.0f - s0) * sd_peak0_w;
        direct_moment.y = max(direct_moment.y - (e0 * e0 - e0_n * e0_n) * sd_peak0_w, 0.0f);
      }
      if (sd_peak1_w > 0.0f && sd_peak1_l > sd_cap) {
        const float s1 = sd_cap / sd_peak1_l;
        const float e1 = reduce_add(sd_peak1);
        const float e1_n = e1 * s1;
        light.specular_direct -= sd_peak1 * (1.0f - s1) * sd_peak1_w;
        direct_moment.y = max(direct_moment.y - (e1 * e1 - e1_n * e1_n) * sd_peak1_w, 0.0f);
      }
    }
  }
  if (filter_indirect && !rr_npr) {
    const float d_rest_w = weights.y - d_peak0_w - d_peak1_w;
    if (d_rest_w > 0.25f * weights.y && d_peak0_w > 0.0f) {
      const float3 d_rest = max(
          light.diffuse_indirect - d_peak0 * d_peak0_w - d_peak1 * d_peak1_w, float3(0.0f));
      const float d_rest_l = dot(d_rest / d_rest_w, float3(0.2126f, 0.7152f, 0.0722f));
      const float d_cap = max(d_rest_l * 10.0f, 1e-4f);
      if (d_peak0_l > d_cap) {
        light.diffuse_indirect -= d_peak0 * (1.0f - d_cap / d_peak0_l) * d_peak0_w;
      }
      if (d_peak1_w > 0.0f && d_peak1_l > d_cap) {
        light.diffuse_indirect -= d_peak1 * (1.0f - d_cap / d_peak1_l) * d_peak1_w;
      }
    }
    const float s_rest_w = weights.w - s_peak0_w - s_peak1_w;
    if (s_rest_w > 0.25f * weights.w && s_peak0_w > 0.0f) {
      const float3 s_rest = max(
          light.specular_indirect - s_peak0 * s_peak0_w - s_peak1 * s_peak1_w, float3(0.0f));
      const float s_rest_l = dot(s_rest / s_rest_w, float3(0.2126f, 0.7152f, 0.0722f));
      const float s_cap = max(s_rest_l * 10.0f, 1e-4f);
      if (s_peak0_l > s_cap) {
        light.specular_indirect -= s_peak0 * (1.0f - s_cap / s_peak0_l) * s_peak0_w;
      }
      if (s_peak1_w > 0.0f && s_peak1_l > s_cap) {
        light.specular_indirect -= s_peak1 * (1.0f - s_cap / s_peak1_l) * s_peak1_w;
      }
    }
  }
  const float4 inv = 1.0f / max(weights, float4(1e-8f));
  passes.store_value(px, rp.shadow_id, weights.x > 0.0f ? visibility * inv.x : 1.0f);
  light.diffuse_direct = pt_safe_linear_rgb(light.diffuse_direct * inv.x);
  light.diffuse_indirect = pt_safe_linear_rgb(light.diffuse_indirect * inv.y);
  light.specular_direct = pt_safe_linear_rgb(light.specular_direct * inv.z);
  light.specular_indirect = pt_safe_linear_rgb(light.specular_indirect * inv.w);
  const float coverage = smoothstep(0.8f, 1.0f, layer_samples / float(width * width));
  if (rr_npr && layer_samples > 0.0f) {
    /* RR returns one RGB signal. Distribute its energy by the measured lobe shares
     * before applying the NPR response. Do not invent energy in absent channels.
     * Trust RR for noisy lighting on the same surface. A mixed footprint can carry
     * background beauty, and a near-constant signal needs no colour correction. */
    const float2 raster = uv - srt.rr_jitter / float2(size);
    const float3 rr = pt_safe_linear_rgb(
        textureLod(srt.rr_indirect_tx, float2(raster.x, 1.0f - raster.y), 0.0f).rgb *
        srt.rr_inv_exposure);
    const float3 sum = light.diffuse_indirect + light.specular_indirect;
    const float3 inv_sum = 1.0f / max(sum, float3(1e-8f));
    const float relative_variance = layer_samples * indirect_moment.y /
                                        max(square(indirect_moment.x), 1e-16f) -
                                    1.0f;
    /* Keep a share of the current surface estimate on rough materials. Film can integrate
     * this detail across independent samples without feeding it back through RR. */
    float rough_weight = 0.75f;
    float mirror = sharp;
    if (integrate_rr && srt.oidn3) {
      /* OIDN can reject rare emitter hits as outliers. The effective fraction of
       * contributing taps is mean(E)^2 / mean(E^2). Let Film retain more of the
       * measured energy below half support. A missing specular lobe has zero
       * roughness but must not receive the mirror weight. */
      const float support = square(indirect_moment.x) /
                            max(layer_samples * indirect_moment.y, 1e-16f);
      rough_weight *= smoothstep(0.0f, 0.5f, support);
      mirror = reduce_max(specular) > 0.0f ? sharp : 0.0f;
    }
    const float rr_weight = integrate_rr ? mix(rough_weight, 1.0f, mirror) : 1.0f;
    const float trust = coverage * smoothstep(0.0f, 1.0f, relative_variance) * rr_weight;
    light.diffuse_indirect = mix(
        light.diffuse_indirect, rr * (light.diffuse_indirect * inv_sum), trust);
    light.specular_indirect = mix(
        light.specular_indirect, rr * (light.specular_indirect * inv_sum), trust);
  }

  /* For a surface without a spatial kernel the family sums are the final radiance.
   * Replace only the share owned by NPR closures. Apply the response before temporal
   * filtering so a previous sample can never acquire the same override twice. */
  if (gbuf.header.has_npr_payload() && !gbuf.header.has_surface_diffusion()) {
    const float3 inv_diffuse = 1.0f / max(diffuse, float3(1e-8f));
    const float3 inv_specular = 1.0f / max(specular, float3(1e-8f));
    light.diffuse_direct = light.diffuse_direct * diffuse_physical * inv_diffuse + diffuse_add;
    light.specular_direct = light.specular_direct * specular_physical * inv_specular + specular_add;
    light.diffuse_indirect *= diffuse_weight * inv_diffuse;
    light.specular_indirect *= specular_weight * inv_specular;
  }

  /* Motion is unjittered and top-down. Reproject into the previous raster grid, rejecting
   * disocclusions and material boundaries before interpolating history. In a still,
   * averaging progressively filtered RR results again in Film overweights early samples.
   * Keep lobe history for motion, where Film cannot integrate a fixed surface. */
  const bool history_indirect = filter_indirect && !integrate_rr;
  float age = weights.x > 0.0f && gather ? 1.0f : 0.0f;
  const float2 response = float2(reduce_add(diffuse), reduce_add(specular));
  if (srt.use_history && age > 0.0f) {
    const float2 prev = float2(px) + srt.jitter_delta +
                        float2(motion.x, -motion.y) * float2(size) / float2(trace_size);
    const float expected_z = z + motion.z;
    float hist_weight_d = 0.0f;
    float hist_weight_s = 0.0f;
    float hist_age_d = 0.0f;
    float hist_age_s = 0.0f;
    float3 old_dd = float3(0.0f);
    float3 old_sd = float3(0.0f);
    float3 old_di = float3(0.0f);
    float3 old_si = float3(0.0f);
    for (int i = 0; i < 4; i++) {
      const int2 q = int2(floor(prev)) + int2(i & 1, i >> 1);
      if (any(lessThan(q, int2(0))) || any(greaterThanEqual(q, size))) {
        continue;
      }
      const uint4 guide = texelFetch(srt.history_tx, int3(q, 1), 0);
      const float4 n_age = unpackUnorm4x8(guide.y);
      const float2 old_response = unpackHalf2x16(guide.w);
      const float ndot_hist = dot(n_age.xyz * 2.0f - 1.0f, normal);
      const float min_hist_ndot = mix(0.85f, 0.40f, rough_relax);
      if (guide.z != object_id || n_age.w <= 0.0f ||
          abs(uintBitsToFloat(guide.x) - expected_z) >= 0.02f * max(expected_z, 0.1f) ||
          ndot_hist < min_hist_ndot)
      {
        continue;
      }
      const bool hist_diff_ok = abs(old_response.x - response.x) <=
                                max(response.x * 0.25f, 1e-4f);
      const bool hist_spec_ok = abs(old_response.y - response.y) <=
                                max(response.y * 0.25f, 1e-4f);
      if (!hist_diff_ok && !hist_spec_ok) {
        continue;
      }
      const float2 f = 1.0f - abs(float2(q) - prev);
      const float n_w = pow(saturate(ndot_hist), mix(8.0f, 1.5f, rough_relax));
      const float w = f.x * f.y * n_w;
      const uint4 old = texelFetch(srt.history_tx, int3(q, 0), 0);
      const float2 resp_ratio = clamp(
          response / max(old_response, float2(1e-7f)), float2(0.5f), float2(2.0f));
      if (hist_diff_ok) {
        const float dd_scale = (response.x > 1e-6f && old_response.x > 1e-6f) ? resp_ratio.x : 1.0f;
        hist_weight_d += w;
        hist_age_d += w * n_age.w * 255.0f;
        old_dd += rgb9e5_decode(old.x) * dd_scale * w;
        if (history_indirect) {
          old_di += rgb9e5_decode(old.y) * dd_scale * w;
        }
      }
      if (hist_spec_ok) {
        const float sd_scale = (response.y > 1e-6f && old_response.y > 1e-6f) ? resp_ratio.y : 1.0f;
        hist_weight_s += w;
        hist_age_s += w * n_age.w * 255.0f;
        old_sd += rgb9e5_decode(old.z) * sd_scale * w;
        if (history_indirect) {
          old_si += rgb9e5_decode(old.w) * sd_scale * w;
        }
      }
    }
    const bool valid_d = hist_weight_d > 0.10f;
    const bool valid_s = hist_weight_s > 0.10f;
    const float age_d = valid_d ? min(hist_age_d / hist_weight_d + 1.0f, 24.0f) : age;
    const float age_s = valid_s ? min(hist_age_s / hist_weight_s + 1.0f, 24.0f) : age;
    if (valid_d || valid_s) {
      const bool need_d = response.x > 1e-4f;
      const bool need_s = response.y > 1e-4f;
      if (valid_d && valid_s) {
        age = min(age_d, age_s);
      }
      else if (valid_d) {
        age = need_s ? min(age_d, 2.0f) : age_d;
      }
      else {
        age = need_d ? min(age_s, 2.0f) : age_s;
      }
      const float2 mean = float2(reduce_add(light.diffuse_direct), reduce_add(light.specular_direct));
      const float2 deviation = sqrt(max(direct_moment * inv.xz - mean * mean, float2(0.0f)));
      if (valid_d) {
        const float inv_hd = 1.0f / hist_weight_d;
        if (srt.filter_direct) {
          const float old_mean_d = reduce_add(old_dd) * inv_hd;
          const float err_d = abs(old_mean_d - mean.x);
          const float conf_d = saturate((2.5f * deviation.x + 0.1f * mean.x) / max(err_d, 1e-7f));
          const float trust_d = mix(1.0f, conf_d, 0.25f * saturate(length(motion.xy)));
          const float rate_d = 1.0f / min(age_d, 24.0f);
          light.diffuse_direct = mix(light.diffuse_direct, old_dd * inv_hd, trust_d * (1.0f - rate_d));
        }
        if (history_indirect) {
          light.diffuse_indirect = mix(old_di * inv_hd, light.diffuse_indirect, 1.0f / age_d);
        }
      }
      if (valid_s) {
        const float inv_hs = 1.0f / hist_weight_s;
        const float spec_rate = 1.0f / min(age_s, 4.0f + 16.0f * spec_roughness);
        if (srt.filter_direct) {
          const float old_mean_s = reduce_add(old_sd) * inv_hs;
          const float err_s = abs(old_mean_s - mean.y);
          const float conf_s = saturate((2.5f * deviation.y + 0.1f * mean.y) / max(err_s, 1e-7f));
          const float trust_s = mix(1.0f, conf_s, 0.25f * saturate(length(motion.xy)));
          const float rate_s = 1.0f / min(age_s, 24.0f);
          light.specular_direct = mix(light.specular_direct, old_sd * inv_hs,
                                      trust_s * (1.0f - max(spec_rate, rate_s)));
        }
        if (history_indirect) {
          light.specular_indirect = mix(old_si * inv_hs, light.specular_indirect, spec_rate);
        }
      }
    }
  }
  imageStore(srt.components_img, int3(px, 0), light.pack());
  if (srt.write_cache) {
    const float vis_out = weights.x > 0.0f ? clamp(visibility * inv.x, 0.0f, 1.0f) : 1.0f;
    imageStore(srt.cache_guide_img,
               int3(px, 0),
               uint4(floatBitsToUint(z),
                     packUnorm4x8(float4(normal * 0.5f + 0.5f, clamp(spec_roughness, 0.0f, 1.0f))),
                     object_id,
                     (gbuf.header.has_npr_payload() ? 1u : 0u) | glass_meta_bits |
                         (uint(clamp(vis_out * 65535.0f, 0.0f, 65535.0f)) << 16u)));
    imageStore(srt.cache_guide_img,
               int3(px, 1),
               uint4(rgb9e5_encode(diffuse),
                     rgb9e5_encode(spec_refl_cur),
                     floatBitsToUint(roughness),
                     rgb9e5_encode(trans_self)));
  }
  if (gather) {
    imageStore(srt.components_img,
               int3(px, 1),
               uint4(floatBitsToUint(z),
                     packUnorm4x8(float4(normal * 0.5f + 0.5f, age / 255.0f)),
                     object_id,
                     packHalf2x16(response)));
  }
  if (gbuf.header.has_surface_diffusion()) {
    /* PT traces a family once. Partition its colored radiance before applying per-bin
     * overrides. Keep unwrapped siblings and subpixel radii in the same representation. */
    for (int i = 0; i < 3; i++) [[unroll]] {
      if (i < gbuf.header.closure_len() && gbuf.layer[i].type != CLOSURE_NONE_ID) {
        const ClosureUndetermined cl = gbuf.layer[i];
        const bool diff = gbuffer::is_diffuse_family(cl.type);
        const float3 share = cl.color / max(diff ? diffuse : specular, float3(1e-8f));
        const float3 direct = cl.npr.enabled ? cl.npr.multiplier * cl.color :
                              (diff ? light.diffuse_direct : light.specular_direct) * share;
        const float3 indirect = diff ? light.diffuse_indirect : light.specular_indirect;
        imageStore(srt.diffusion_header_img,
                   int3(px, GBUF_DIFFUSION_DIRECT_LAYER + bins[i]),
                   uint4(rgb9e5_encode(direct + cl.npr.additive)));
        imageStore(srt.diffusion_header_img,
                   int3(px, GBUF_DIFFUSION_INDIRECT_LAYER + bins[i]),
                   uint4(rgb9e5_encode(indirect * share * cl.npr.indirect_weight)));
      }
    }
    return;
  }
  /* Film divides the lighting passes by the respective color once, after accumulation. */
  if (!gbuf.header.has_npr_payload()) {
    light.diffuse_direct += diffuse_add;
    light.specular_direct += specular_add;
  }
  store_light_passes(passes, uni, px, gbuf.header.has_hybrid_light_passes(), diffuse, specular, light);
}

PipelineCompute components(components_comp);

}  // namespace eevee::pathtracing
