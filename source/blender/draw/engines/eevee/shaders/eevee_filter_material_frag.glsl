/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_filter_material)

#include "draw_view_lib.glsl"
#include "eevee_attributes_world_lib.bsl.hh"
#include "eevee_nodetree_lib.bsl.hh"
#include "eevee_reverse_z_lib.glsl"
#include "eevee_sampling_lib.glsl"
#include "eevee_surf_lib.glsl"

float4 closure_to_rgba(KernelGlobals /*kg*/, ShadingData & /*sd*/, Closure cl)
{
  UNUSED_VARS(cl);
  return float4(0.0f);
}

/* Prototypes are not needed with the MSL wrapper class, where they are redeclarations. */
#ifndef GPU_METAL
float4 nodetree_filter(KernelGlobals kg, ShadingData &sd);
void nodetree_filter_outputs(KernelGlobals kg, ShadingData &sd);
float4 filter_local_fetch(float2 uv, int index);
#endif

#define TEXTURE_HANDLE_EVAL_DEFINED
#ifdef MAT_FILTER_NPR_CAPTURE
#  define FILTER_LOCAL_DOMAIN 1
#else
#  define FILTER_LOCAL_DOMAIN 0
#endif

int2 filter_output_extent()
{
  return filter_pass_size;
}

void input_aov_impl(uint hash, out TextureHandle color, out TextureHandle value)
{
  uint total_len = uniform_buf.render_pass.aovs.color_len + uniform_buf.render_pass.aovs.value_len;
  uint hash_index;
  for (hash_index = 0u; hash_index < AOV_MAX && hash_index < total_len; hash_index += 4u) {
    bool4 cmp_mask = equal(uniform_buf.render_pass.aovs.hash[hash_index >> 2u], uint4(hash));
    if (any(cmp_mask)) {
      hash_index += (cmp_mask[0] ? 0u : (cmp_mask[1] ? 1u : (cmp_mask[2] ? 2u : 3u)));
      break;
    }
  }

  if (hash_index < total_len) {
    bool is_value = hash_index >= uint(uniform_buf.render_pass.aovs.color_len);
    uint aov_index = hash_index - (is_value ? uint(uniform_buf.render_pass.aovs.color_len) : 0u);
    int render_pass_index = (is_value ? uniform_buf.render_pass.value_len :
                                        uniform_buf.render_pass.color_len) +
                            int(aov_index);
    color = is_value ? TEXTURE_HANDLE_DEFAULT :
                       TextureHandle_new(TEX_HANDLE_RP_COLOR, render_pass_index);
    value = is_value ? TextureHandle_new(TEX_HANDLE_RP_VALUE, render_pass_index) :
                       TEXTURE_HANDLE_DEFAULT;
    return;
  }

  color = TEXTURE_HANDLE_DEFAULT;
  value = TEXTURE_HANDLE_DEFAULT;
}

TextureHandle filter_graph_input_resolve(TextureHandle tex)
{
  if (tex.type != TEX_HANDLE_FILTER_GRAPH_INPUT) {
    return tex;
  }
  if (tex.index < 0 || tex.index >= FILTER_GRAPH_INPUT_MAX) {
    return TEXTURE_HANDLE_DEFAULT;
  }

  TextureHandle resolved = TextureHandle_new(filter_graph_input_buf[tex.index].type,
                                         filter_graph_input_buf[tex.index].index);
  return (resolved.type != TEX_HANDLE_FILTER_GRAPH_INPUT) ? resolved : TEXTURE_HANDLE_DEFAULT;
}

int TextureHandle_alpha_mode(TextureHandle tex)
{
  if (tex.type == TEX_HANDLE_FILTER_GRAPH_INPUT) {
    if (tex.index < 0 || tex.index >= FILTER_GRAPH_INPUT_MAX) {
      return FILTER_GRAPH_ALPHA_MODE_OPACITY;
    }
    return filter_graph_input_buf[tex.index].alpha_mode;
  }

  tex = filter_graph_input_resolve(tex);
  if (tex.type == TEX_HANDLE_SCENE && tex.index == 0) {
    return FILTER_GRAPH_ALPHA_MODE_TRANSMITTANCE;
  }
  if (tex.type == TEX_HANDLE_SCENE && tex.index == 1) {
    return FILTER_GRAPH_ALPHA_MODE_DEPTH;
  }
  return FILTER_GRAPH_ALPHA_MODE_OPACITY;
}

