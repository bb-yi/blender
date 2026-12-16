/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_gbuffer_write.bsl.hh"
#include "eevee_geom_decal.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"

namespace eevee {

struct DecalSurface {
  [[sampler(RAYCAST_DEPTH_TEX_SLOT)]] sampler2D decal_depth_tx;
  [[sampler(PREPASS_NORMAL_TEX_SLOT)]] sampler2D decal_surface_tx;
  [[image(GBUF_HEADER_SLOT, read_write, UINT_32)]] uimage2DArray header_img;
  [[image(GBUF_CLOSURE_SLOT, read_write, UNORM_10_10_10_2)]] image2DArray closure_img;
  [[image(GBUF_NORMAL_SLOT, read_write, UNORM_16_16)]] image2DArray normal_img;
  [[image(DECAL_RADIANCE_SLOT, read_write, SFLOAT_16_16_16_16)]] image2D radiance_img;

  ClosureUndetermined read_bin(gbuffer::Header header, int2 texel, uchar bin) const
  {
    gbuffer::ClosurePacking cl = {};
    cl.mode = header.bin_type(bin);
    if (cl.mode == gbuffer::GBUF_NONE || cl.mode == gbuffer::GBUF_UNLIT) {
      return ClosureUndetermined{};
    }
    int layer = int(header.bin_to_layer(bin));
    int normal_id = int(header.tangent_space_id(uint(layer)));
    cl.N = gbuffer::normal_unpack(imageLoad(normal_img, int3(texel, normal_id)).xy);
    cl.data0 = imageLoad(closure_img, int3(texel, layer));
    if (cl.use_data1()) {
      cl.data1 = imageLoad(closure_img, int3(texel, layer + int(header.closure_len())));
    }
    return gbuffer::detail::unpack_closure(cl);
  }

  void store(int2 texel, gbuffer::Packed data)
  {
    imageStore(header_img, int3(texel, 0), uint4(data.header));
    imageStore(normal_img, int3(texel, 0), data.normal[0].xyyy);
    imageStore(closure_img, int3(texel, 0), data.closure[0]);
    imageStore(closure_img, int3(texel, 1), data.closure[1]);
    for (int i = 2; i < 6; i++) [[unroll]] {
      if ((uint(data.used_layers) & (1u << uint(i - 2))) != 0u) {
        imageStore(closure_img, int3(texel, i), data.closure[i]);
      }
    }
    if (flag_test(data.used_layers, NORMAL_DATA_1)) {
      imageStore(normal_img, int3(texel, 1), data.normal[1].xyyy);
    }
    if (flag_test(data.used_layers, NORMAL_DATA_2)) {
      imageStore(normal_img, int3(texel, 2), data.normal[2].xyyy);
    }
  }
};

/* A glossy-only material starts in bin zero. Match lobes by type before blending. */
struct DecalLobes {
  ClosureUndetermined diffuse;
  ClosureUndetermined glossy;
  ClosureUndetermined coat;

  void insert(ClosureUndetermined cl)
  {
    if (cl.type == CLOSURE_BSDF_DIFFUSE_ID) {
      diffuse = cl;
    }
    if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
      if (glossy.type == CLOSURE_NONE_ID) {
        glossy = cl;
      }
      else {
        coat = cl;
      }
    }
  }
};

ClosureUndetermined decal_mix(ClosureUndetermined base,
                              ClosureUndetermined paint,
                              float weight,
                              float random)
{
  if (base.type == CLOSURE_NONE_ID) {
    paint.color *= weight;
    return paint;
  }
  if (paint.type == CLOSURE_NONE_ID) {
    base.color *= 1.0f - weight;
    return base;
  }
  if (dot(base.N, paint.N) > 0.999999f &&
      (base.type == CLOSURE_BSDF_DIFFUSE_ID ||
       (abs(base.data.x - paint.data.x) < 0.001f && !closure_is_anisotropic(base) &&
        !closure_is_anisotropic(paint))))
  {
    base.color = mix(base.color, paint.color, weight);
    return base;
  }
  /* Only sample competing lobes, never the projected mask or receiver coverage. */
  Reservoir<ClosureUndetermined> reservoir;
  reservoir.reset(random);
  base.color *= 1.0f - weight;
  paint.color *= weight;
  reservoir.add(base, base.weight());
  reservoir.add(paint, paint.weight());
  ClosureUndetermined result = reservoir.data;
  result.color *= reservoir.get_final_weight();
  return result;
}

