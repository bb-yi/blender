/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Shared deferred light combine helpers used by both the regular combine pass and the NPR pass.
 */

#pragma once

#include "infos/eevee_filter_material_infos.hh"
#include "infos/eevee_surf_deferred_infos.hh"

#include "eevee_colorspace_lib.glsl"
#include "eevee_gbuffer_read_lib.glsl"
#include "eevee_renderpass_lib.glsl"
#include "gpu_shader_shared_exponent.bsl.hh"

#define TEX_HANDLE_DIFFUSE_COLOR 11u
#define TEX_HANDLE_DIFFUSE_DIRECT 12u
#define TEX_HANDLE_DIFFUSE_INDIRECT 13u
#define TEX_HANDLE_SPECULAR_COLOR 14u
#define TEX_HANDLE_SPECULAR_DIRECT 15u
#define TEX_HANDLE_SPECULAR_INDIRECT 16u
#define TEX_HANDLE_NORMAL 18u

float3 load_radiance_direct(int2 texel, uchar bin)
{
#ifdef MAT_PROBE_CAPTURE
  uint data = 0u;
  switch (bin) {
    case 0:
      data = texelFetch(direct_radiance_1_tx, texel, 0).r;
      break;
    case 1:
      data = texelFetch(direct_radiance_2_tx, texel, 0).r;
      break;
    case 2:
      data = texelFetch(direct_radiance_3_tx, texel, 0).r;
      break;
    default:
      break;
  }
#else
  uint data = texelFetch(direct_radiance_txs, int3(texel, bin), 0).r;
#endif
  return rgb9e5_decode(data);
}

float3 load_radiance_indirect(int2 texel, uchar i)
{
  switch (i) {
    case 0:
      return texelFetch(indirect_radiance_1_tx, texel, 0).rgb;
    case 1:
      return texelFetch(indirect_radiance_2_tx, texel, 0).rgb;
    case 2:
      return texelFetch(indirect_radiance_3_tx, texel, 0).rgb;
    default:
      return float3(0.0f);
  }
  return float3(0.0f);
}

float4 npr_gbuffer_fetch_data(int2 texel, uchar layer)
{
#if defined(GPU_NVIDIA) && defined(GPU_OPENGL)
  /* Keep parity with gbuffer::Reader::fetch_data(). */
  layer = min(layer, 9999);
#endif
  return texelFetch(gbuf_closure_tx, int3(texel, int(layer)), 0);
}

float4 npr_gbuffer_fetch_normal(int2 texel, uchar layer)
{
#if defined(GPU_NVIDIA) && defined(GPU_OPENGL)
  /* Keep parity with gbuffer::Reader::fetch_normal(). */
  layer = min(layer, 9999);
#endif
  return texelFetch(gbuf_normal_tx, int3(texel, int(layer)), 0);
}

float4 npr_gbuffer_fetch_additional_data(int2 texel)
{
  return texelFetch(gbuf_normal_tx, int3(texel, textureSize(gbuf_normal_tx, 0).z - 1), 0);
}

ClosureUndetermined npr_gbuffer_read_layer(uchar normal_id,
                                           uchar closure_len,
                                           uchar bin_mode,
                                           int2 texel,
                                           uchar layer_id)
{
  if (bin_mode == 0u /* GBUF_NONE */) {
    return closure_new(ClosureType(CLOSURE_NONE_ID));
  }

  gbuffer::ClosurePacking cl_in;
  cl_in.mode = bin_mode;
  cl_in.N = gbuffer::normal_unpack(npr_gbuffer_fetch_normal(texel, normal_id).xy);
  cl_in.data0 = npr_gbuffer_fetch_data(texel, layer_id);
  if (cl_in.use_data1()) {
    cl_in.data1 = npr_gbuffer_fetch_data(texel, layer_id + closure_len);
  }
  return gbuffer::detail::unpack_closure(cl_in);
}

gbuffer::Layers npr_gbuffer_read_layers(int2 texel)
{
  gbuffer::Layers layers;
  layers.header = gbuffer::Header::from_data(texelFetch(gbuf_header_tx, int3(texel, 0), 0).r);
  uint3 layer_types = layers.header.bin_types_per_layer();
  uchar closure_count = layers.header.closure_len();
  uint3 bin_indices = layers.header.bin_index_per_layer();

  for (int i = 0; i < 3 /* GBUFFER_LAYER_MAX */; i++) [[unroll]] {
    layers.layer[i] = npr_gbuffer_read_layer(layers.header.tangent_space_id(i),
                                             closure_count,
                                             uchar(layer_types[i]),
                                             texel,
                                             uchar(i));
#if defined(NPR_SHADER) || defined(MAT_FILTER_NPR_LIGHTING)
    if (use_pt_npr_channels && !layers.header.has_npr_payload() &&
        layers.layer[i].type != CLOSURE_NONE_ID)
    {
      layers.layer[i].color = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_COLOR_LAYER + bin_indices[i]), 0).r);
    }