bool TextureHandle_stores_transmittance_alpha(TextureHandle tex)
{
  return FILTER_LOCAL_DOMAIN == 0 && TextureHandle_alpha_mode(tex) == FILTER_GRAPH_ALPHA_MODE_TRANSMITTANCE;
}

bool TextureHandle_is_scene_depth(TextureHandle tex)
{
  return TextureHandle_alpha_mode(tex) == FILTER_GRAPH_ALPHA_MODE_DEPTH;
}

int TextureHandle_source_kind(TextureHandle tex)
{
  if (tex.type == TEX_HANDLE_FILTER_GRAPH_INPUT) {
    if (tex.index < 0 || tex.index >= FILTER_GRAPH_INPUT_MAX) {
      return FILTER_GRAPH_SOURCE_COLOR;
    }
    return filter_graph_input_buf[tex.index].source_kind;
  }

  tex = filter_graph_input_resolve(tex);
  if (tex.type == TEX_HANDLE_SCENE) {
    if (tex.index == 0) {
      return FILTER_GRAPH_SOURCE_COLOR;
    }
    if (tex.index == 1) {
      return FILTER_GRAPH_SOURCE_DEPTH;
    }
    return FILTER_GRAPH_SOURCE_DATA;
  }
  if (tex.type == TEX_HANDLE_RP_VALUE) {
    return FILTER_GRAPH_SOURCE_VALUE;
  }
  if (tex.type == TEX_HANDLE_FILTER_GRAPH_TEXTURE) {
    return FILTER_GRAPH_SOURCE_INTERMEDIATE;
  }
  return FILTER_GRAPH_SOURCE_COLOR;
}

bool filter_graph_use_linear_resample(int source_kind)
{
  return source_kind == FILTER_GRAPH_SOURCE_COLOR ||
         source_kind == FILTER_GRAPH_SOURCE_INTERMEDIATE;
}

int2 filter_graph_output_extent()
{
  return FILTER_LOCAL_DOMAIN == 0 ? filter_output_extent() : textureSize(scene_color_tx, 0);
}

float2 filter_pixel_position()
{
  if (FILTER_LOCAL_DOMAIN == 0) {
    return gl_FragCoord.xy;
  }
  return float2(filter_local_origin) + gl_FragCoord.xy * filter_capture_grid.xy +
         filter_capture_grid.zw;
}

float4 filter_local_sample(float2 uv, int layer, int source_kind, int input_index)
{
  float4 transform = filter_graph_input_buf[input_index].parameter;
  float2 pixel = uv * float2(filter_graph_output_extent()) - float2(filter_local_origin);
  float2 local_uv = pixel * transform.xy + transform.zw;
  float4 color = filter_local_fetch(local_uv, layer);
  if (source_kind == FILTER_GRAPH_SOURCE_DATA) {
    return color;
  }
  return color.a > 0.0f ? float4(color.rgb / color.a, color.a) : float4(0.0f);
}

float3 filter_region_data()
{
#ifdef MAT_FILTER_NPR_CAPTURE
  int2 p = int2(filter_pixel_position()) - filter_local_origin;
  uint coverage = texelFetch(filter_coverage_tx, p, 0).r;
  int2 offset = coverage == 2u ? texelFetch(filter_origin_tx, p, 0).xy : int2(0);
  return float3(float2(offset), float(coverage));
#else
  return float3(0.0f);
#endif
}

float4 filter_surface_attribute(int index)
{
  int layer = textureSize(rp_color_tx, 0).z - filter_graph_input_buf[index].surface_layer;
  int2 source = int2(filter_pixel_position()) - int2(filter_region_data().xy);
  return texelFetch(rp_color_tx, int3(source, layer), 0);
}

#ifdef MAT_FILTER_NPR_CAPTURE
bool filter_local_passthrough()
{
  int2 p = int2(filter_pixel_position()) - filter_local_origin;
  uint coverage = texelFetch(filter_coverage_tx, p, 0).r;
  if (coverage == 0u) {
    float4 value = float4(0.0f);
    imageStore(filter_graph_output_img, int3(int2(gl_FragCoord.xy), 0), value);
    out_color = value;
    return true;
  }
  return false;
}
#endif

int2 filter_graph_source_texel(float2 uv, int2 source_extent)
{
  return clamp(int2(uv * float2(source_extent)), int2(0), source_extent - int2(1));
}

