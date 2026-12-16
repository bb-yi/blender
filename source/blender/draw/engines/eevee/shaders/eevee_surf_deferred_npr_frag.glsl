/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * NPR evaluation pass for materials with an attached NPR tree.
 */

#include "infos/eevee_geom_infos.hh"
#include "infos/eevee_surf_deferred_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_geom_mesh)
FRAGMENT_SHADER_CREATE_INFO(eevee_surf_npr)

#include "draw_view_lib.glsl"
#include "eevee_deferred_combine_lib.glsl"
#include "eevee_gbuffer_read_lib.glsl"
#include "eevee_nodetree_lib.bsl.hh"
#include "eevee_renderpass_lib.glsl"
#include "eevee_sampling_lib.glsl"
#include "eevee_surf_lib.glsl"
#ifdef MAT_NPR_REFRACTION_VOLUME
#  include "eevee_volume_lib.glsl"
#endif

#define TEX_HANDLE_NULL 0u
#define TEX_HANDLE_RP_COLOR 1u
#define TEX_HANDLE_RP_VALUE 2u
#define TEX_HANDLE_SCENE 30u
#define TEX_HANDLE_COMBINED_COLOR 10u
#define TEX_HANDLE_DIFFUSE_COLOR 11u
#define TEX_HANDLE_DIFFUSE_DIRECT 12u
#define TEX_HANDLE_DIFFUSE_INDIRECT 13u
#define TEX_HANDLE_SPECULAR_COLOR 14u
#define TEX_HANDLE_SPECULAR_DIRECT 15u
#define TEX_HANDLE_SPECULAR_INDIRECT 16u
#define TEX_HANDLE_POSITION 17u
#define TEX_HANDLE_NORMAL 18u
#define TEX_HANDLE_BACK_COMBINED_COLOR 19u
#define TEX_HANDLE_BACK_POSITION 20u
#define TEX_HANDLE_EMISSION 21u

/* Prototypes are not needed with the MSL wrapper class, where they are redeclarations. */
#ifndef GPU_METAL
Closure nodetree_surface(KernelGlobals kg, ShadingData &sd, float closure_rand);
#  ifdef MAT_GBUFFER_EXTERNAL
float4 nodetree_gbuffer_color(KernelGlobals kg, ShadingData &sd);
#  endif
#endif


void npr_input_impl(out TextureHandle combined_color,
                    out TextureHandle diffuse_color,
                    out TextureHandle diffuse_direct,
                    out TextureHandle diffuse_indirect,
                    out TextureHandle specular_color,
                    out TextureHandle specular_direct,
                    out TextureHandle specular_indirect,
                    out TextureHandle emission,
                    out TextureHandle position,
                    out TextureHandle normal)
{
  combined_color = TextureHandle_new(TEX_HANDLE_COMBINED_COLOR, 0);
  diffuse_color = TextureHandle_new(TEX_HANDLE_DIFFUSE_COLOR, 0);
  diffuse_direct = TextureHandle_new(TEX_HANDLE_DIFFUSE_DIRECT, 0);
  diffuse_indirect = TextureHandle_new(TEX_HANDLE_DIFFUSE_INDIRECT, 0);
  specular_color = TextureHandle_new(TEX_HANDLE_SPECULAR_COLOR, 0);
  specular_direct = TextureHandle_new(TEX_HANDLE_SPECULAR_DIRECT, 0);
  specular_indirect = TextureHandle_new(TEX_HANDLE_SPECULAR_INDIRECT, 0);
  position = TextureHandle_new(TEX_HANDLE_POSITION, 0);
  normal = TextureHandle_new(TEX_HANDLE_NORMAL, 0);
  int emission_id = uniform_buf.render_pass.emission_id;
  emission = emission_id >= 0 ? TextureHandle_new(TEX_HANDLE_EMISSION, emission_id) :
                                TEXTURE_HANDLE_DEFAULT;
}