#endif
    if (layers.header.has_npr_payload() && layers.layer[i].type != CLOSURE_NONE_ID) {
      uint bin = bin_indices[i];
      layers.layer[i].color = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_COLOR_LAYER + bin), 0).r);
      layers.layer[i].npr.enabled = layers.header.npr_direct_enabled(bin);
      layers.layer[i].npr.indirect_weight = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_INDIRECT_WEIGHT_LAYER), 0).r)[bin];
      layers.layer[i].npr.light_policy.code = texelFetch(
          gbuf_header_tx, int3(texel, GBUF_NPR_LIGHT_POLICY_LAYER + bin), 0).r;
      layers.layer[i].npr.light_policy.strength = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_SHADOW_STRENGTH_LAYER), 0).r)[bin];
      layers.layer[i].npr.light_policy.direct_gain = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_DIRECT_GAIN_LAYER), 0).r)[bin];
      layers.layer[i].npr.additive = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_ADDITIVE_LAYER + bin), 0).r);
      if (layers.layer[i].npr.enabled) {
        layers.layer[i].npr.multiplier = rgb9e5_decode(
            texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_MULTIPLIER_LAYER + bin), 0).r);
      }
    }
    if (layers.header.has_npr_sss_additive() &&
        layers.layer[i].type == CLOSURE_BSSRDF_BURLEY_ID)
    {
      layers.layer[i].npr.additive = rgb9e5_decode(
          texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_ADDITIVE_LAYER), 0).r);
    }
  }
  return layers;
}

Thickness npr_gbuffer_read_thickness(gbuffer::Header header, int2 texel)
{
  if (!header.has_additional_data()) {
    return Thickness::zero();
  }
  return gbuffer::AdditionalInfo::unpack(npr_gbuffer_fetch_additional_data(texel).rg).thickness;
}

float npr_gbuffer_read_surface_depth(gbuffer::Header header, int2 texel, float fallback_depth)
{
  if (!header.use_surface_depth()) {
    return fallback_depth;
  }
  return gbuffer::AdditionalInfo::unpack(npr_gbuffer_fetch_additional_data(texel).rg)
      .surface_depth;
}

struct DeferredCombine {
  float3 diffuse_color;
  float3 diffuse_direct;
  float3 diffuse_indirect;
  float3 specular_color;
  float3 specular_direct;
  float3 specular_indirect;
  float3 out_direct;
  float3 out_indirect;
  float3 average_normal;
};