/* Direct inputs use negative indices to distinguish them from packed array layers. */
int2 filter_source_extent(TextureHandle tex)
{
#ifndef MAT_FILTER_NPR_CAPTURE
  tex = filter_graph_input_resolve(tex);
  if (tex.type == TEX_HANDLE_FILTER_GRAPH_TEXTURE) {
    if (tex.index >= 0) {
      return filter_graph_input_buf[tex.index].packed_extent;
    }
    switch ((-1 - tex.index) % 4) {
      case 0: return textureSize(filter_direct_0_tx, 0).xy;
      case 1: return textureSize(filter_direct_1_tx, 0).xy;
      case 2: return textureSize(filter_direct_2_tx, 0).xy;
      default: return textureSize(filter_direct_3_tx, 0).xy;
    }
  }
#endif
  return textureSize(scene_color_tx, 0);
}

float4 filter_texture_sample(sampler2DArray image_array, int layer, float2 uv, bool linear_sample)
{
  if (linear_sample) {
    return texture(image_array, float3(uv, float(layer)));
  }
  int2 pixel = filter_graph_source_texel(uv, textureSize(image_array, 0).xy);
  return texelFetch(image_array, int3(pixel, layer), 0);
}

float4 filter_graph_sample(int index, float2 uv, bool linear_sample)
{
  if (index >= 0) {
    int2 size = filter_graph_input_buf[index].packed_extent;
    if (!linear_sample) {
      int2 pixel = filter_graph_source_texel(uv, size);
      return texelFetch(filter_graph_input_tx, int3(pixel, index), 0);
    }
    float2 center = clamp(uv * float2(size), float2(0.5f), float2(size) - 0.5f);
    float2 mapped = center / float2(textureSize(filter_graph_input_tx, 0).xy);
    return texture(filter_graph_input_tx, float3(mapped, float(index)));
  }
#ifndef MAT_FILTER_NPR_CAPTURE
  int layer = (-1 - index) / 4;
  switch ((-1 - index) % 4) {
    case 0: return filter_texture_sample(filter_direct_0_tx, layer, uv, linear_sample);
    case 1: return filter_texture_sample(filter_direct_1_tx, layer, uv, linear_sample);
    case 2: return filter_texture_sample(filter_direct_2_tx, layer, uv, linear_sample);
    default: return filter_texture_sample(filter_direct_3_tx, layer, uv, linear_sample);
  }
#else
  return float4(0.0f);
#endif
}

float filter_scene_depth_value(float2 uv)
{
  return reverse_z::read(texture(depth_tx, uv).r);
}

float filter_scene_depth_linear(float2 uv)
{
  return -drw_depth_screen_to_view(filter_scene_depth_value(uv));
}

float4 filter_scene_depth_color(float2 uv)
{
  float depth = filter_scene_depth_linear(uv);
  return float4(float3(depth), 1.0f);
}

float4 filter_scene_normal_color(int2 texel, float2 uv)
{
#ifdef MAT_FILTER_NPR_CAPTURE
  if (FILTER_LOCAL_DOMAIN != 0) {
    int2 p = filter_graph_source_texel(uv, textureSize(filter_normal_tx, 0));
    float3 packed_normal = texelFetch(filter_normal_tx, p, 0).rgb;
    return float4(normalize(packed_normal * 2.0f - 1.0f), 1.0f);
  }
#endif
  if (uniform_buf.render_pass.normal_id >= 0) {
    return float4(texelFetch(rp_color_tx, int3(texel, uniform_buf.render_pass.normal_id), 0).rgb,
                  1.0f);
  }

  float depth = filter_scene_depth_value(uv);
  if (depth >= 1.0f) {
    return float4(0.0f);
  }

  float3 position = drw_point_screen_to_world(float3(uv, depth));
  float3 normal = normalize(cross(gpu_dfdx(position), gpu_dfdy(position)));
  return float4(normal, 1.0f);
}

float4 filter_scene_position_color(int2 texel, float2 uv)
{
  if (uniform_buf.render_pass.position_id >= 0) {
    return float4(texelFetch(rp_color_tx, int3(texel, uniform_buf.render_pass.position_id), 0).rgb,
                  1.0f);
  }

  float depth = filter_scene_depth_value(uv);
  if (depth >= 1.0f) {
    return float4(0.0f);
  }

  return float4(drw_point_screen_to_world(float3(uv, depth)), 1.0f);
}