ClosureUndetermined decal_channels_mix(ClosureUndetermined base,
                                       ClosureUndetermined paint,
                                       float3 weights,
                                       float3 N,
                                       float3 fallback_N,
                                       bool combine)
{
  if (base.type == CLOSURE_NONE_ID) {
    return base;
  }
  float3 normal = fallback_N;
  if (paint.type != CLOSURE_NONE_ID) {
    base.color = mix(base.color, paint.color, weights.x);
    base.data.x = mix(base.data.x, paint.data.x, weights.y);
    normal = paint.N;
  }
  if (weights.z > 0.0f) {
    if (combine) {
      normal = safe_normalize(base.N + (normal - N));
    }
    base.N = safe_normalize(mix(base.N, normal, weights.z));
  }
  return base;
}

[[fragment]] void surf_decal([[resource_table]] KernelGlobals &kg,
                             [[resource_table]] const DecalProjection &decal,
                             [[resource_table]] DecalSurface &surface,
                             [[resource_table]] gbuffer::PackParameters &gbuf_params,
                             [[resource_table]] RenderPassOutput &render_passes,
                             [[resource_table]] const Uniform &uni,
                             [[resource_table]] const Sampling &sampling,
                             [[resource_table]] const UtilityTexture &util_tx,
                             [[in]] const DecalInterp &interp,
                             [[frag_coord]] const float4 frag_co)
{
  int2 texel = int2(frag_co.xy);
  gbuffer::Header header = gbuffer::Header::from_data(imageLoad(surface.header_img, int3(texel, 0)).r);
  int channels = int(header.decal_response()) & decal.decal_channels;
  if (channels == 0) {
    return;
  }

  float depth = reverse_z::read(texelFetch(surface.decal_depth_tx, texel, 0).r);
  float2 uv = frag_co.xy / float2(textureSize(surface.decal_depth_tx, 0));
  float3 P = kg.view.get(0).point_screen_to_world(float3(uv, depth));
  draw::ID id{interp.resource_id_raw};
  ObjectMatrices object = kg.model.get(id.resource_id<1>());
  float3 q = object.point_world_to_object(P) / decal.decal_size;
  float3 N = normalize(texelFetch(surface.decal_surface_tx, texel, 0).xyz * 2.0f - 1.0f);
  float facing = dot(N, normalize(object.model[2].xyz));
  if (depth >= 1.0f || any(greaterThan(abs(q), float3(0.5f))) || facing <= 0.0f) {
    gpu_discard_fragment();
    return;
  }
  float3 U = object.model[0].xyz;
  float3 T = normalize(U - dot(U, N) * N);
  float hand = dot(cross(N, T), object.model[1].xyz) < 0.0f ? -1.0f : 1.0f;
  ShadingData sd = {};
  sd.frag_co = frag_co;
  sd.resource_id_raw = interp.resource_id_raw;
  sd.front_facing = true;
  sd.P = P;
  sd.N = N;
  sd.Ni = N;
  sd.Ng = N;
  sd.npr_diffusion_weight = 1.0f;
  sd.decal_uvw = q + 0.5f;
  sd.decal_tangent = float4(T, hand);
  sd.decal_direction = -normalize(object.model[2].xyz);
  sd.decal_screen_size = interp.screen_size;
  /* Each inverse matrix row is the world gradient of one local coordinate. Project it
   * into the receiver tangent plane to measure the distance to the corresponding cut.
   * Ignore parallel faces within the precision of the 10-bit prepass normal. */
  sd.decal_surface_edge_distance = 1e20f;
  for (int axis = 0; axis < 3; axis++) [[unroll]] {
    float3 gradient = float3(object.model_inverse[0][axis],
                             object.model_inverse[1][axis],
                             object.model_inverse[2][axis]);
    float3 tangent_grad = gradient - dot(gradient, N) * N;
    float length_sq = dot(tangent_grad, tangent_grad);
    if (length_sq > 3e-6f * dot(gradient, gradient)) {
      float gap = (0.5f - abs(q[axis])) * decal.decal_size[axis];
      sd.decal_surface_edge_distance = min(sd.decal_surface_edge_distance, gap * inversesqrt(length_sq));
    }
  }
  attrib_load(DecalPoint{sd.decal_uvw, sd.decal_tangent});
  float noise = util_tx.fetch(frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float random = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));
  nodetree_surface(kg, sd, random);
  float alpha = saturate(1.0f - average(sd.transmittance));
  float weight = alpha * decal.decal_opacity.x;
  if (weight <= 0.0f) {
    return;
  }
  float alpha_rcp = safe_rcp(alpha);
  if ((channels & 16) != 0) {
    float4 radiance = imageLoad(surface.radiance_img, texel);
    float a = weight * decal.decal_opacity.y;
    float3 emission = sd.emission * alpha_rcp;
    radiance.rgb = (decal.decal_modes & 4) != 0 ? radiance.rgb + emission * a :
                                                  mix(radiance.rgb, emission, a);
    imageStore(surface.radiance_img, texel, radiance);
    render_passes.store_color(texel, uni.uniform_buf.render_pass.emission_id, float4(radiance.rgb, 1.0f));
  }
  if ((channels & 15) == 0) {
    return;
  }
  gbuffer::InputClosures result = {};
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (kg.pipe.closure_bin_count > i) [[static_branch]] {
      result.closure[i] = sd.closure_get_resolved(kg.pipe, i, alpha_rcp);
    }
  }
  bool complete = (channels & 15) == 15 && (decal.decal_modes & 3) == 0;
  float3 old_N = gbuffer::normal_unpack(imageLoad(surface.normal_img, int3(texel, 0)).xy);
  float3 Ng = header.geometry_normal(old_N);
  if (!complete || weight < 1.0f) {
    DecalLobes base = {};
    DecalLobes paint = {};
    for (int i = 0; i < 3; i++) [[unroll]] {
      base.insert(surface.read_bin(header, texel, uchar(i)));
      paint.insert(result.closure[i]);
    }
    if (complete) {
      float rng = fract(random + kg.object_infos_get(sd).random + 0.381966f);
      result.closure[0] = decal_mix(base.diffuse, paint.diffuse, weight, rng);
      result.closure[1] = decal_mix(base.glossy, paint.glossy, weight, rng);
      result.closure[2] = decal_mix(base.coat, paint.coat, weight, rng);
    }
    else {
      float4 w = decal.decal_influence * weight;
      w *= float4((channels & 1) != 0 ? 1.0f : 0.0f,
                  (channels & 2) != 0 ? 1.0f : 0.0f,
                  (channels & 4) != 0 ? 1.0f : 0.0f,
                  (channels & 8) != 0 ? 1.0f : 0.0f);
      bool combine = (decal.decal_modes & 2) != 0;
      float3 fallback_N = paint.diffuse.type != CLOSURE_NONE_ID ? paint.diffuse.N :
                          paint.glossy.type != CLOSURE_NONE_ID ? paint.glossy.N : N;
      result.closure[0] = decal_channels_mix(base.diffuse, paint.diffuse, float3(w.x, 0.0f, w.w), N, fallback_N, combine);
      result.closure[1] = decal_channels_mix(base.glossy, paint.glossy, w.zyw, N, fallback_N, combine);
      result.closure[2] = decal_channels_mix(base.coat, paint.coat, w.zyw, N, fallback_N, combine);
    }
    if (result.closure[0].type == CLOSURE_NONE_ID) {
      result.closure[0] = result.closure[1];
      result.closure[1] = result.closure[2];
      result.closure[2] = ClosureUndetermined{};
    }
  }
  gbuffer::Packed data = gbuffer::pack(gbuf_params, result, Ng, N, Thickness::zero(),
                                       header.use_object_id(), header.use_surface_depth(), 0.0f);
  gbuffer::Header output_header = gbuffer::Header::from_data(data.header);
  output_header.decal_response_set(header.decal_response());
  data.header = output_header.raw();
  surface.store(texel, data);
}

}  // namespace eevee
