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
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee {

struct DecalSurface {
  [[storage(DECAL_LINK_BUF_SLOT, read)]] const uint (&decal_link_words)[];
  [[sampler(RAYCAST_DEPTH_TEX_SLOT)]] sampler2D decal_depth_tx;
  [[sampler(PREPASS_NORMAL_TEX_SLOT)]] sampler2D decal_surface_tx;
  [[image(GBUF_HEADER_SLOT, read_write, UINT_32)]] uimage2DArray header_img;
  [[image(GBUF_CLOSURE_SLOT, read_write, UNORM_10_10_10_2)]] image2DArray closure_img;
  [[image(GBUF_NORMAL_SLOT, read_write, UNORM_16_16)]] image2DArray normal_img;
  [[image(DECAL_RADIANCE_SLOT, read_write, SFLOAT_16_16_16_16)]] image2D radiance_img;

  bool link_bit(uint offset, uint id) const
  {
    return (decal_link_words[offset + (id >> 5u)] & (1u << (id & 31u))) != 0u;
  }

  bool accepts(uint2 link, uint2 receiver, uint stride) const
  {
    if (link.x == DECAL_LINK_ALL) {
      return true;
    }
    if (link.x == DECAL_LINK_INCLUDE || link.x == DECAL_LINK_EXCLUDE) {
      bool matches = receiver.x == link.y || receiver.y == link.y;
      return matches == (link.x == DECAL_LINK_INCLUDE);
    }
    if (stride == 0u) {
      return false;
    }
    uint offset = link.y * stride;
    bool accepted = this->link_bit(offset, receiver.x);
    if (receiver.y == 0u) {
      return accepted;
    }
    /* An instancer listed by another decal has an ID too. Only an explicit entry
     * in this rule can override the prototype. Bit zero stores the rule default. */
    if (link.x == DECAL_LINK_MIXED) {
      if (accepted || this->link_bit(offset + stride, receiver.x)) {
        return accepted;
      }
    }
    else if (accepted != this->link_bit(offset, 0u)) {
      return accepted;
    }
    return this->link_bit(offset, receiver.y);
  }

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

void apply_decal([[resource_table]] KernelGlobals &kg,
                 [[resource_table]] const DecalProjection &decal,
                 [[resource_table]] DecalSurface &surface,
                 [[resource_table]] gbuffer::PackParameters &gbuf_params,
                 [[resource_table]] RenderPassOutput &render_passes,
                 [[resource_table]] const Uniform &uni,
                 ShadingData &sd,
                 float3 N,
                 float random)
{
  float4 frag_co = sd.frag_co;
  int2 texel = int2(frag_co.xy);
  gbuffer::Header header = gbuffer::Header::from_data(imageLoad(surface.header_img, int3(texel, 0)).r);
  int channels = int(header.decal_response()) & decal.decal_channels;
  if (channels == 0) {
    return;
  }
  /* Unlisted receivers have id zero, including pixels without an object ID layer. */
  if ((decal.decal_modes & 8) != 0) {
    uint2 link = kg.object_infos_get(sd).decal_link;
    uint2 receiver = uint2(0u);
    if (header.use_object_id()) {
      uint resource_id = imageLoad(surface.header_img, int3(texel, 1)).r & GBUF_OBJECT_ID_MASK;
      receiver = kg.infos.get(resource_id).decal_link;
    }
    if (!surface.accepts(link, receiver, uint(decal.decal_link_stride))) {
      return;
    }
  }
#ifndef MAT_MESH_DECAL
  nodetree_surface(kg, sd, random);
#endif
  float alpha = saturate(1.0f - average(sd.transmittance));
  float weight = alpha * decal.decal_opacity.x;
#ifdef MAT_ORTHO_DECAL
  weight *= sd.decal_fade;
#endif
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
      ClosureUndetermined cl = surface.read_bin(header, texel, uchar(i));
      if (pt_component_view(uni.pipeline_buf.draw_context) && cl.type != CLOSURE_NONE_ID) {
        cl.color = rgb9e5_decode(imageLoad(surface.header_img, int3(texel, GBUF_NPR_COLOR_LAYER + i)).r);
      }
      base.insert(cl);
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
  if (pt_component_view(uni.pipeline_buf.draw_context)) {
    for (int i = 0; i < 3; i++) [[unroll]] {
      imageStore(surface.header_img,
                 int3(texel, GBUF_NPR_COLOR_LAYER + i),
                 uint4(rgb9e5_encode(result.closure[i].color)));
    }
  }
}

float3 decal_final_color_extract(KernelGlobals &kg, ShadingData &sd, float alpha_rcp)
{
  float3 emission = sd.emission * alpha_rcp;
  if (any(greaterThan(abs(emission), float3(0.0f)))) {
    return emission;
  }
  float3 diffuse = float3(0.0f);
  float3 other = float3(0.0f);
  bool has_diffuse = false;
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (kg.pipe.closure_bin_count > i) [[static_branch]] {
      ClosureUndetermined cl = sd.closure_get_resolved(kg.pipe, i, alpha_rcp);
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID) {
        diffuse += cl.color;
        has_diffuse = true;
      }
      else if (cl.type != CLOSURE_NONE_ID) {
        other += cl.color;
      }
    }
  }
  return has_diffuse ? diffuse : other;
}

