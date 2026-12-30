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
  [[storage(0, read)]] const PathTracingAux (&in_aux_buf)[];
  [[storage(1, read)]] const PrimarySurfaceRecord (&in_primary_surface_buf)[];
  [[image(2, write, UINT_32_32_32_32)]] uimage2DArray components_img;
  [[image(3, write, UINT_32)]] uimage2DArray diffusion_header_img;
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
  [[push_constant]] const bool use_history;
  [[push_constant]] const bool refraction_layer;
  [[push_constant]] const bool weight_albedo;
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
  const gbuffer::Layers gbuf = reader.read_layers(px);
  if (gbuf.header.is_empty()) {
    if (srt.use_lighting && !srt.refraction_layer) {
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
  if (!srt.use_lighting) {
    return;
  }
  if (!srt.global_lighting && !gbuf.header.has_npr_payload()) {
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
  spec_roughness /= max(reduce_add(specular), 1e-8f);
  const float sharp = 1.0f - smoothstep(0.04f, 0.45f, spec_roughness);
  float visibility = 0.0f;
  float3 motion = float3(0.0f);
  float best_weight = 0.0f;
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
  for (int i = 0; i < count; i++) {
    const int2 offset = gather ? int2(i % width, i / width) - width / 2 : int2(i & 1, i >> 1);
    const int2 p = (scaled || gather) ? clamp(base + offset, int2(0), trace_size - 1) : px;
    const float2 step_px = float2(p) - coord;
    const float2 bilinear = max(1.0f - abs(step_px), float2(0.0f));
    const float bil = scaled ? bilinear.x * bilinear.y : (all(equal(px, p)) ? 1.0f : 0.0f);
    const float4 mv = texelFetch(srt.motion_tx, p, 0);
    float edge = 1.0f;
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
      if (!own && (dz > 0.025f || ndot < 0.65f)) {
        continue;
      }
      const float3 trans = texelFetch(srt.transmission_tx, p, 0).rgb;
      const float3 d = texelFetch(srt.diffuse_tx, p, 0).rgb + (translucent ? trans : float3(0.0f));
      const float3 s = texelFetch(srt.specular_tx, p, 0).rgb + (translucent ? float3(0.0f) : trans);
      const float delta = max(lobe_difference(d, diffuse), lobe_difference(s, specular));
      if (!own && delta > 0.8f) {
        continue;
      }
      diff_scale = min(diffuse / max(d, float3(1e-8f)), float3(4.0f));
      spec_scale = min(specular / max(s, float3(1e-8f)), float3(4.0f));
      edge = own ? 1.0f : exp(-80.0f * dz - 6.0f * delta - 18.0f * (1.0f - ndot));
      if (gather) {
        const float d2 = dot(step_px, step_px);
        kernel = exp((filter_indirect ? -0.30f : -0.32f) * d2);
        glossy = exp(-sharp * (2.5f * d2 + 24.0f * (1.0f - ndot)) -
                     6.0f * abs(nr.w - spec_roughness));
      }
    }
    const float dw = edge * (srt.filter_direct ? kernel : bil);
    const float sw = dw * (srt.filter_direct ? glossy : 1.0f);
    const float iw = edge * (filter_indirect ? kernel : bil);
    const float rw = iw * (filter_indirect ? glossy : 1.0f);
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
    if (iw > 0.0f) {
      float3 di;
      float3 si;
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
      }
      else {
        di = pt_safe_linear_rgb(texelFetch(srt.diffuse_indirect_tx, p, 0).rgb);
        si = pt_safe_linear_rgb(texelFetch(srt.specular_indirect_tx, p, 0).rgb);
      }
      const float3 di_s = di * diff_scale;
      const float3 si_s = si * spec_scale;
      light.diffuse_indirect += di_s * iw;
      light.specular_indirect += si_s * rw;
      if (filter_indirect) {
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
    if (dw > best_weight) {
      motion = mv.xyz;
      best_weight = dw;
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
        light.diffuse_direct -= dd_peak0 * (1.0f - dd_cap / dd_peak0_l) * dd_peak0_w;
      }
      if (dd_peak1_w > 0.0f && dd_peak1_l > dd_cap) {
        light.diffuse_direct -= dd_peak1 * (1.0f - dd_cap / dd_peak1_l) * dd_peak1_w;
      }
    }
    const float sd_rest_w = weights.z - sd_peak0_w - sd_peak1_w;
    if (sd_rest_w > 0.25f * weights.z && sd_peak0_w > 0.0f) {
      const float3 sd_rest = max(
          light.specular_direct - sd_peak0 * sd_peak0_w - sd_peak1 * sd_peak1_w, float3(0.0f));
      const float sd_rest_l = dot(sd_rest / sd_rest_w, float3(0.2126f, 0.7152f, 0.0722f));
      const float sd_cap = max(sd_rest_l * 4.0f, 1e-4f);
      if (sd_peak0_l > sd_cap) {
        light.specular_direct -= sd_peak0 * (1.0f - sd_cap / sd_peak0_l) * sd_peak0_w;
      }
      if (sd_peak1_w > 0.0f && sd_peak1_l > sd_cap) {
        light.specular_direct -= sd_peak1 * (1.0f - sd_cap / sd_peak1_l) * sd_peak1_w;
      }
    }
  }
  if (filter_indirect) {
    const float d_rest_w = weights.y - d_peak0_w - d_peak1_w;
    if (d_rest_w > 0.25f * weights.y && d_peak0_w > 0.0f) {
      const float3 d_rest = max(
          light.diffuse_indirect - d_peak0 * d_peak0_w - d_peak1 * d_peak1_w, float3(0.0f));
      const float d_rest_l = dot(d_rest / d_rest_w, float3(0.2126f, 0.7152f, 0.0722f));
      const float d_cap = max(d_rest_l * 2.5f, 1e-4f);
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
      const float s_cap = max(s_rest_l * 2.5f, 1e-4f);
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
   * disocclusions and material boundaries before interpolating history. Only explicit RR
   * needs a separate indirect history. REBLUR already owns the indirect timeline. */
  float age = weights.x > 0.0f && gather ? 1.0f : 0.0f;
  const float2 response = float2(reduce_add(diffuse), reduce_add(specular));
  if (srt.use_history && age > 0.0f) {
    const float2 prev = float2(px) + srt.jitter_delta +
                        float2(motion.x, -motion.y) * float2(size) / float2(trace_size);
    const float expected_z = z + motion.z;
    float hist_weight = 0.0f;
    float hist_age = 0.0f;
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
      if (guide.z != object_id || n_age.w <= 0.0f ||
          abs(uintBitsToFloat(guide.x) - expected_z) >= 0.02f * max(expected_z, 0.1f) ||
          ndot_hist < 0.85f ||
          any(greaterThan(abs(old_response - response), max(response * 0.25f, float2(1e-7f)))))
      {
        continue;
      }
      const float2 f = 1.0f - abs(float2(q) - prev);
      const float n_w = pow(saturate(ndot_hist), 8.0f);
      const float w = f.x * f.y * n_w;
      const uint4 old = texelFetch(srt.history_tx, int3(q, 0), 0);
      const float2 resp_ratio = clamp(
          response / max(old_response, float2(1e-7f)), float2(0.5f), float2(2.0f));
      const float dd_scale = (response.x > 1e-6f && old_response.x > 1e-6f) ? resp_ratio.x : 1.0f;
      const float sd_scale = (response.y > 1e-6f && old_response.y > 1e-6f) ? resp_ratio.y : 1.0f;
      hist_weight += w;
      hist_age += w * n_age.w * 255.0f;
      old_dd += rgb9e5_decode(old.x) * dd_scale * w;
      old_sd += rgb9e5_decode(old.z) * sd_scale * w;
      if (filter_indirect) {
        old_di += rgb9e5_decode(old.y) * dd_scale * w;
        old_si += rgb9e5_decode(old.w) * sd_scale * w;
      }
    }
    if (hist_weight > 0.10f) {
      age = min(hist_age / hist_weight + 1.0f, 24.0f);
      const float spec_rate = 1.0f / min(age, 3.0f + 15.0f * spec_roughness);
      if (srt.filter_direct) {
        const float2 mean = float2(reduce_add(light.diffuse_direct), reduce_add(light.specular_direct));
        const float2 deviation = sqrt(max(direct_moment * inv.xz - mean * mean, float2(0.0f)));
        const float2 old_mean = float2(reduce_add(old_dd), reduce_add(old_sd)) / hist_weight;
        const float2 error = abs(old_mean - mean);
        /* An entirely occluded Monte Carlo footprint is common inside a penumbra.
         * Clipping a static history to zero in that case biases the shadow darker.
         * Only shorten accumulation during motion. Lighting changes reset history. */
        const float2 confidence = saturate((2.5f * deviation + 0.1f * mean) /
                                           max(error, float2(1e-7f)));
        const float2 trust = mix(float2(1.0f), confidence, 0.25f * saturate(length(motion.xy)));
        const float rate = 1.0f / min(age, 16.0f);
        light.diffuse_direct = mix(light.diffuse_direct, old_dd / hist_weight, trust.x * (1.0f - rate));
        light.specular_direct = mix(light.specular_direct, old_sd / hist_weight,
                                    trust.y * (1.0f - max(spec_rate, rate)));
      }
      if (filter_indirect) {
        light.diffuse_indirect = mix(old_di / hist_weight, light.diffuse_indirect, 1.0f / age);
        light.specular_indirect = mix(old_si / hist_weight, light.specular_indirect, spec_rate);
      }
    }
  }
  imageStore(srt.components_img, int3(px, 0), light.pack());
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