DeferredCombine deferred_combine(int2 texel)
{
  const gbuffer::Layers gbuf = npr_gbuffer_read_layers(texel);
  const uchar closure_count = gbuf.header.closure_len();
  const uint3 bin_indices = gbuf.header.bin_index_per_layer();
  const bool npr_radiance_outputs = gbuf.header.has_npr_payload() ||
                                    gbuf.header.has_npr_sss_additive();

  DeferredCombine dc;
  dc.diffuse_color = float3(0.0f);
  dc.diffuse_direct = float3(0.0f);
  dc.diffuse_indirect = float3(0.0f);
  dc.specular_color = float3(0.0f);
  dc.specular_direct = float3(0.0f);
  dc.specular_indirect = float3(0.0f);
  dc.out_direct = float3(0.0f);
  dc.out_indirect = float3(0.0f);
  dc.average_normal = float3(0.0f);

#if defined(NPR_SHADER) || defined(MAT_FILTER_NPR_LIGHTING)
  if (use_pt_npr_channels && gbuf.header.has_surface_diffusion()) {
    /* These bins are already colored, including additive contributions and indirect gain. */
    for (int i = 0; i < 3; i++) [[unroll]] {
      if (i < closure_count && gbuf.layer[i].type != CLOSURE_NONE_ID) {
        ClosureUndetermined cl = gbuf.layer[i];
        dc.average_normal += cl.N * reduce_add(cl.color);
        const uint bin = bin_indices[i];
        float3 direct = rgb9e5_decode(
            texelFetch(gbuf_header_tx, int3(texel, GBUF_DIFFUSION_DIRECT_LAYER + bin), 0).r);
        float3 indirect = rgb9e5_decode(
            texelFetch(gbuf_header_tx, int3(texel, GBUF_DIFFUSION_INDIRECT_LAYER + bin), 0).r);
        if (gbuffer::is_diffuse_family(cl.type)) {
          dc.diffuse_color += cl.color;
          dc.diffuse_direct += direct;
          dc.diffuse_indirect += indirect;
        }
        else {
          dc.specular_color += cl.color;
          dc.specular_direct += direct;
          dc.specular_indirect += indirect;
        }
      }
    }
    dc.out_direct = dc.diffuse_direct + dc.specular_direct;
    dc.out_indirect = dc.diffuse_indirect + dc.specular_indirect;
  }
  else if (use_pt_npr_channels) {
    /* PT exports one radiance per lobe family. Sum the weights before demodulating so coat
     * and glass never consume the same specular radiance twice. */
    float3 diffuse_weight = float3(0.0f);
    float3 specular_weight = float3(0.0f);
    for (int i = 0; i < 3; i++) [[unroll]] {
      if (i < closure_count) {
        ClosureUndetermined cl = gbuf.layer[i];
        dc.average_normal += cl.N * reduce_add(cl.color);
        if (gbuffer::is_diffuse_family(cl.type)) {
          dc.diffuse_color += cl.color;
          diffuse_weight += cl.color * cl.npr.indirect_weight;
          dc.diffuse_direct += cl.npr.additive;
        }
        else if (cl.type != CLOSURE_NONE_ID) {
          dc.specular_color += cl.color;
          specular_weight += cl.color * cl.npr.indirect_weight;
          dc.specular_direct += cl.npr.additive;
        }
      }
    }
#  ifdef MAT_NPR_SPLIT_LIGHT
    uint4 components = texelFetch(pt_npr_components_tx, int3(texel, 0), 0);
    float3 diff_direct = rgb9e5_decode(components.x);
    float3 diff_indirect = rgb9e5_decode(components.y);
    float3 spec_direct = rgb9e5_decode(components.z);
    float3 spec_indirect = rgb9e5_decode(components.w);
    float3 inv_diff = step(float3(1e-8f), dc.diffuse_color) / max(dc.diffuse_color, float3(1e-8f));
    float3 inv_spec = step(float3(1e-8f), dc.specular_color) / max(dc.specular_color, float3(1e-8f));
    dc.out_direct = diff_direct + spec_direct;
    if (gbuf.header.has_npr_payload()) {
      dc.diffuse_direct = diff_direct;
      dc.specular_direct = spec_direct;
      dc.diffuse_indirect = diff_indirect;
      dc.specular_indirect = spec_indirect;
      dc.out_indirect = diff_indirect + spec_indirect;
    }
    else {
      dc.diffuse_direct += diff_direct * (npr_radiance_outputs ? float3(1.0f) : inv_diff);
      dc.specular_direct += spec_direct * (npr_radiance_outputs ? float3(1.0f) : inv_spec);
      dc.diffuse_indirect = diff_indirect * inv_diff;
      dc.specular_indirect = spec_indirect * inv_spec;
      dc.out_indirect = dc.diffuse_indirect * diffuse_weight + dc.specular_indirect * specular_weight;
      if (npr_radiance_outputs) {
        dc.diffuse_indirect *= diffuse_weight;
        dc.specular_indirect *= specular_weight;
        dc.out_direct = dc.diffuse_direct + dc.specular_direct;
      }
    }
#  endif
  }
#else
  const bool use_pt_npr_channels = false;
#endif
  if (!use_pt_npr_channels) {
    /* Match the BSL deferred combine shader: keep the layer reads unrolled so all packed
     * GBuffer layers remain visible to the translator and driver. */
    for (int i = 0; i < 3 /* GBUFFER_LAYER_MAX */; i++) [[unroll]] {
      if (i < closure_count) {
        ClosureUndetermined cl = gbuf.layer[i];
        if (cl.type != CLOSURE_NONE_ID) {

          uchar layer_index = bin_indices[i];
          float3 closure_direct_light = load_radiance_direct(texel, layer_index);
          float3 closure_indirect_light = use_split_radiance ?
                                              load_radiance_indirect(texel, layer_index) :
                                              float3(0.0f);
          closure_indirect_light *= cl.npr.indirect_weight;

          dc.average_normal += cl.N * reduce_add(cl.color);

          switch (cl.type) {
            case CLOSURE_BSDF_TRANSLUCENT_ID:
            case CLOSURE_BSSRDF_BURLEY_ID:
            case CLOSURE_BSDF_DIFFUSE_ID:
              dc.diffuse_color += cl.color;
              /* A precolored replacement cannot be expressed as illumination divided by albedo
               * (black albedo is valid). NPR direct outputs therefore carry final radiance. */
              dc.diffuse_direct += npr_radiance_outputs ?
                                       closure_direct_light * cl.color + cl.npr.additive :
                                       closure_direct_light;
              dc.diffuse_indirect += npr_radiance_outputs ?
                                         closure_indirect_light * cl.color :
                                         closure_indirect_light;
              break;
            case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
            case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID:
            case CLOSURE_BSDF_THIN_GLASS_TRANSMISSION_ID:
              dc.specular_color += cl.color;
              dc.specular_direct += npr_radiance_outputs ?
                                        closure_direct_light * cl.color + cl.npr.additive :
                                        closure_direct_light;
              dc.specular_indirect += npr_radiance_outputs ?
                                          closure_indirect_light * cl.color :
                                          closure_indirect_light;
              break;
            case CLOSURE_NONE_ID:
              break;
          }

          if ((cl.type == CLOSURE_BSDF_TRANSLUCENT_ID ||
               cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) &&
              (npr_gbuffer_read_thickness(gbuf.header, texel).value() != 0.0f))
          {
            /* We model two transmission events, so the surface color needs to be applied twice. */
            cl.color *= cl.color;
          }

          dc.out_direct += closure_direct_light * cl.color + cl.npr.additive;
          dc.out_indirect += closure_indirect_light * cl.color;
        }
      }
    }
  }

  if (gbuf.header.has_npr_payload()) {
    dc.out_direct += rgb9e5_decode(
        texelFetch(gbuf_header_tx, int3(texel, GBUF_NPR_RIM_LAYER), 0).r);
  }

  float normal_len = length(dc.average_normal);
  dc.average_normal = (normal_len < 1e-5f) ? gbuf.surface_N() : (dc.average_normal / normal_len);

  return dc;
}