float3 decal_color_blend(float3 dst, float3 src, float w, int blend_mode)
{
  switch (blend_mode) {
    case 1: /* DECAL_BLEND_ADD */
      return dst + src * w;
    case 2: /* DECAL_BLEND_MULTIPLY */
      return mix(dst, dst * src, w);
    case 3: /* DECAL_BLEND_SCREEN (HDR-safe) */
      return mix(dst, dst + src - min(dst, float3(1.0f)) * min(src, float3(1.0f)), w);
    case 4: /* DECAL_BLEND_SUBTRACT */
      return max(dst - src * w, float3(0.0f));
    case 0: /* DECAL_BLEND_MIX */
    default:
      return mix(dst, src, w);
  }
}

void apply_final_color_decal([[resource_table]] KernelGlobals &kg,
                             [[resource_table]] const DecalProjection &decal,
                             [[resource_table]] DecalSurface &surface,
                             ShadingData &sd,
                             float random)
{
  int2 texel = int2(sd.frag_co.xy);
  gbuffer::Header header = gbuffer::Header::from_data(imageLoad(surface.header_img, int3(texel, 0)).r);
  if (!header.use_object_id()) {
    return;
  }
  uint id_word = imageLoad(surface.header_img, int3(texel, 1)).r;
  if ((id_word & GBUF_OBJECT_ID_FINAL_COLOR_DECAL_BIT) == 0u) {
    return;
  }
  if ((decal.decal_modes & 8) != 0) {
    uint2 link = kg.object_infos_get(sd).decal_link;
    uint2 receiver = kg.infos.get(id_word & GBUF_OBJECT_ID_MASK).decal_link;
    if (!surface.accepts(link, receiver, uint(decal.decal_link_stride))) {
      return;
    }
  }
  float4 base_rgba = imageLoad(surface.radiance_img, texel);
#ifndef MAT_MESH_DECAL
  sd.decal_scene_color = base_rgba.rgb;
  nodetree_surface(kg, sd, random);
#endif
  float alpha = saturate(1.0f - average(sd.transmittance));
  float weight = alpha * decal.decal_opacity.x;
#ifdef MAT_ORTHO_DECAL
  weight *= sd.decal_fade;
#endif
  if (weight <= 0.0f) {
    return;
  }
  float3 src = decal_final_color_extract(kg, sd, safe_rcp(alpha));
  float3 blended = decal_color_blend(base_rgba.rgb, src, weight, (decal.decal_modes >> 5) & 7);
  blended = any(isnan(blended)) ? base_rgba.rgb : max(blended, float3(0.0f));
  imageStore(surface.radiance_img, texel, float4(blended, base_rgba.a));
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
  /* Projection eligibility depends on the original normal. Shade the visible side
   * of a two-sided receiver just as the deferred surface shader does. */
  bool front = dot(N, kg.view.get(0).world_incident_vector(P)) >= 0.0f;
  N = front ? N : -N;
  float3 U = object.model[0].xyz;
  float3 T = normalize(U - dot(U, N) * N);
  float hand = dot(cross(N, T), object.model[1].xyz) < 0.0f ? -1.0f : 1.0f;
  ShadingData sd = {};
  sd.frag_co = frag_co;
  sd.resource_id_raw = interp.resource_id_raw;
  sd.front_facing = front;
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
  if ((decal.decal_modes & 16) != 0) {
    apply_final_color_decal(kg, decal, surface, sd, random);
  }
  else {
    apply_decal(kg, decal, surface, gbuf_params, render_passes, uni, sd, N, random);
  }
}