void npr_refraction_impl(out TextureHandle combined_color, out TextureHandle position)
{
#ifdef MAT_NPR_REFRACTION
  combined_color = TextureHandle_new(TEX_HANDLE_BACK_COMBINED_COLOR, 0);
  position = TextureHandle_new(TEX_HANDLE_BACK_POSITION, 0);
#else
  combined_color = TEXTURE_HANDLE_DEFAULT;
  position = TEXTURE_HANDLE_DEFAULT;
#endif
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

float4 swap_alpha(float4 v)
{
  v.a = 1.0f - saturate(v.a);
  return v;
}

float4 npr_emission_sample(int2 texel, int layer)
{
  const gbuffer::Header header = gbuffer::Header::from_data(
      texelFetch(gbuf_header_tx, int3(texel, 0), 0).r);
  if (header.is_empty()) {
    return float4(0.0f);
  }
  return float4(imageLoad(rp_color_img, int3(texel, layer)).rgb, 0.0f);
}

#define TEXTURE_HANDLE_EVAL_DEFINED

bool TextureHandle_is_scene_depth(TextureHandle tex)
{
  return tex.type == TEX_HANDLE_SCENE && tex.index == 1;
}

int2 npr_image_extent()
{
  return textureSize(radiance_tx, 0);
}

bool npr_sample_linear(TextureHandle image, float2 uv, out float4 color)
{
  if (image.type != TEX_HANDLE_COMBINED_COLOR) {
    return false;
  }
  color = swap_alpha(textureLod(radiance_tx, uv, 0.0f));
  return true;
}

int2 npr_texture_texel_from_uv(float2 uv, int2 extent)
{
  uv = clamp(uv, float2(0.0f), float2(1.0f));
  return clamp(int2(uv * float2(extent)), int2(0), extent - int2(1));
}

float npr_depth_at_texel(int2 texel)
{
  float depth = texelFetch(hiz_tx, texel, 0).r;
#ifdef MAT_DEPTH_OFFSET_NO_LIGHTING
  const gbuffer::Layers gbuf = npr_gbuffer_read_layers(texel);
  depth = npr_gbuffer_read_surface_depth(gbuf.header, texel, depth);
#endif
  return depth;
}

float4 npr_scene_depth_color(float depth)
{
  float linear_depth = -drw_depth_screen_to_view(depth);
  return float4(float3(linear_depth), 1.0f);
}

float4 npr_scene_handle_eval(TextureHandle tex, int2 texel, float depth, float2 screen_uv)
{
  if (tex.index == 0) {
    return texelFetch(radiance_tx, texel, 0);
  }
  if (tex.index == 1) {
    return npr_scene_depth_color(depth);
  }
  if (tex.index == 2) {
    if (uniform_buf.render_pass.normal_id >= 0) {
      return float4(imageLoad(rp_color_img, int3(texel, uniform_buf.render_pass.normal_id)).rgb,
                    1.0f);
    }
    if (depth >= 1.0f) {
      return float4(0.0f);
    }
    float3 position = drw_point_screen_to_world(float3(screen_uv, depth));
    float3 normal = normalize(cross(gpu_dfdx(position), gpu_dfdy(position)));
    return float4(normal, 1.0f);
  }
  if (tex.index == 4) {
    if (uniform_buf.render_pass.position_id >= 0) {
      return float4(imageLoad(rp_color_img, int3(texel, uniform_buf.render_pass.position_id)).rgb,
                    1.0f);
    }
    if (depth >= 1.0f) {
      return float4(0.0f);
    }
    return float4(drw_point_screen_to_world(float3(screen_uv, depth)), 1.0f);
  }
  return float4(0.0f);
}

#ifdef MAT_NPR_REFRACTION_VOLUME
float npr_volume_depth_screen_to_view(float depth)
{
  /* The volume integration uses the stable main-view projection. Using the render-view helper
   * here would apply NPR/TAA jitter to the depth lookup and can select a neighboring froxel. */
  float4 view_position = uniform_buf.volumes.wininv_stable *
                         float4(0.0f, 0.0f, depth * 2.0f - 1.0f, 1.0f);
  return view_position.z / max(abs(view_position.w), 1.0e-8f);
}

float3 npr_volume_screen_to_resolve(float2 screen_uv, float depth)
{
  /* Volume resolve uses the main view's screen-to-froxel mapping directly. Do the same here. */
  float3 coord;
  coord.xy = screen_uv * uniform_buf.volumes.coord_scale;
  const float view_z = npr_volume_depth_screen_to_view(depth);
  if (uniform_buf.volumes.depth_distribution > 0.0f) {
    float offset = view_z - uniform_buf.volumes.depth_near;
    coord.z = uniform_buf.volumes.depth_distribution *
              log2(max(1.0e-8f, 1.0f + offset * uniform_buf.volumes.depth_far));
  }
  else {
    coord.z = (view_z - uniform_buf.volumes.depth_near) /
              (uniform_buf.volumes.depth_far - uniform_buf.volumes.depth_near);
  }
  return clamp(coord, float3(0.0f), float3(1.0f));
}

VolumeResolveSample npr_volume_resolve(float2 screen_uv, float depth)
{
  float3 coord = npr_volume_screen_to_resolve(screen_uv, depth);
  coord.z -= uniform_buf.volumes.inv_tex_size.z;

  VolumeResolveSample volume;
  volume.scattering = texture(volume_scattering_tx, coord).rgb;
  volume.transmittance = texture(volume_transmittance_tx, coord).rgb;
  return volume;
}

VolumeResolveSample npr_volume_resolve_background(float2 screen_uv, float reference_depth)
{
  /* A background miss has no finite surface depth. Keep the sampled screen XY and terminate at the
   * last integrated froxel explicitly. */
  float3 coord = npr_volume_screen_to_resolve(screen_uv, reference_depth);
  coord.z = 1.0f - uniform_buf.volumes.inv_tex_size.z;

  VolumeResolveSample volume;
  volume.scattering = texture(volume_scattering_tx, coord).rgb;
  volume.transmittance = texture(volume_transmittance_tx, coord).rgb;
  return volume;
}

bool npr_volume_depth_is_background(float depth)
{
  /* A regular Hi-Z clear is one. The first refraction layer can also expose an empty/uninitialized
   * previous-layer texture as zero. Zero cannot be a valid surface behind a finite front depth. */
  return depth <= 1.0e-6f || depth >= 1.0f - 1.0e-6f;
}

float4 npr_volume_compose_back_color(float4 back_color,
                                     float2 volume_uv,
                                     float front_depth,
                                     float back_depth)
{
  /* Froxel integration is stored per camera column. `volume_uv` / both depths must belong to the
   * refracting surface pixel. Image Sample offsets may read back radiance from another texel, but
   * reusing that sample UV with the refractor depth reads a different ray's optical depth and can
   * collapse front transmittance to ~0 (pure black holes). */
  const float front_view_depth = -npr_volume_depth_screen_to_view(front_depth);
  /* Hi-Z is stored in the regular (non-reversed) depth convention. A clear/miss is normally one,
   * even though the hardware depth attachment uses reverse-Z. Empty first-layer feedback can also
   * expose zero; both forms still have a valid segment ending at the last integrated froxel. */
  const bool back_is_background = npr_volume_depth_is_background(back_depth);
  if (!(front_depth >= 0.0f && front_depth < 1.0f - 1.0e-6f) ||
      !(back_depth >= 0.0f && back_depth <= 1.0f) || isnan(front_view_depth) ||
      isinf(front_view_depth)) {
    return back_color;
  }

  if (!back_is_background) {
    const float back_view_depth = -npr_volume_depth_screen_to_view(back_depth);
    if (!(back_view_depth > front_view_depth) || isnan(back_view_depth) ||
        isinf(back_view_depth)) {
      return back_color;
    }
  }

  VolumeResolveSample front = npr_volume_resolve(volume_uv, front_depth);
  VolumeResolveSample back = back_is_background ?
                                 npr_volume_resolve_background(volume_uv, front_depth) :
                                 npr_volume_resolve(volume_uv, back_depth);
  if (any(isnan(front.scattering)) || any(isinf(front.scattering)) ||
      any(isnan(front.transmittance)) || any(isinf(front.transmittance)) ||
      any(isnan(back.scattering)) || any(isinf(back.scattering)) ||
      any(isnan(back.transmittance)) || any(isinf(back.transmittance))) {
    return back_color;
  }
  const float transmittance_epsilon = 1.0e-4f;
  /* Per-channel: a single dead absorption channel must not zero the whole RGB sample. Only when
   * every channel is opaque in front of the refractor is the background blocked. */
  if (all(lessThanEqual(front.transmittance, float3(transmittance_epsilon)))) {
    /* No background contribution can reach the refractor. The final volume resolve still supplies
     * camera-to-front scattering. */
    return float4(0.0f);
  }
  const bool3 visible_channels = greaterThan(front.transmittance,
                                             float3(transmittance_epsilon));
  float3 front_transmittance = max(front.transmittance, float3(transmittance_epsilon));
  float3 segment_transmittance = clamp(back.transmittance / front_transmittance,
                                       float3(0.0f),
                                       float3(1.0f));
  float3 segment_scattering = max((back.scattering - front.scattering) / front_transmittance,
                                  float3(0.0f));
  /* A low-transmittance channel cannot carry a stable difference of two low-precision cumulative
   * scattering samples. Its contribution behind the front segment is negligible, so discard it
   * instead of amplifying R11G11B10 quantization noise. */
  segment_transmittance = mix(float3(0.0f), segment_transmittance, visible_channels);
  segment_scattering = mix(float3(0.0f), segment_scattering, visible_channels);

  const float half_max = 65504.0f;
  segment_scattering = min(segment_scattering, float3(half_max));
  float3 composed_radiance = segment_scattering + segment_transmittance * back_color.rgb;
  if (any(isnan(composed_radiance)) || any(isinf(composed_radiance))) {
    return back_color;
  }
  composed_radiance = clamp(composed_radiance, float3(0.0f), float3(half_max));

  return float4(composed_radiance,
                saturate(average(segment_transmittance) * back_color.a));
}
#endif

float4 TextureHandle_eval_impl(KernelGlobals &kg, ShadingData &sd, TextureHandle tex, float2 offset, bool texel_offset)
{
  if (tex.type == TEX_HANDLE_NULL) {
    return float4(0.0f);
  }

  if (all(equal(offset, float2(0.0f)))) {
    switch (tex.type) {
      case TEX_HANDLE_COMBINED_COLOR: {
        /* Combined Color should reflect the pre-NPR combined buffer, including emission. */
        return swap_alpha(g_combined_color);
      }
      case TEX_HANDLE_DIFFUSE_COLOR:
        return swap_alpha(g_diffuse_color);
      case TEX_HANDLE_DIFFUSE_DIRECT:
        return swap_alpha(g_diffuse_direct);
      case TEX_HANDLE_DIFFUSE_INDIRECT:
        return swap_alpha(g_diffuse_indirect);
      case TEX_HANDLE_SPECULAR_COLOR:
        return swap_alpha(g_specular_color);
      case TEX_HANDLE_SPECULAR_DIRECT:
        return swap_alpha(g_specular_direct);
      case TEX_HANDLE_SPECULAR_INDIRECT:
        return swap_alpha(g_specular_indirect);
      case TEX_HANDLE_EMISSION:
        return float4(imageLoad(rp_color_img, int3(int2(gl_FragCoord.xy), tex.index)).rgb, 0.0f);
      case TEX_HANDLE_POSITION:
#ifdef MAT_DEPTH_OFFSET
      {
        int2 texel = int2(gl_FragCoord.xy);
        int2 extent = npr_image_extent();
        float depth = texelFetch(hiz_tx, texel, 0).r;
#  ifdef MAT_DEPTH_OFFSET_NO_LIGHTING
        const gbuffer::Layers gbuf = npr_gbuffer_read_layers(texel);
        depth = npr_gbuffer_read_surface_depth(gbuf.header, texel, depth);
#  endif
        float2 screen_uv = (float2(texel) + 0.5f) / float2(extent);
        return float4(drw_point_screen_to_world(float3(screen_uv, depth)), 0.0f);
      }
#else
        return float4(sd.P, 0.0f);
#endif
      case TEX_HANDLE_NORMAL:
        return float4(g_average_normal, 0.0f);
      default:
        break;
    }
  }

  int2 texel = int2(gl_FragCoord.xy);
  int2 extent = npr_image_extent();
  if (texel_offset) {
    texel += int2(offset);
  }
  else {
    float3 vP = drw_point_world_to_view(sd.P);
    float2 uv = drw_point_view_to_screen(vP + float3(offset, 0.0f)).xy;
    texel = int2(uv * float2(extent));
  }

  texel = clamp(texel, int2(0), extent - int2(1));

  float depth = texelFetch(hiz_tx, texel, 0).r;
#ifdef MAT_DEPTH_OFFSET_NO_LIGHTING
  const gbuffer::Layers gbuf = npr_gbuffer_read_layers(texel);
  depth = npr_gbuffer_read_surface_depth(gbuf.header, texel, depth);
#endif
  float2 screen_uv = (float2(texel) + 0.5f) / float2(extent);
  const int2 front_texel = int2(gl_FragCoord.xy);
  const float2 volume_uv = (float2(front_texel) + 0.5f) / float2(extent);
  const float front_depth = npr_depth_at_texel(front_texel);

  switch (tex.type) {
    case TEX_HANDLE_EMISSION:
      return npr_emission_sample(texel, tex.index);
    case TEX_HANDLE_RP_COLOR:
      /* AOV color passes are data buffers; keep them opaque when exposed through NPR output. */
      return float4(imageLoad(rp_color_img, int3(texel, tex.index)).rgb, 0.0f);
    case TEX_HANDLE_RP_VALUE:
      return float4(imageLoad(rp_value_img, int3(texel, tex.index)).rrr, 0.0f);
    case TEX_HANDLE_SCENE:
      return npr_scene_handle_eval(tex, texel, depth, screen_uv);
#ifdef MAT_NPR_REFRACTION
    case TEX_HANDLE_BACK_COMBINED_COLOR:
    {
      float4 back_color = texelFetch(radiance_back_tx, texel, 0);
#  ifdef MAT_NPR_REFRACTION_VOLUME
      /* Color may come from an offset texel; volume segment stays on the refractor camera column. */
      const float back_depth_volume = texelFetch(hiz_back_tx, front_texel, 0).r;
      if (npr_background_resolved) {
        /* Match the visible depth used by the layer fog resolve. Depth Offset can keep
         * the original shading depth in the GBuffer when Affect Lighting is disabled. */
        const float visible_depth = texelFetch(hiz_tx, front_texel, 0).r;
        VolumeResolveSample front = npr_volume_resolve(volume_uv, visible_depth);
        const float epsilon = 1.0e-4f;
        const bool3 visible = greaterThan(front.transmittance, float3(epsilon));
        back_color.rgb = mix(float3(0.0f),
            (back_color.rgb - front.scattering) / max(front.transmittance, float3(epsilon)), visible);
        float alpha_t = average(front.transmittance);
        back_color.a = alpha_t > epsilon ? clamp(back_color.a / alpha_t, 0.0f, 1.0f) : 0.0f;
      }
      else {
        back_color = npr_volume_compose_back_color(
            back_color, volume_uv, front_depth, back_depth_volume);
      }
#  endif
      return back_color;
    }
#endif
    case TEX_HANDLE_POSITION: {
      float3 position = drw_point_screen_to_world(float3(screen_uv, depth));
      return float4(position, 0.0f);
    }
#ifdef MAT_NPR_REFRACTION
    case TEX_HANDLE_BACK_POSITION: {
      float back_depth = texelFetch(hiz_back_tx, texel, 0).r;
      float3 back_position = drw_point_screen_to_world(float3(screen_uv, back_depth));
      return float4(back_position, 0.0f);
    }
#endif
    default: {
      if (depth == 1.0f) {
        if (tex.type == TEX_HANDLE_COMBINED_COLOR) {
          return texelFetch(radiance_tx, texel, 0);
        }
        if (tex.type == TEX_HANDLE_NORMAL) {
          float3 position = drw_point_screen_to_world(float3(screen_uv, depth));
          float3 normal = drw_world_incident_vector(position);
          return float4(normal, 0.0f);
        }
        return float4(0.0f);
      }

      DeferredCombine dc = deferred_combine(texel);
      deferred_combine_clamp(dc);
      switch (tex.type) {
        case TEX_HANDLE_COMBINED_COLOR:
          return texelFetch(radiance_tx, texel, 0);
        case TEX_HANDLE_DIFFUSE_COLOR:
          return float4(dc.diffuse_color, 0.0f);
        case TEX_HANDLE_DIFFUSE_DIRECT:
          return float4(dc.diffuse_direct, 0.0f);
        case TEX_HANDLE_DIFFUSE_INDIRECT:
          return float4(dc.diffuse_indirect, 0.0f);
        case TEX_HANDLE_SPECULAR_COLOR:
          return float4(dc.specular_color, 0.0f);
        case TEX_HANDLE_SPECULAR_DIRECT:
          return float4(dc.specular_direct, 0.0f);
        case TEX_HANDLE_SPECULAR_INDIRECT:
          return float4(dc.specular_indirect, 0.0f);
        case TEX_HANDLE_NORMAL:
          return float4(dc.average_normal, 0.0f);
        default:
          return float4(0.0f);
      }
    }
  }
}

float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 offset, bool texel_offset)
{
  return swap_alpha(TextureHandle_eval_impl(kg, sd, tex, offset, texel_offset));
}

