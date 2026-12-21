/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_gbuffer_read.bsl.hh"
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
  [[image(2, write, UINT_32_32_32_32)]] uimage2DArray components_img;
  [[push_constant]] const bool use_lighting;
  [[push_constant]] const bool denoise;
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
  const gbuffer::Layers gbuf = reader.read_layers(px);
  if (gbuf.header.is_empty()) {
    if (srt.use_lighting && !srt.refraction_layer) {
      imageStore(srt.components_img, int3(px, 0), uint4(0u));
      imageStore(srt.components_img, int3(px, 1), uint4(0u));
    }
    return;
  }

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
  float diffuse_weight = 0.0f;
  float specular_weight = 0.0f;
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
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
          cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
      {
        translucent = translucent || cl.type == CLOSURE_BSDF_TRANSLUCENT_ID;
        diffuse += cl.color;
        diffuse_add += cl.npr.additive;
        diffuse_weight += w * cl.npr.indirect_weight;
      }
      else {
        specular += cl.color;
        spec_roughness += r * w;
        specular_add += cl.npr.additive;
        specular_weight += w * cl.npr.indirect_weight;
      }
    }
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

  CameraLighting light;
  light.diffuse_direct = float3(0.0f);
  light.diffuse_indirect = float3(0.0f);
  light.specular_direct = float3(0.0f);
  light.specular_indirect = float3(0.0f);
  const int2 trace_size = textureSize(srt.motion_tx, 0);
  const float2 coord = uv * float2(trace_size) - 0.5f;
  const int2 base = srt.denoise ? int2(floor(coord + 0.5f)) : int2(floor(coord));
  const float2 f = fract(coord);
  const bool scaled = any(notEqual(size, trace_size));
  float weight = 0.0f;
  float spec_weight = 0.0f;
  spec_roughness /= max(reduce_add(specular), 1e-8f);
  float visibility = 0.0f;
  float3 motion = float3(0.0f);
  float best_weight = 0.0f;
  /* Reconstruct split lighting in a single gather. Filter illumination, not the albedo
   * that the NPR graph uses to remodulate it. Glossy reflections need a narrower kernel. */
  const int count = reduce_max(diffuse + specular) > 0.0f ?
                        (srt.denoise ? 25 : (scaled ? 4 : 1)) : 0;
  for (int i = 0; i < count; i++) {
    const int2 offset = srt.denoise ? int2(i % 5, i / 5) - 2 : int2(i & 1, i >> 1);
    const int2 p = (scaled || srt.denoise) ? clamp(base + offset, int2(0), trace_size - 1) : px;
    const float4 mv = texelFetch(srt.motion_tx, p, 0);
    float w = 1.0f;
    float spec_kernel = 1.0f;
    float3 diff_scale = float3(1.0f);
    float3 spec_scale = float3(1.0f);
    if (scaled || srt.denoise) {
      const float dz = abs(abs(mv.w) - z) / max(z, 0.1f);
      const float4 nr = texelFetch(srt.normal_tx, p, 0);
      const float ndot = saturate(dot(normal, nr.xyz));
      if (dz > 0.02f || ndot < 0.7f) {
        continue;
      }
      const float3 trans = texelFetch(srt.transmission_tx, p, 0).rgb;
      const float3 d = texelFetch(srt.diffuse_tx, p, 0).rgb + (translucent ? trans : float3(0.0f));
      const float3 s = texelFetch(srt.specular_tx, p, 0).rgb + (translucent ? float3(0.0f) : trans);
      const float delta = max(lobe_difference(d, diffuse), lobe_difference(s, specular));
      if (delta > 0.8f) {
        continue;
      }
      diff_scale = min(diffuse / max(d, float3(1e-8f)), float3(4.0f));
      spec_scale = min(specular / max(s, float3(1e-8f)), float3(4.0f));
      if (srt.denoise) {
        const float2 step_px = float2(p) - coord;
        const float d2 = dot(step_px, step_px);
        w = exp(-0.30f * d2 - 90.0f * dz - 6.0f * delta - 20.0f * (1.0f - ndot));
        const float sharp = 1.0f - smoothstep(0.04f, 0.65f, spec_roughness);
        spec_kernel = exp(-sharp * (3.0f * d2 + 96.0f * (1.0f - ndot)) -
                          8.0f * abs(nr.w - spec_roughness));
      }
      else {
        const float2 bilinear = 1.0f - abs(f - float2(offset));
        w = bilinear.x * bilinear.y * exp(-80.0f * dz - 4.0f * delta) * ndot;
      }
    }
    const float4 direct = texelFetch(srt.diffuse_direct_tx, p, 0);
    visibility += direct.a * w;
    light.diffuse_direct += direct.rgb * diff_scale * w;
    light.diffuse_indirect += texelFetch(srt.diffuse_indirect_tx, p, 0).rgb * diff_scale * w;
    const float sw = w * spec_kernel;
    light.specular_direct += texelFetch(srt.specular_direct_tx, p, 0).rgb * spec_scale * sw;
    light.specular_indirect += texelFetch(srt.specular_indirect_tx, p, 0).rgb * spec_scale * sw;
    spec_weight += sw;
    weight += w;
    if (w > best_weight) {
      motion = mv.xyz;
      best_weight = w;
    }
  }
  float inv = 1.0f / max(weight, 1e-8f);
  passes.store_value(px, rp.shadow_id, weight > 0.0f ? visibility * inv : 1.0f);
  light.diffuse_direct *= inv;
  light.diffuse_indirect *= inv;
  light.specular_direct /= max(spec_weight, 1e-8f);
  light.specular_indirect /= max(spec_weight, 1e-8f);

  /* Reproject the split signal, never the final HDR result. Invalid history is explicitly
   * marked by zero age, including sky, emission-only pixels and missing trace samples. */
  float age = weight > 0.0f && !srt.refraction_layer ? 1.0f : 0.0f;
  const int2 prev = int2(floor((uv + float2(motion.x, -motion.y) / float2(trace_size)) *
                              float2(size)));
  if (srt.use_history && age > 0.0f && all(greaterThanEqual(prev, int2(0))) &&
      all(lessThan(prev, size)))
  {
    const uint4 guide = texelFetch(srt.history_tx, int3(prev, 1), 0);
    const float4 n_age = unpackUnorm4x8(guide.y);
    const float expected_z = z + motion.z;
    if (n_age.w > 0.0f && abs(uintBitsToFloat(guide.x) - expected_z) < 0.01f * max(expected_z, 0.1f) &&
        dot(n_age.xyz * 2.0f - 1.0f, normal) > 0.95f &&
        lobe_difference(rgb9e5_decode(guide.z), diffuse) < 0.05f &&
        lobe_difference(rgb9e5_decode(guide.w), specular) < 0.05f)
    {
      const uint4 old = texelFetch(srt.history_tx, int3(prev, 0), 0);
      age = min(n_age.w * 255.0f + 1.0f, 24.0f);
      const float direct_rate = 1.0f / min(age, 12.0f);
      const float spec_rate = 1.0f / min(age, 3.0f + 15.0f * spec_roughness);
      light.diffuse_direct = mix(rgb9e5_decode(old.x), light.diffuse_direct, direct_rate);
      light.diffuse_indirect = mix(rgb9e5_decode(old.y), light.diffuse_indirect, 1.0f / age);
      light.specular_direct = mix(rgb9e5_decode(old.z), light.specular_direct, max(spec_rate, direct_rate));
      light.specular_indirect = mix(rgb9e5_decode(old.w), light.specular_indirect, spec_rate);
    }
  }
  imageStore(srt.components_img, int3(px, 0), light.pack());
  imageStore(srt.components_img,
             int3(px, 1),
             uint4(floatBitsToUint(z),
                   packUnorm4x8(float4(normal * 0.5f + 0.5f, age / 255.0f)),
                   rgb9e5_encode(diffuse),
                   rgb9e5_encode(specular)));

  /* Film divides the lighting passes by the respective color once, after accumulation. */
  light.diffuse_direct += diffuse_add;
  light.specular_direct += specular_add;
  light.diffuse_indirect *= diffuse_weight / max(reduce_add(diffuse), 1e-8f);
  light.specular_indirect *= specular_weight / max(reduce_add(specular), 1e-8f);
  if (gbuf.header.has_hybrid_light_passes()) {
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

PipelineCompute components(components_comp);

}  // namespace eevee::pathtracing