void filter_surface_init(ShadingData &sd)
{
  int2 p = int2(filter_pixel_position()) - int2(filter_region_data().xy);
  float2 uv = (float2(p) + 0.5f) / float2(filter_graph_output_extent());
  sd.P = filter_scene_position_color(p, uv).xyz;
  sd.N = filter_scene_normal_color(p, uv).xyz;
  sd.Ni = sd.Ng = sd.N;
  sd.ray_length = distance(sd.P, drw_view_position());
}

#ifdef MAT_FILTER_NPR_LIGHTING
bool filter_is_deferred_component(TextureHandle tex)
{
  return tex.type == TEX_HANDLE_NORMAL ||
         (tex.type >= TEX_HANDLE_DIFFUSE_COLOR && tex.type <= TEX_HANDLE_SPECULAR_INDIRECT);
}

float4 filter_deferred_component(float2 uv, uint type)
{
  int2 p = filter_graph_source_texel(uv, textureSize(depth_tx, 0));
  if (reverse_z::read(texelFetch(depth_tx, p, 0).r) >= 1.0f) {
    return float4(0.0f);
  }
  DeferredCombine dc = deferred_combine(p);
  deferred_combine_clamp(dc);
  return float4(deferred_component(dc, type), 1.0f);
}
#endif

float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 offset, bool texel_offset)
{
  int input_index = tex.index;
  int source_kind = TextureHandle_source_kind(tex);
  tex = filter_graph_input_resolve(tex);
  if (tex.type == TEX_HANDLE_NULL) {
    return float4(0.0f);
  }

  int2 output_extent = filter_graph_output_extent();
  float2 pixel = filter_pixel_position();
  if (FILTER_LOCAL_DOMAIN != 0 && tex.type == TEX_HANDLE_SCENE && tex.index != 0) {
    pixel -= filter_region_data().xy;
  }
#ifdef MAT_FILTER_NPR_LIGHTING
  if (filter_is_deferred_component(tex)) {
    pixel -= filter_region_data().xy;
  }
#endif
  float2 uv = pixel / float2(output_extent);
  if (texel_offset) {
    uv += offset / float2(filter_source_extent(tex));
  }
  else {
    uv += offset;
  }
  if (FILTER_LOCAL_DOMAIN != 0 && tex.type == TEX_HANDLE_FILTER_GRAPH_TEXTURE) {
    return filter_local_sample(uv, tex.index, source_kind, input_index);
  }
  uv = clamp(uv, float2(0.0f), float2(1.0f));
#ifdef MAT_FILTER_NPR_LIGHTING
  if (filter_is_deferred_component(tex)) {
    return filter_deferred_component(uv, tex.type);
  }
#endif
  switch (tex.type) {
    case TEX_HANDLE_RP_COLOR: {
      int2 extent = int2(textureSize(rp_color_tx, 0).xy);
      if (filter_graph_use_linear_resample(source_kind)) {
        return texture(rp_color_tx, float3(uv, float(tex.index)));
      }
      return texelFetch(rp_color_tx, int3(filter_graph_source_texel(uv, extent), int(tex.index)), 0);
    }
    case TEX_HANDLE_RP_VALUE: {
      int2 extent = int2(textureSize(rp_value_tx, 0).xy);
      return float4(texelFetch(rp_value_tx,
                               int3(filter_graph_source_texel(uv, extent), int(tex.index)),
                               0)
                        .rrr,
                    1.0f);
    }
    case TEX_HANDLE_FILTER_GRAPH_TEXTURE: {
      return filter_graph_sample(tex.index, uv, filter_graph_use_linear_resample(source_kind));
    }
    case TEX_HANDLE_SCENE:
      if (tex.index == 0) {
        /* Return raw scene color. Alpha (transmittance) inversion is handled
         * by the Image Sample node, matching the original Scene Color behavior. */
        int2 extent = textureSize(scene_color_tx, 0);
        if (filter_graph_use_linear_resample(source_kind)) {
          float4 scene = texture(scene_color_tx, uv);
          if (FILTER_LOCAL_DOMAIN != 0) {
            scene.a = 1.0f - scene.a;
          }
          return scene;
        }
        int2 texel = filter_graph_source_texel(uv, extent);
        return texelFetch(scene_color_tx, texel, 0);
      }
      if (tex.index == 1) {
        return filter_scene_depth_color(uv);
      }
      if (tex.index == 2) {
        int2 texel = filter_graph_source_texel(uv, int2(textureSize(rp_color_tx, 0).xy));
        return filter_scene_normal_color(texel, uv);
      }
      if (tex.index == 5 && uniform_buf.render_pass.emission_id >= 0) {
        int2 p = filter_graph_source_texel(uv, textureSize(rp_color_tx, 0).xy);
        return texelFetch(rp_color_tx, int3(p, uniform_buf.render_pass.emission_id), 0);
      }
      if (tex.index == 4) {
        int2 texel = filter_graph_source_texel(uv, int2(textureSize(rp_color_tx, 0).xy));
        return filter_scene_position_color(texel, uv);
      }
      return float4(0.0f);
    default:
      return float4(0.0f);
  }
}