void deferred_combine_clamp(DeferredCombine &dc)
{
  float clamp_direct = uniform_buf.clamp.surface_direct;
  float clamp_indirect = uniform_buf.clamp.surface_indirect;

  dc.out_direct = colorspace_brightness_clamp_max(dc.out_direct, clamp_direct);
  dc.out_indirect = colorspace_brightness_clamp_max(dc.out_indirect, clamp_indirect);

  /* Keep the port's post-clamp scaling identical to the main deferred combine shader. */
  dc.out_direct *= uniform_buf.clamp.direct_scale;
  dc.out_indirect *= uniform_buf.clamp.indirect_scale;

  dc.diffuse_direct = colorspace_brightness_clamp_max(dc.diffuse_direct, clamp_direct);
  dc.diffuse_indirect = colorspace_brightness_clamp_max(dc.diffuse_indirect, clamp_indirect);
  dc.specular_direct = colorspace_brightness_clamp_max(dc.specular_direct, clamp_direct);
  dc.specular_indirect = colorspace_brightness_clamp_max(dc.specular_indirect, clamp_indirect);

  dc.diffuse_direct *= uniform_buf.clamp.direct_scale;
  dc.diffuse_indirect *= uniform_buf.clamp.indirect_scale;
  dc.specular_direct *= uniform_buf.clamp.direct_scale;
  dc.specular_indirect *= uniform_buf.clamp.indirect_scale;
}

float3 deferred_component(DeferredCombine dc, uint type)
{
  switch (type) {
    case TEX_HANDLE_DIFFUSE_COLOR:
      return dc.diffuse_color;
    case TEX_HANDLE_DIFFUSE_DIRECT:
      return dc.diffuse_direct;
    case TEX_HANDLE_DIFFUSE_INDIRECT:
      return dc.diffuse_indirect;
    case TEX_HANDLE_SPECULAR_COLOR:
      return dc.specular_color;
    case TEX_HANDLE_SPECULAR_DIRECT:
      return dc.specular_direct;
    case TEX_HANDLE_SPECULAR_INDIRECT:
      return dc.specular_indirect;
    case TEX_HANDLE_NORMAL:
      return dc.average_normal;
    default:
      return float3(0.0f);
  }
}

float4 deferred_combine_final_output(DeferredCombine dc)
{
  float4 out_combined = float4(dc.out_direct + dc.out_indirect, 0.0f);
  out_combined = any(isnan(out_combined)) ? float4(1.0f, 0.0f, 1.0f, 0.0f) : out_combined;
  return colorspace_safe_color(out_combined);
}