/* Per-invocation state shared with the ordered entry. Evaluate derivatives, textures and
 * closures outside the interlock. Only the second entry touches the mutable G-buffer. */
#ifdef MAT_MESH_DECAL
ShadingData mesh_decal_sd;
float mesh_decal_random;
bool mesh_decal_valid;

void composite_mesh_decal()
{
  if (!mesh_decal_valid) {
    return;
  }
  [[resource_table]] KernelGlobals &kg = resource_table_get(KernelGlobals);
  [[resource_table]] const DecalProjection &decal = resource_table_get(DecalProjection);
  [[resource_table]] DecalSurface &surface = resource_table_get(DecalSurface);
  [[resource_table]] gbuffer::PackParameters &gbuf_params = resource_table_get(gbuffer::PackParameters);
  [[resource_table]] RenderPassOutput &render_passes = resource_table_get(RenderPassOutput);
  [[resource_table]] const Uniform &uni = resource_table_get(Uniform);
  if ((decal.decal_modes & 16) != 0) {
    apply_final_color_decal(kg, decal, surface, mesh_decal_sd, mesh_decal_random);
  }
  else {
    apply_decal(kg, decal, surface, gbuf_params, render_passes, uni, mesh_decal_sd,
                mesh_decal_sd.decal_receiver_N, mesh_decal_random);
  }
}

void shade_mesh_decal([[resource_table]] KernelGlobals &kg,
                      [[resource_table]] const DecalProjection &decal,
                      [[resource_table]] DecalSurface &surface,
                      [[resource_table]] const Sampling &sampling,
                      [[resource_table]] const UtilityTexture &util_tx,
                      ShadingData &sd)
{
  if ((decal.decal_modes & 16) != 0) {
    int2 texel = int2(sd.frag_co.xy);
    sd.decal_scene_color = imageLoad(surface.radiance_img, texel).rgb;
  }
  float noise = util_tx.fetch(sd.frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  mesh_decal_random = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));
  nodetree_surface(kg, sd, mesh_decal_random);
  mesh_decal_sd = sd;
  mesh_decal_valid = true;
#  ifdef MAT_MESH_DECAL_SERIAL
  composite_mesh_decal();
#  endif
}
#endif