float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex)
{
  return TextureHandle_eval(kg, sd, tex, float2(0.0f), true);
}

/* Absolute UV sampling: use the provided uv directly (0-1 range), ignoring
 * gl_FragCoord. Enables procedural coordinate sampling (Voronoi, screen
 * coordinate nodes, etc.), matching the old Scene Color Vector input. */
float4 filter_sample_uv(TextureHandle tex, float2 uv, bool linear_sample)
{
  int input_index = tex.index;
  int source_kind = TextureHandle_source_kind(tex);
  tex = filter_graph_input_resolve(tex);
  if (tex.type == TEX_HANDLE_NULL) {
    return float4(0.0f);
  }

  if (FILTER_LOCAL_DOMAIN != 0 && tex.type == TEX_HANDLE_FILTER_GRAPH_TEXTURE) {
    return filter_local_sample(uv, tex.index, source_kind, input_index);
  }
  uv = clamp(uv, float2(0.0f), float2(1.0f));
#ifdef MAT_FILTER_NPR_LIGHTING
  if (filter_is_deferred_component(tex)) {
    return filter_deferred_component(uv, tex.type);
  }
#endif
  switch (tex.type) {
    case TEX_HANDLE_RP_COLOR: {
      int2 extent = int2(textureSize(rp_color_tx, 0).xy);
      if (linear_sample) {
        return texture(rp_color_tx, float3(uv, float(tex.index)));
      }
      return texelFetch(rp_color_tx, int3(filter_graph_source_texel(uv, extent), int(tex.index)), 0);
    }
    case TEX_HANDLE_RP_VALUE: {
      int2 extent = int2(textureSize(rp_value_tx, 0).xy);
      return float4(texelFetch(rp_value_tx,
                               int3(filter_graph_source_texel(uv, extent), int(tex.index)),
                               0)
                        .rrr,
                    1.0f);
    }
    case TEX_HANDLE_FILTER_GRAPH_TEXTURE: {
      return filter_graph_sample(tex.index, uv, linear_sample);
    }
    case TEX_HANDLE_SCENE:
      if (tex.index == 0) {
        int2 extent = textureSize(scene_color_tx, 0);
        if (linear_sample) {
          float4 scene = texture(scene_color_tx, uv);
          if (FILTER_LOCAL_DOMAIN != 0) {
            scene.a = 1.0f - scene.a;
          }
          return scene;
        }
        int2 texel = filter_graph_source_texel(uv, extent);
        return texelFetch(scene_color_tx, texel, 0);
      }
      if (tex.index == 1) {
        return filter_scene_depth_color(uv);
      }
      if (tex.index == 2) {
        int2 texel = filter_graph_source_texel(uv, int2(textureSize(rp_color_tx, 0).xy));
        return filter_scene_normal_color(texel, uv);
      }
      if (tex.index == 5 && uniform_buf.render_pass.emission_id >= 0) {
        int2 p = filter_graph_source_texel(uv, textureSize(rp_color_tx, 0).xy);
        return texelFetch(rp_color_tx, int3(p, uniform_buf.render_pass.emission_id), 0);
      }
      if (tex.index == 4) {
        int2 texel = filter_graph_source_texel(uv, int2(textureSize(rp_color_tx, 0).xy));
        return filter_scene_position_color(texel, uv);
      }
      return float4(0.0f);
    default:
      return float4(0.0f);
  }
}

float4 TextureHandle_eval_uv(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 uv)
{
  return filter_sample_uv(tex, uv, filter_graph_use_linear_resample(TextureHandle_source_kind(tex)));
}