float4 TextureHandle_eval(KernelGlobals kg, ShadingData &sd, TextureHandle tex)
{
  return TextureHandle_eval(kg, sd, tex, float2(0.0f), true);
}

float4 TextureHandle_eval_uv_impl(KernelGlobals &kg, ShadingData &sd, TextureHandle tex, float2 uv)
{
  if (tex.type == TEX_HANDLE_NULL) {
    return float4(0.0f);
  }

  int2 extent = npr_image_extent();
  int2 texel = npr_texture_texel_from_uv(uv, extent);
  float depth = npr_depth_at_texel(texel);
  float2 screen_uv = (float2(texel) + 0.5f) / float2(extent);
  const int2 front_texel = int2(gl_FragCoord.xy);
  const float2 volume_uv = (float2(front_texel) + 0.5f) / float2(extent);
  const float front_depth = npr_depth_at_texel(front_texel);

  switch (tex.type) {
    case TEX_HANDLE_EMISSION:
      return npr_emission_sample(texel, tex.index);
    case TEX_HANDLE_RP_COLOR:
      return float4(imageLoad(rp_color_img, int3(texel, tex.index)).rgb, 0.0f);
    case TEX_HANDLE_RP_VALUE:
      return float4(imageLoad(rp_value_img, int3(texel, tex.index)).rrr, 0.0f);
    case TEX_HANDLE_SCENE:
      return npr_scene_handle_eval(tex, texel, depth, screen_uv);
#ifdef MAT_NPR_REFRACTION
    case TEX_HANDLE_BACK_COMBINED_COLOR:
    {
      float4 back_color = texelFetch(radiance_back_tx, texel, 0);
#  ifdef MAT_NPR_REFRACTION_VOLUME
      /* Color may come from an arbitrary UV; volume segment stays on the refractor camera column. */
      const float back_depth_volume = texelFetch(hiz_back_tx, front_texel, 0).r;
      back_color = npr_volume_compose_back_color(
          back_color, volume_uv, front_depth, back_depth_volume);
#  endif
      return back_color;
    }
#endif
    case TEX_HANDLE_POSITION:
      return float4(drw_point_screen_to_world(float3(screen_uv, depth)), 0.0f);
#ifdef MAT_NPR_REFRACTION
    case TEX_HANDLE_BACK_POSITION: {
      float back_depth = texelFetch(hiz_back_tx, texel, 0).r;
      float3 back_position = drw_point_screen_to_world(float3(screen_uv, back_depth));
      return float4(back_position, 0.0f);
    }
#endif
    default:
      break;
  }

  if (depth == 1.0f) {
    if (tex.type == TEX_HANDLE_COMBINED_COLOR) {
      return texelFetch(radiance_tx, texel, 0);
    }
    if (tex.type == TEX_HANDLE_NORMAL) {
      float3 position = drw_point_screen_to_world(float3(screen_uv, depth));
      float3 normal = drw_world_incident_vector(position);
      return float4(normal, 0.0f);
    }
    return float4(0.0f);
  }

  DeferredCombine dc = deferred_combine(texel);
  deferred_combine_clamp(dc);
  switch (tex.type) {
    case TEX_HANDLE_COMBINED_COLOR:
      return texelFetch(radiance_tx, texel, 0);
    case TEX_HANDLE_DIFFUSE_COLOR:
      return float4(dc.diffuse_color, 0.0f);
    case TEX_HANDLE_DIFFUSE_DIRECT:
      return float4(dc.diffuse_direct, 0.0f);
    case TEX_HANDLE_DIFFUSE_INDIRECT:
      return float4(dc.diffuse_indirect, 0.0f);
    case TEX_HANDLE_SPECULAR_COLOR:
      return float4(dc.specular_color, 0.0f);
    case TEX_HANDLE_SPECULAR_DIRECT:
      return float4(dc.specular_direct, 0.0f);
    case TEX_HANDLE_SPECULAR_INDIRECT:
      return float4(dc.specular_indirect, 0.0f);
    case TEX_HANDLE_NORMAL:
      return float4(dc.average_normal, 0.0f);
    default:
      return float4(0.0f);
  }
}