[[fragment]] void surf_mesh_decal([[resource_table]] KernelGlobals &kg,
                                  [[resource_table]] const DecalProjection &decal,
                                  [[resource_table]] DecalSurface &surface,
                                  [[resource_table]] gbuffer::PackParameters &gbuf_params,
                                  [[resource_table]] RenderPassOutput &render_passes,
                                  [[resource_table]] const Uniform &uni,
                                  [[resource_table]] const Sampling &sampling,
                                  [[resource_table]] const UtilityTexture &util_tx,
                                  [[resource_table]] const PipelineConstants &pipe,
                                  [[in]] const VertOutCommon &interp,
                                  [[front_facing]] const bool front_face,
                                  [[frag_coord]] const float4 frag_co)
{
#if defined(MAT_MESH_DECAL) && !defined(MAT_ORTHO_DECAL)
  mesh_decal_valid = false;
  int2 texel = int2(frag_co.xy);
  float scene_z = texelFetch(surface.decal_depth_tx, texel, 0).r;
  /* Reverse-Z. Tolerate depth quantization on faces copied from the receiver. */
  if (scene_z <= 0.0f || frag_co.z + 1e-6f < scene_z) {
    return;
  }
  const ViewMatrices view = kg.view.get(0);
  float2 uv = frag_co.xy / float2(textureSize(surface.decal_depth_tx, 0));
  float3 receiver_P = view.point_screen_to_world(float3(uv, reverse_z::read(scene_z)));
  /* A decal extending past a silhouette can still pass the depth test against a
   * distant object. Limit the actual ray segment before running the material. */
  float3 gap = receiver_P - interp.P;
  if (dot(gap, gap) > square(decal.decal_max_distance)) {
    return;
  }
  float3 N = normalize(texelFetch(surface.decal_surface_tx, texel, 0).xyz * 2.0f - 1.0f);
  draw::ID id{interp.resource_id_raw};
  bool mirrored = (kg.infos.get(id.resource_id<1>()).flag & OBJECT_NEGATIVE_SCALE) != 0;
  ShadingData sd = init_globals(pipe, uni, interp, view, front_face != mirrored, frag_co);
  init_globals_mesh(interp, sd, float3(0.0f));
  sd.decal_receiver_P = receiver_P;
  /* The prepass can store the original mesh normal. Match the visible side used by
   * two-sided deferred shading before packing the receiver or evaluating Decal Info. */
  if (dot(N, view.world_incident_vector(sd.decal_receiver_P)) < 0.0f) {
    N = -N;
  }
  sd.decal_receiver_N = N;
  shade_mesh_decal(kg, decal, surface, sampling, util_tx, sd);
#endif
}

/* Evaluate a shared edge with identical operands in both triangles. A half-open ownership
 * rule prevents cracks and double compositing, even across split UV corners. */
float decal_edge(float2 a, float2 b, float2 p, bool &inclusive)
{
  inclusive = a.y < b.y || (a.y == b.y && a.x < b.x);
  float2 start = inclusive ? a : b;
  float2 edge = (inclusive ? b : a) - start;
  float2 delta = p - start;
  float value = edge.x * delta.y - edge.y * delta.x;
  return inclusive ? value : -value;
}

[[fragment]] void surf_ortho_decal([[resource_table]] KernelGlobals &kg,
                                   [[resource_table]] const DecalProjection &decal,
                                   [[resource_table]] const OrthoDecalProjection &projection,
                                   [[resource_table]] DecalSurface &surface,
                                   [[resource_table]] gbuffer::PackParameters &gbuf_params,
                                   [[resource_table]] RenderPassOutput &render_passes,
                                   [[resource_table]] const Uniform &uni,
                                   [[resource_table]] const Sampling &sampling,
                                   [[resource_table]] const UtilityTexture &util_tx,
                                   [[in]] const OrthoDecalInterp &interp,
                                   [[frag_coord]] const float4 frag_co)
{
#ifdef MAT_ORTHO_DECAL
  mesh_decal_valid = false;
  int2 texel = int2(frag_co.xy);
  float scene_z = texelFetch(surface.decal_depth_tx, texel, 0).r;
  if (scene_z <= 0.0f) {
    return;
  }
  const ViewMatrices view = kg.view.get(0);
  float2 uv = frag_co.xy / float2(textureSize(surface.decal_depth_tx, 0));
  float3 view_P = view.point_screen_to_view(float3(uv, reverse_z::read(scene_z)));
  float3 P = view.point_view_to_world(view_P);
  draw::ID id{interp.resource_id_raw};
  const ObjectMatrices object = kg.model.get(id.resource_id<1>());
  float3 local_P = object.point_world_to_object(P);
  float2 p = projection.plane(local_P);
  float2 a = projection.plane(interp.p0);
  float2 b = projection.plane(interp.p1);
  float2 c = projection.plane(interp.p2);
  bool own0, own1, own2;
  float3 edges;
  edges.x = decal_edge(b, c, p, own0);
  edges.y = decal_edge(c, a, p, own1);
  edges.z = decal_edge(a, b, p, own2);
  float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
  if (abs(area) <= 1e-7f * max(dot(b - a, b - a), dot(c - a, c - a))) {
    return;
  }
  bool positive = area > 0.0f;
  float3 weights = edges / area;
  if (any(lessThan(weights, float3(0.0f))) || (edges.x == 0.0f && own0 != positive) ||
      (edges.y == 0.0f && own1 != positive) || (edges.z == 0.0f && own2 != positive))
  {
    return;
  }

  /* Signed distance from the interpolated triangle, not from the object's origin. */
  float3 axis = projection.direction();
  float3 source = interp.p0 * weights.x + interp.p1 * weights.y + interp.p2 * weights.z;
  float depth = dot(local_P - source, axis);
  float3 limits = projection.decal_limits;
  float3 direction = safe_normalize(to_float3x3(object.model) * axis);
  float3 N = normalize(texelFetch(surface.decal_surface_tx, texel, 0).xyz * 2.0f - 1.0f);
  float facing = dot(N, -direction);
  if (facing <= 0.0f) {
    return;
  }
  if (depth < -limits.y || depth > limits.x) {
    /* Propagate depth rounding and raster subpixel snapping through the perspective
     * divide onto the source plane. The absolute projected area is the plane normal's
     * local axial component, so this also handles slopes and non-uniform scales. */
    constexpr float ndc_error = 2.4e-7f;
    /* Half a 1/256-pixel sample in NDC. */
    float2 xy_error = (1.0f / 256.0f) / float2(textureSize(surface.decal_depth_tx, 0));
    float clip_w = view.is_perspective() ? -view_P.z : 1.0f;
    float3 dz = view.wininv[2].xyz - view_P * view.wininv[2].w;
    float3 plane = cross(interp.p1 - interp.p0, interp.p2 - interp.p0);
    float3 view_plane = object.normal_object_to_view(view, plane);
    float2 slope = view_plane.xy * float2(view.wininv[0][0], view.wininv[1][1]);
    float tolerance = abs(clip_w / area) *
                      (ndc_error * abs(dot(view_plane, dz)) + dot(xy_error, abs(slope)));
    float cap = clamp(depth, -limits.y, limits.x);
    if (abs(depth - cap) > tolerance) {
      return;
    }
    depth = cap;
  }

  bool front = dot(N, view.world_incident_vector(P)) >= 0.0f;
  N = front ? N : -N;
  ShadingData sd = {};
  sd.frag_co = frag_co;
  sd.resource_id_raw = interp.resource_id_raw;
  sd.front_facing = front;
  sd.P = P;
  sd.N = sd.Ni = sd.Ng = N;
  sd.npr_diffusion_weight = 1.0f;
  sd.decal_receiver_P = P;
  sd.decal_receiver_N = N;
  sd.decal_direction = direction;
  sd.decal_projected_depth = (depth + limits.y) / (limits.x + limits.y);
  sd.decal_fade = smoothstep(0.0f, max(limits.z, 1e-6f), facing);
  sd.barycentric_coords = weights.xy;
  const ObjectInfos infos = kg.infos.get(id.resource_id<1>());
  HitMeshVertex hit;
  hit.mesh = MeshVertex{source, to_float3x3(object.model_inverse),
                        source * infos.orco_mul + infos.orco_add};
  hit.vertex_indices = int3(interp.indices);
  hit.barycentric_weights = weights;
  attrib_load(hit);
  shade_mesh_decal(kg, decal, surface, sampling, util_tx, sd);
#endif
}

}  // namespace eevee