float4 TextureHandle_eval_uv(KernelGlobals kg, ShadingData &sd, TextureHandle tex, float2 uv)
{
  return swap_alpha(TextureHandle_eval_uv_impl(kg, sd, tex, uv));
}

#ifdef MAT_DEPTH_OFFSET
bool depth_offset_fragment_matches_prepass(KernelGlobals kg, ShadingData &sd, float depth_offset)
{
  float fragment_depth = reverse_z::read(material_depth_offset_frag_depth(kg, sd, depth_offset));
  float prepass_depth = texelFetch(hiz_tx, int2(gl_FragCoord.xy), 0).r;
  return abs(fragment_depth - prepass_depth) <= 1.0e-6f;
}
#endif

float4 closure_to_rgba(KernelGlobals kg, ShadingData &sd, Closure cl)
{
  UNUSED_VARS(cl);

  float4 out_color;
  out_color.rgb = sd.emission;
  out_color.a = saturate(1.0f - average(sd.transmittance));

  /* Reset for the next closure tree, matching the regular deferred path. */
  float noise = texelFetch(utility_tx, int3(int2(sd.frag_co.xy) % UTIL_TEX_SIZE,
                                          UTIL_BLUE_NOISE_LAYER), 0).r;
  float closure_rand = fract(noise + eevee_sampling_rng_1D_get(SAMPLING_CLOSURE));
  closure_weights_reset(kg, sd, closure_rand);

  return out_color;
}

void npr_evaluate(KernelGlobals kg, ShadingData &sd, out float out_depth)
{
  material_surface_cull_discard(sd.front_facing);

  out_depth = sd.frag_co.z;
#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH)
  float depth_offset = nodetree_depth_offset(kg, sd);
  if (!depth_offset_fragment_matches_prepass(kg, sd, depth_offset)) {
    gpu_discard_fragment();
    return;
  }
  material_depth_offset_write(kg, sd, depth_offset, out_depth);
#endif

#ifdef MAT_GBUFFER_OUTPUT
  if (!material_gbuffer_prepare(kg, sd, out_depth)) {
    gpu_discard_fragment();
    return;
  }
#endif

#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH)
  material_depth_offset_apply_nodetree_position(kg, sd, depth_offset);
#endif

  int2 texel = int2(gl_FragCoord.xy);
  sd.npr_screen_displace = float4(0.0f);
#ifdef MAT_GBUFFER_EXTERNAL_ONLY
  out_radiance = texelFetch(radiance_tx, texel, 0);
#else
  DeferredCombine dc = deferred_combine(texel);
  deferred_combine_clamp(dc);

  /* Preserve the exact pre-NPR combined input so emissive surfaces do not disappear. */
  g_combined_color = float4(texelFetch(radiance_tx, texel, 0).rgb, 1.0f);
  g_diffuse_color = float4(dc.diffuse_color, 1.0f);
  g_diffuse_direct = float4(dc.diffuse_direct, 1.0f);
  g_diffuse_indirect = float4(dc.diffuse_indirect, 1.0f);
  g_average_normal = dc.average_normal;
  g_specular_color = float4(dc.specular_color, 1.0f);
  g_specular_direct = float4(dc.specular_direct, 1.0f);
  g_specular_indirect = float4(dc.specular_indirect, 1.0f);

  out_radiance = swap_alpha(nodetree_npr(kg, sd));
#endif
#ifdef MAT_GBUFFER_EXTERNAL
  float4 external_color = nodetree_gbuffer_color(kg, sd);
#  ifdef MAT_GBUFFER_EXTERNAL_ADD
  out_radiance.rgb += external_color.rgb * external_color.a;
#  else
  out_radiance.rgb = mix(out_radiance.rgb, external_color.rgb, external_color.a);
#  endif
#endif
  npr_layer_coverage = 1u;
  npr_displacement = sd.npr_screen_displace;
  npr_margin = uint(npr_margin_source);
  nodetree_surface(kg, sd, 0.0f);
}

