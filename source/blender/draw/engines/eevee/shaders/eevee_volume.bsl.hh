/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Based on Frostbite Unified Volumetric.
 * https://www.ea.com/frostbite/news/physically-based-unified-volumetric-rendering-in-frostbite */

#pragma once

#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_light_eval.bsl.hh" /* IWYU pragma: export */
#include "eevee_light_lib.bsl.hh"
#include "eevee_light_shared.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "eevee_renderpass.bsl.hh"
#include "eevee_shadow.bsl.hh"
#include "eevee_volume_lib.bsl.hh"
#include "eevee_volume_shared.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee::volume {

float3 volume_light(LightData light, const bool is_directional, LightVector lv)
{
  float power = 1.0f;
  if (!is_directional) {
    float light_radius = light.local.local.shape_radius;
    /**
     * Using "Point Light Attenuation Without Singularity" from Cem Yuksel
     * http://www.cemyuksel.com/research/pointlightattenuation/pointlightattenuation.pdf
     * http://www.cemyuksel.com/research/pointlightattenuation/
     */
    float d = lv.dist;
    float d_sqr = square(d);
    float r_sqr = square(light_radius);

    /* Using reformulation that has better numerical precision. */
    power = 2.0f / (d_sqr + r_sqr + d * sqrt(d_sqr + r_sqr));

    if (light.type == LIGHT_RECT || light.type == LIGHT_ELLIPSE) {
      /* Modulate by light plane orientation / solid angle. */
      power *= saturate(dot(light.z_axis(), lv.L));
    }
  }
  return light.color * eevee::light::power_get(light, LIGHT_VOLUME) * power;
}

float volume_ray_length(const Uniform &uni, float3 origin, float3 direction)
{
  float distance_z = direction.z > 0.0f ? uni.uniform_buf.volumes.depth_near - origin.z :
                                         origin.z - uni.uniform_buf.volumes.view_z_end;
  float limit = direction.z == 0.0f ? FLT_MAX : distance_z / abs(direction.z);
  float4x4 projection = uni.uniform_buf.volumes.winmat_finite;
  float4 position = projection * float4(origin, 1.0f);
  float4 slope = projection * float4(direction, 0.0f);
  float4 margins = position.w + float4(position.xy, -position.xy);
  float4 rates = -slope.w - float4(slope.xy, -slope.xy);
  float4 exits = select(float4(FLT_MAX), margins / max(rates, float4(1e-20f)),
                        greaterThan(rates, float4(0.0f)));
  return max(0.0f, min(limit, reduce_min(exits)));
}

float3 volume_shadow(const Uniform &uni,
                     const ViewMatrices &view,
                     const bool is_directional,
                     float3 view_position,
                     LightVector lv,
                     sampler3D extinction_tx)
{
  float3 direction = view.normal_world_to_view(lv.L);
  float ray_length = lv.dist;
  if (volume_uses_radial_depth(uni)) {
    ray_length = is_directional ? length(view_position) : lv.dist;
  }
  else {
    float exit_distance = volume_ray_length(uni, view_position, direction);
    ray_length = is_directional ? exit_distance : min(exit_distance, lv.dist);
  }
  float steps = uni.uniform_buf.volumes.shadow_steps;
  float step_length = ray_length / steps;
  float3 step_vector = direction * step_length;
  float3 extinction_sum = float3(0.0f);
  for (float sample_index = 0.5f; sample_index < steps; sample_index += 1.0f) {
    float3 position = view_position + step_vector * sample_index;
    float3 coord = volume_view_to_jitter(uni, view, position);
    extinction_sum += textureLod(extinction_tx, coord, 0.0f).rgb;
  }
  return extinction_sum * step_length;
}

struct ScatterConstants {
  [[compilation_constant]] const bool use_volume_light;
  [[compilation_constant]] const bool use_volume_hwrt;
};

struct Scatter {
  [[resource_table]] ScatterConstants constants;
  [[push_constant]] int3 volume_batch_size;
  [[push_constant]] int3 volume_batch_offset;

  [[resource_table]] Uniform uniforms;
  [[resource_table]] draw::View views_;
  [[resource_table]] LightRenderData light_data;
  [[resource_table, condition(!use_volume_hwrt)]] ShadowRenderData shadow_data;
  [[resource_table, condition(use_volume_hwrt)]] HardwareShadowScene shadow_scene;
  [[resource_table, condition(use_volume_light)]] LightShaderEvalData light_shader_data;
  [[resource_table]] LightprobeVolumeRenderData lightprobe_volume_data;

  [[sampler(0)]] sampler3D scattering_history_tx;
  [[sampler(1)]] sampler3D extinction_history_tx;
  [[sampler(10)]] sampler3D coarse_phase_tx;
  [[sampler(11)]] sampler3D coarse_weights_tx;
  [[sampler(12)]] sampler3D coarse_multiple_tx;
  [[sampler(13)]] sampler3D coarse_diffusion_tx;
  [[shared]] uint active_block;
  /* Alias of UnifiedVolumeProperties::in_extinction_img but as a sampler. */
  [[sampler(9), condition(use_volume_light)]] sampler3D extinction_tx;

  [[image(5, write, UFLOAT_11_11_10)]] image3D out_scattering_img;
  [[image(6, write, UFLOAT_11_11_10)]] image3D out_extinction_img;

  float3 volume_lightprobe_eval(const Sampling &sampling, float3 P, float3 V, float s_anisotropy)
  {
    const LightprobeVolumeRenderData &volume_data = lightprobe_volume_data;
    const Uniform &uni = uniforms;

    SphericalHarmonicL1<float4> phase_sh = volume_phase_function_as_sh_L1(V, s_anisotropy);
    SphericalHarmonicL1<float4> volume_radiance_sh = volume_data.sample_probe_no_bias(sampling, P);

    float clamp_indirect = uni.uniform_buf.clamp.volume_indirect;
    volume_radiance_sh = spherical_harmonics::clamp_energy(volume_radiance_sh, clamp_indirect);

    return spherical_harmonics::dot(volume_radiance_sh, phase_sh).xyz;
  }
};

struct LightEvalCtx {
  float3 radiance;
  float3 P;
  float3 view_position;
  float3 shadow_offset;
  float3 V;
  int3 froxel;
  int rng_z_offset;
  float anisotropy;
  float secondary;
  float blend;
  float3 multiple;
  float3 extra_radiance;

  float phase_eval(float3 direction, float scale) const
  {
    float primary = volume_phase_function(-V, direction, anisotropy * scale);
    if (blend == 0.0f) {
      return primary;
    }
    return mix(primary, volume_phase_function(-V, direction, secondary * scale), blend);
  }

  float3 light_eval_single(Scatter &srt, uint l_idx,
                           LightData light, const bool is_directional)
  {
    const Uniform &uni = srt.uniforms;
    const draw::View &views = srt.views_;

    /* TODO(fclem): Own light list for volume without lights that have 0 volume influence. */
    if (eevee::light::power_get(light, LIGHT_VOLUME) == 0.0f) {
      return float3(0);
    }

    LightVector lv = LightVector::get_shape_closest(light, is_directional, P);

    float attenuation = light_attenuation_volume(light, is_directional, lv);
    bool use_light_shader_no_distance = false;
    if (srt.constants.use_volume_light) [[static_branch]] {
      [[resource_table]] const LightShaderEvalData &light_shader_data = srt.light_shader_data;
      int light_shader_index = light_shader_data.light_shader_index_buf[l_idx];
      int light_shader_uniform_index = (light_shader_index < -1) ? -light_shader_index - 2 : -1;
      if (light_shader_uniform_index >= 0) {
        float4 light_shader = light_shader_data.light_shader_uniform_buf[light_shader_uniform_index];
        light.color = light_shader.rgb;
        attenuation = light_attenuation_common(light, is_directional, lv.L) * light_shader.a;
        use_light_shader_no_distance = true;
        if (!is_directional) {
          attenuation *= light_influence_cutoff(lv.dist,
                                                light.local.local.influence_radius_invsqr_volume);
        }
      }
      else if (light_shader_index >= 0) {
        int3 texel = volume_light_shader_texel(light_shader_index,
                                              froxel - srt.volume_batch_offset,
                                              srt.volume_batch_size,
                                              textureSize(light_shader_data.light_shader_tx, 0));
        float4 light_shader = texelFetch(light_shader_data.light_shader_tx, texel, 0);
        light.color = light_shader.rgb;
        attenuation = light_attenuation_common(light, is_directional, lv.L) * light_shader.a;
        use_light_shader_no_distance = true;
        if (!is_directional) {
          attenuation *= light_influence_cutoff(lv.dist,
                                                light.local.local.influence_radius_invsqr_volume);
        }
      }
    }
    if (attenuation < LIGHT_ATTENUATION_THRESHOLD) {
      return float3(0);
    }

    float visibility = attenuation;
    float phase = phase_eval(lv.L, 1.0f);
    bool hybrid = uni.uniform_buf.volumes.use_hybrid != 0;
    if (!hybrid) {
      visibility *= phase;
    }
    if (!hybrid && visibility < LIGHT_ATTENUATION_THRESHOLD) {
      return float3(0);
    }

    bool casts_shadow = light.tilemap_index != LIGHT_NO_SHADOW;
    float3 transmission = float3(1.0f);
    if (srt.constants.use_volume_hwrt) [[static_branch]] {
      casts_shadow = light.hwrt_shadow_layer >= 0;
      if (casts_shadow && srt.shadow_scene.forward_shadow_options.x > 0.0f) {
        /* A froxel has no receiver surface to offset. Decorrelate depth slices and let
         * volume integration and reprojection accumulate stratified emitter samples per light. */
        uint2 texel = uint2(froxel.xy);
        texel.y += uint((froxel.z + rng_z_offset) * uni.uniform_buf.volumes.tex_size.y);
        int shadow_samples = max(uni.uniform_buf.volumes.hwrt_shadow_samples, 1);
        if (shadow_samples > 1) {
          shadow_samples = max(shadow_samples / 2, 1);
        }
        transmission = srt.shadow_scene.visibility(
            light, lv, is_directional, P, forward_shadow_origin(P, lv.L), 0xFFFFFFFFu, texel, shadow_samples).rgb;
        if (hwrt_shadow_extinguished(transmission)) {
          return float3(0);
        }
      }
    }
    else {
      if (casts_shadow) {
        ShadowRenderData &srd = srt.shadow_data;
        float delta = srd.shadow_sample(is_directional, light, P);
        if (hybrid) {
          float other = srd.shadow_sample(is_directional, light, P + shadow_offset);
          float valid = float(delta != SHADOW_MISSING_DEPTH_DELTA) +
                        float(other != SHADOW_MISSING_DEPTH_DELTA);
          visibility *= (float(delta <= 0.0f) + float(other <= 0.0f)) / max(valid, 1.0f);
        }
        else if (delta > 0.0f) {
          visibility = 0.0f;
        }
        if (visibility == 0.0f) {
          return float3(0);
        }
      }
    }

    float3 Li = use_light_shader_no_distance ?
                    (light.color * eevee::light::power_get(light, LIGHT_VOLUME) * visibility) :
                    (volume_light(light, is_directional, lv) * visibility);
    Li *= transmission;

    if (srt.constants.use_volume_light) [[static_branch]] {
      if (casts_shadow && uni.uniform_buf.volumes.shadow_steps > 0.0f) {
        float3 shadow = volume_shadow(
            uni, views.get(0), is_directional, view_position, lv, srt.extinction_tx);
        if (hybrid) {
          if (reduce_max(multiple) > 0.0f) {
            float3 extra = 0.174f * phase_eval(lv.L, 0.48f) * exp(-0.42f * shadow) +
                           0.068f * phase_eval(lv.L, 0.19f) * exp(-0.16f * shadow) +
                           0.021f * volume_phase_function_isotropic() * exp(-0.064f * shadow);
            extra_radiance += Li * (1.0f - exp(-1.25f * shadow)) * extra;
          }
          return Li * phase * exp(-shadow);
        }
        Li *= exp(-shadow);
      }
    }

    return hybrid ? Li * phase : Li;
  }

  void eval_directional(Scatter &srd, uint l_idx, LightData light)
  {
    radiance += light_eval_single(srd, l_idx, light, true);
  }

  void eval_local(Scatter &srd, uint l_idx, LightData light)
  {
    radiance += light_eval_single(srd, l_idx, light, false);
  }
};

}  // namespace eevee::volume

namespace eevee::light {
template void foreach_visible<volume::LightEvalCtx, volume::Scatter>(
    const LightRenderData &, float2, float, volume::LightEvalCtx &, volume::Scatter &);
}

namespace eevee::volume {

/* Step 2 : Evaluate all light scattering for each froxels.
 * Also do the temporal reprojection to fight aliasing artifacts. */
[[compute, local_size(VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE)]]
void scatter_main([[resource_table]] Scatter &srt,
                  [[resource_table]] const Uniform &uni,
                  [[resource_table]] const HiZ &hiz,
                  [[resource_table]] const draw::View &views,
                  [[resource_table]] const Sampling &sampling,
                  [[resource_table]] UnifiedVolumeProperties &props,
                  [[global_invocation_id]] const uint3 global_id,
                  [[local_invocation_index]] const uint local_index)
{
  int3 froxel = int3(global_id);
  bool in_bounds = true;
  if (srt.constants.use_volume_light) [[static_branch]] {
    in_bounds = all(lessThan(froxel, srt.volume_batch_size));
    froxel += srt.volume_batch_offset;
  }
  bool refine = uni.uniform_buf.volumes.detail_begin >= 0;
  bool detail = !refine && uni.uniform_buf.volumes.detail_bounds.z > 0;
  bool hybrid = uni.uniform_buf.volumes.use_hybrid != 0;
  int3 cell = froxel - int3(0, 0, max(uni.uniform_buf.volumes.detail_begin, 0));
  int depth = imageSize(props.in_scattering_img).z;
  in_bounds = in_bounds && all(lessThan(froxel, uni.uniform_buf.volumes.tex_size)) &&
              cell.z < depth && (!refine || volume_in_detail_bounds(uni, froxel.xy));
  float3 s_scattering = float3(0.0f);
  if (in_bounds) {
    s_scattering = imageLoadFast(props.in_scattering_img, cell).rgb;
  }
  if (hybrid) {
    if (local_index == 0u) {
      srt.active_block = 0u;
    }
    barrier();
    if (reduce_max(s_scattering) > 0.0f) {
      atomicMax(srt.active_block, 1u);
    }
    barrier();
  }
  if (!in_bounds) {
    return;
  }

  const ViewMatrices view = views.get(0);
  if (!refine && uni.uniform_buf.volumes.use_hiz_cull != 0 && froxel.z > 0) {
    float2 extent = uni.uniform_buf.volumes.main_view_extent;
    float2 tile_uv = (float2(froxel.xy) + 0.5f) * uni.uniform_buf.volumes.inv_tex_size.xy;
    float2 pixel = min(tile_uv / uni.uniform_buf.volumes.coord_scale * extent, extent - 0.5f);
    int bias = uni.uniform_buf.volumes.tile_size_lod;
    int2 hiz_texel = min(int2(pixel) >> bias, textureSize(hiz.hiz_tx, bias) - 1);
    float max_scene_depth = texelFetch(hiz.hiz_tx, hiz_texel, bias).r;
    float z_near_u = max(0.0f, (float(froxel.z) - 1.0f) * uni.uniform_buf.volumes.inv_tex_size.z);
    float front_view_z = volume_z_to_view_z(uni, view, z_near_u);
    if (max_scene_depth < view.depth_view_to_screen(front_view_z)) {
      if (detail) {
        imageStoreFast(props.in_phase_weight_img, cell, float4(0.0f));
        if (imageSize(props.in_phase_weight_img).z > 2 * depth) {
          imageStoreFast(props.in_phase_weight_img, cell + int3(0, 0, 2 * depth), float4(0.0f));
        }
        imageStoreFast(props.in_emission_img, cell + int3(0, 0, depth), float4(0.0f));
      }
      imageStoreFast(srt.out_scattering_img, froxel, float4(0.0f));
      imageStoreFast(srt.out_extinction_img, froxel, float4(0.0f));
      return;
    }
  }

  /* Emission. */
  float3 scattering = imageLoadFast(props.in_emission_img, cell).rgb;
  float3 extinction = imageLoadFast(props.in_extinction_img, cell).rgb;
  if (refine) {
    extinction += s_scattering;
  }
  if (hybrid && srt.active_block == 0u) {
    if (detail) {
      imageStoreFast(props.in_phase_weight_img, cell, float4(0.0f));
      if (imageSize(props.in_phase_weight_img).z > 2 * depth) {
        imageStoreFast(props.in_phase_weight_img, cell + int3(0, 0, 2 * depth), float4(0.0f));
      }
      imageStoreFast(props.in_emission_img, cell + int3(0, 0, depth), float4(0.0f));
      scattering = float3(0.0f);
      extinction = float3(0.0f);
    }
    imageStoreFast(srt.out_scattering_img, froxel, float4(scattering, 1.0f));
    imageStoreFast(srt.out_extinction_img, froxel, float4(extinction, 1.0f));
    return;
  }

  float offset = sampling.rng_1D_get(SAMPLING_VOLUME_W);
  float jitter = volume_froxel_jitter(froxel.xy, offset);
  float3 uvw = volume_sample_coord(uni, froxel, jitter);
  float3 vP = volume_jitter_to_view(uni, view, uvw);

  float3 P = view.point_view_to_world(vP);
  float3 V = view.normal_view_to_world(view.view_incident_vector(vP));

  float phase = imageLoadFast(props.in_phase_img, cell).r;
  float phase_weight = imageLoadFast(props.in_phase_weight_img, cell).r;
  /* Divide by phase total weight, to compute the mean anisotropy. */
  float s_anisotropy = phase / max(1.0f, phase_weight);
  float secondary = 0.0f;
  float blend = 0.0f;
  float3 multiple = float3(0.0f);
  bool reuse_lighting = false;
  float3 direct_radiance = float3(0.0f);
  float3 indirect_radiance = float3(0.0f);
  float3 extra_radiance = float3(0.0f);
  if (hybrid) {
    int3 second = cell + int3(0, 0, depth);
    blend = saturate(imageLoadFast(props.in_phase_img, second).r);
    s_anisotropy = phase * safe_rcp(1.0f - blend);
    secondary = phase_weight * safe_rcp(blend);
    float strength = imageLoadFast(props.in_phase_weight_img, second).r;
    multiple = volume_multiple_factor(uni, strength, s_scattering, extinction);
    if (detail && imageSize(props.in_phase_weight_img).z > 2 * depth) {
      imageStoreFast(props.in_phase_weight_img, second + int3(0, 0, depth), float4(phase_weight));
    }
    if (refine && reduce_max(s_scattering) > 0.0f) {
      float3 coord = volume_lighting_coord(uni, froxel, jitter);
      float3 weight_co = volume_lighting_slice(coord, 0.0f, 3.0f);
      float valid = textureLod(srt.coarse_weights_tx, weight_co, 0.0f).r;
      float inv_valid = safe_rcp(valid);
      float3 first = volume_lighting_slice(coord, 0.0f, 2.0f);
      float3 last = volume_lighting_slice(coord, 1.0f, 2.0f);
      float3 other = volume_lighting_slice(coord, 2.0f, 3.0f);
      float3 coarse = float3(textureLod(srt.coarse_phase_tx, first, 0.0f).r,
                             textureLod(srt.coarse_weights_tx, other, 0.0f).r,
                             textureLod(srt.coarse_phase_tx, last, 0.0f).r);
      float error = reduce_max(abs(coarse * inv_valid - float3(phase, phase_weight, blend)));
      if (valid > 0.0f && error < 0.001f) {
        direct_radiance = textureLod(srt.scattering_history_tx, coord, 0.0f).rgb * inv_valid;
        indirect_radiance = textureLod(srt.extinction_history_tx, coord, 0.0f).rgb * inv_valid;
        extra_radiance = textureLod(srt.coarse_multiple_tx, last, 0.0f).rgb * inv_valid;
        reuse_lighting = true;
      }
    }
  }

  if (srt.constants.use_volume_light) [[static_branch]] {
    if (!reuse_lighting && reduce_max(s_scattering) > 0.0f) {
      float2 extent = uni.uniform_buf.volumes.main_view_extent;
      float2 pixel = min(uvw.xy / uni.uniform_buf.volumes.coord_scale * extent, extent - 0.5f);
      bool evaluated_dual = false;
      if (srt.constants.use_volume_hwrt) [[static_branch]] {
        if (uni.uniform_buf.volumes.hwrt_shadow_samples > 1) {
          /* Evaluate two stratified Z sub-slices per froxel (each taking half the shadow samples)
           * to reduce both soft-light shadow noise and sharp sun Z-slice aliasing in final renders. */
          float j0 = (jitter + 0.5f) * 0.5f - 0.5f;
          float j1 = j0 + 0.5f;
          float3 uvw0 = volume_sample_coord(uni, froxel, j0);
          float3 vP0 = volume_jitter_to_view(uni, view, uvw0);
          float3 P0 = view.point_view_to_world(vP0);
          float3 V0 = view.normal_view_to_world(view.view_incident_vector(vP0));
          volume::LightEvalCtx ctx0 = {
              .radiance = float3(0.0f),
              .P = P0,
              .view_position = vP0,
              .shadow_offset = hybrid ? volume_shadow_offset(uni, view, uvw0, j0, vP0) : float3(0.0f),
              .V = V0,
              .froxel = froxel,
              .rng_z_offset = 0,
              .anisotropy = s_anisotropy,
              .secondary = secondary,
              .blend = blend,
              .multiple = detail ? float3(uni.uniform_buf.volumes.multiple_scattering) : multiple,
              .extra_radiance = float3(0.0f),
          };
          light::foreach_visible(srt.light_data, pixel, vP0.z, ctx0, srt);

          float3 uvw1 = volume_sample_coord(uni, froxel, j1);
          float3 vP1 = volume_jitter_to_view(uni, view, uvw1);
          float3 P1 = view.point_view_to_world(vP1);
          float3 V1 = view.normal_view_to_world(view.view_incident_vector(vP1));
          volume::LightEvalCtx ctx1 = {
              .radiance = float3(0.0f),
              .P = P1,
              .view_position = vP1,
              .shadow_offset = hybrid ? volume_shadow_offset(uni, view, uvw1, j1, vP1) : float3(0.0f),
              .V = V1,
              .froxel = froxel,
              .rng_z_offset = uni.uniform_buf.volumes.tex_size.z,
              .anisotropy = s_anisotropy,
              .secondary = secondary,
              .blend = blend,
              .multiple = detail ? float3(uni.uniform_buf.volumes.multiple_scattering) : multiple,
              .extra_radiance = float3(0.0f),
          };
          light::foreach_visible(srt.light_data, pixel, vP1.z, ctx1, srt);

          direct_radiance = 0.5f * (ctx0.radiance + ctx1.radiance);
          extra_radiance = 0.5f * (ctx0.extra_radiance + ctx1.extra_radiance);
          evaluated_dual = true;
        }
      }
      if (!evaluated_dual) {
        volume::LightEvalCtx ctx = {
            .radiance = float3(0.0f),
            .P = P,
            .view_position = vP,
            .shadow_offset = hybrid ? volume_shadow_offset(uni, view, uvw, jitter, vP) : float3(0.0f),
            .V = V,
            .froxel = froxel,
            .rng_z_offset = 0,
            .anisotropy = s_anisotropy,
            .secondary = secondary,
            .blend = blend,
            .multiple = detail ? float3(uni.uniform_buf.volumes.multiple_scattering) : multiple,
            .extra_radiance = float3(0.0f),
        };

        light::foreach_visible(srt.light_data, pixel, vP.z, ctx, srt);
        direct_radiance = ctx.radiance;
        extra_radiance = ctx.extra_radiance;
      }
    }
  }

  if (!reuse_lighting && (!hybrid || reduce_max(s_scattering) > 0.0f)) {
    indirect_radiance = srt.volume_lightprobe_eval(
        sampling, P, V, mix(s_anisotropy, secondary, blend)).xyz;
  }

  extra_radiance = volume_finite_light(extra_radiance);
  if (detail) {
    float valid = reduce_max(s_scattering) > 0.0f ? 1.0f : 0.0f;
    imageStoreFast(props.in_phase_weight_img, froxel, float4(valid));
    imageStoreFast(props.in_emission_img, cell + int3(0, 0, depth), float4(extra_radiance, 0.0f));
    scattering = direct_radiance;
    extinction = indirect_radiance;
  }
  else {
    if (uni.uniform_buf.volumes.use_diffusion != 0) {
      if (refine && reduce_max(multiple) > 0.0f) {
        extra_radiance += volume_diffused_light(uni, srt.coarse_diffusion_tx, uvw, extra_radiance);
      }
      else if (!refine) {
        imageStoreFast(props.in_emission_img, cell, float4(extra_radiance, 0.0f));
      }
    }
    direct_radiance += extra_radiance * multiple;
    scattering = volume_source(uni, s_scattering, scattering, direct_radiance, indirect_radiance);
  }

  if (!refine && uni.uniform_buf.volumes.history_opacity > 0.0f &&
      (!detail || reduce_max(s_scattering) > 0.0f)) {
    /* Temporal reprojection. */
    float3 uvw_history = volume_history_uvw_get(uni, view, froxel);
    if (uvw_history.x != -1.0f) {
      float3 scattering_history = texture(srt.scattering_history_tx, uvw_history).rgb;
      float3 extinction_history = texture(srt.extinction_history_tx, uvw_history).rgb;
      float opacity = uni.uniform_buf.volumes.history_opacity;
      if (uni.uniform_buf.volumes.use_hiz_cull != 0 &&
          reduce_max(extinction) > 1e-6f &&
          reduce_max(extinction_history) < 0.5f * reduce_max(extinction))
      {
        opacity *= saturate(reduce_max(extinction_history) /
                            max(0.5f * reduce_max(extinction), 1e-6f));
      }
      float indirect_opacity = opacity;
      if (hybrid) {
        float change = reduce_max(abs(scattering - scattering_history));
        float peak = reduce_max(max(scattering, scattering_history));
        opacity *= 1.0f - smoothstep(0.35f, 0.85f, change * safe_rcp(peak));
        if (detail) {
          float3 difference = abs(extinction - extinction_history);
          float3 scale = max(extinction, extinction_history);
          float mismatch = reduce_max(difference * safe_rcp(scale));
          indirect_opacity *= 1.0f - smoothstep(0.04f, 0.2f, mismatch);
        }
      }
      scattering = mix(scattering, scattering_history, opacity);
      extinction = mix(extinction, extinction_history, detail ? indirect_opacity : opacity);
    }
  }

  scattering = volume_finite_light(scattering);
  extinction = volume_finite_light(extinction);

  imageStoreFast(srt.out_scattering_img, froxel, float4(scattering, 1.0f));
  imageStoreFast(srt.out_extinction_img, froxel, float4(extinction, 1.0f));
}

struct DiffusionSeed {
  [[sampler(0)]] sampler3D seed_scattering_tx;
  [[sampler(1)]] sampler3D seed_extinction_tx;
  [[sampler(2)]] sampler3D seed_multiple_tx;
  [[sampler(4)]] sampler3D seed_weight_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image3D seed_img;
};

[[compute, local_size(VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE)]]
void diffusion_seed_main([[resource_table]] DiffusionSeed &srt,
                         [[resource_table]] const Uniform &uni,
                         [[resource_table]] const HiZ &hiz,
                         [[resource_table]] const draw::View &views,
                         [[global_invocation_id]] const uint3 global_id)
{
  int3 block = int3(global_id);
  if (any(greaterThanEqual(block, imageSize(srt.seed_img)))) {
    return;
  }
  int3 size = uni.uniform_buf.volumes.lighting_size;
  int3 origin = block * VOLUME_GROUP_SIZE;
  int3 limit = min(origin + VOLUME_GROUP_SIZE, size);
  int3 extra_offset = int3(0, 0, textureSize(srt.seed_multiple_tx, 0).z - size.z);
  float3 energy = float3(0.0f);
  float density = 0.0f;
  const ViewMatrices view = views.get(0);
  for (int slice = origin.z; slice < limit.z; slice++) {
    for (int row = origin.y; row < limit.y; row++) {
      for (int column = origin.x; column < limit.x; column++) {
        int3 cell = int3(column, row, slice);
        float3 scattering = texelFetch(srt.seed_scattering_tx, cell, 0).rgb;
        if (is_zero(scattering)) {
          continue;
        }
        float3 uvw = volume_sample_coord(uni, cell, 0.0f);
        float2 extent = uni.uniform_buf.volumes.main_view_extent;
        float2 pixel = min(uvw.xy / uni.uniform_buf.volumes.coord_scale * extent, extent - 0.5f);
        float depth = texelFetch(hiz.hiz_tx, int2(pixel), 0).r;
        if (depth < view.depth_view_to_screen(volume_jitter_to_view(uni, view, uvw).z)) {
          continue;
        }
        float3 extinction = texelFetch(srt.seed_extinction_tx, cell, 0).rgb;
        float3 albedo = saturate(scattering * safe_rcp(extinction));
        float weight = average(extinction);
        float strength = texelFetch(srt.seed_weight_tx, cell + int3(0, 0, size.z), 0).r;
        float3 light = texelFetch(srt.seed_multiple_tx, cell + extra_offset, 0).rgb;
        energy += weight * albedo * light * saturate(strength);
        density += weight;
      }
    }
  }
  int3 count = limit - origin;
  float average_density = density / float(count.x * count.y * count.z);
  imageStoreFast(srt.seed_img, block, float4(energy * safe_rcp(density), average_density));
}

struct DiffusionFilter {
  [[push_constant]] int filter_axis;
  [[sampler(0)]] sampler3D diffusion_in_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image3D diffusion_out_img;
};

[[compute, local_size(VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE)]]
void diffusion_filter_main([[resource_table]] DiffusionFilter &srt,
                           [[resource_table]] const Uniform &uni,
                           [[resource_table]] const draw::View &views,
                           [[global_invocation_id]] const uint3 global_id)
{
  int3 cell = int3(global_id);
  int3 size = imageSize(srt.diffusion_out_img);
  if (any(greaterThanEqual(cell, size))) {
    return;
  }
  float4 center = texelFetch(srt.diffusion_in_tx, cell, 0);
  if (center.a == 0.0f) {
    imageStoreFast(srt.diffusion_out_img, cell, float4(0.0f));
    return;
  }
  const ViewMatrices view = views.get(0);
  int3 axis = int3(0);
  axis[srt.filter_axis] = 1;
  float3 step_size = float(VOLUME_GROUP_SIZE) * uni.uniform_buf.volumes.inv_tex_size;
  float3 coord = (float3(cell) + 0.5f) * step_size;
  float3 delta = float3(axis) * step_size * 0.5f;
  float distance = length(volume_jitter_to_view(uni, view, coord + delta) -
                          volume_jitter_to_view(uni, view, coord - delta));
  float3 energy = center.rgb * center.a;
  float total = center.a;
  for (int direction = -1; direction <= 1; direction += 2) {
    float transmittance = 1.0f;
    float previous = center.a;
    for (int offset = 1; offset <= 16; offset++) {
      int3 neighbor = cell + axis * (offset * direction);
      if (neighbor[srt.filter_axis] < 0 || neighbor[srt.filter_axis] >= size[srt.filter_axis]) {
        break;
      }
      float4 sample_value = texelFetch(srt.diffusion_in_tx, neighbor, 0);
      if (sample_value.a == 0.0f) {
        break;
      }
      transmittance *= exp(-0.08f * distance * (sample_value.a + previous));
      if (transmittance < 0.001f) {
        break;
      }
      float weight = sample_value.a * transmittance;
      energy += sample_value.rgb * weight;
      total += weight;
      previous = sample_value.a;
    }
  }
  imageStoreFast(srt.diffusion_out_img, cell, float4(energy / total, center.a));
}

struct ScatterFilter {
  [[sampler(0)]] sampler3D in_scattering_tx;
  [[sampler(1)]] sampler3D in_extinction_tx;
  [[image(0, write, UFLOAT_11_11_10)]] image3D out_scattering_img;
};

/* Edge-stopping 3x3 XY bilateral filter on froxel scattering. Writes to a separate
 * texture so temporal reprojection history stays unblurred across frames. */
[[compute, local_size(VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE, VOLUME_GROUP_SIZE)]]
void scatter_filter_main([[resource_table]] ScatterFilter &srt,
                         [[global_invocation_id]] const uint3 global_id)
{
  int3 froxel = int3(global_id);
  int3 size = imageSize(srt.out_scattering_img);
  if (any(greaterThanEqual(froxel, size))) {
    return;
  }
  float3 c_scat = texelFetch(srt.in_scattering_tx, froxel, 0).rgb;
  float3 c_ext = texelFetch(srt.in_extinction_tx, froxel, 0).rgb;
  if (is_zero(c_ext) || is_zero(c_scat)) {
    imageStoreFast(srt.out_scattering_img, froxel, float4(volume_finite_light(c_scat), 1.0f));
    return;
  }
  const float c_ext_avg = average(c_ext);
  const float c_lum = dot(c_scat, float3(0.2126f, 0.7152f, 0.0722f));
  float3 sum = float3(0.0f);
  float w_sum = 0.0f;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int3 q = int3(clamp(froxel.xy + int2(dx, dy), int2(0), size.xy - 1), froxel.z);
      float3 n_scat = texelFetch(srt.in_scattering_tx, q, 0).rgb;
      float3 n_ext = texelFetch(srt.in_extinction_tx, q, 0).rgb;
      float w_s = (dx == 0 && dy == 0) ? 1.0f : ((dx == 0 || dy == 0) ? 0.5f : 0.25f);
      float ext_d = abs(average(n_ext) - c_ext_avg) / max(c_ext_avg, 0.01f);
      float n_lum = dot(n_scat, float3(0.2126f, 0.7152f, 0.0722f));
      float lum_d = abs(n_lum - c_lum) / max(c_lum, 0.02f);
      float w = w_s * exp(-ext_d * 4.0f - lum_d * 3.0f);
      sum += n_scat * w;
      w_sum += w;
    }
  }
  imageStoreFast(srt.out_scattering_img,
                 froxel,
                 float4(volume_finite_light(sum / max(w_sum, 1e-6f)), 1.0f));
}

struct Integrate {
  [[sampler(0)]] sampler3D in_scattering_tx;
  [[sampler(1)]] sampler3D in_extinction_tx;
  [[sampler(2)]] sampler3D medium_scattering_tx;
  [[sampler(3)]] sampler3D medium_extinction_tx;
  [[sampler(4)]] sampler3D medium_emission_tx;
  [[sampler(5)]] sampler3D medium_weight_tx;
  [[sampler(6)]] sampler3D medium_diffusion_tx;

  [[image(0, read_write, UFLOAT_11_11_10)]] image3D out_scattering_img;
  [[image(1, read_write, UFLOAT_11_11_10)]] image3D out_transmittance_img;
};

/* Step 3 : Integrate for each froxel the final amount of light
 * scattered back to the viewer and the amount of transmittance. */
[[compute, local_size(VOLUME_INTEGRATION_GROUP_SIZE, VOLUME_INTEGRATION_GROUP_SIZE, 1)]]
void integration_main([[resource_table]] Integrate &srt,
                      [[resource_table]] const draw::View &views,
                      [[resource_table]] const Uniform &uni,
                      [[global_invocation_id]] const uint3 global_id)
{
  int2 texel = int2(global_id.xy);

  if (any(greaterThanEqual(texel, uni.uniform_buf.volumes.tex_size.xy))) {
    return;
  }

  const ViewMatrices view = views.get(0);

  /* Start with full transmittance and no scattered light. */
  float3 scattering = float3(0.0f);
  float3 transmittance = float3(1.0f);

  /* Compute view ray. Note that jittering the position of the first voxel doesn't bring any
   * benefit here. */
  float3 uvw = (float3(float2(texel), 0.0f) + float3(0.5f, 0.5f, 0.0f)) *
               uni.uniform_buf.volumes.inv_tex_size;
  float3 view_cell = volume_jitter_to_view(uni, view, uvw);

  const bool uses_radial_depth = volume_uses_radial_depth(uni);

  float prev_ray_len;
  float orig_ray_len = 1.0f;
  if (uses_radial_depth) {
    /* Camera distance at froxel Z = 0, negated: `volume_z_to_view_z` returns a view-space Z
     * (negative, forward is -Z), but the per-step diff below expects a positive distance. */
    prev_ray_len = -volume_z_to_view_z(uni, view, 0.0f);
  }
  else if (view.is_perspective()) {
    prev_ray_len = length(view_cell);
    orig_ray_len = prev_ray_len / view_cell.z;
  }
  else {
    prev_ray_len = view_cell.z;
  }

  bool detail = any(notEqual(uni.uniform_buf.volumes.tex_size, uni.uniform_buf.volumes.lighting_size));
  bool fine = detail && volume_in_detail_bounds(uni, texel);
  for (int i = 0; i < uni.uniform_buf.volumes.tex_size.z; i++) {
    int3 froxel = int3(texel, i);

    float3 froxel_scattering;
    float3 extinction;
    if (fine) {
      froxel_scattering = imageLoadFast(srt.out_scattering_img, froxel).rgb;
      extinction = imageLoadFast(srt.out_transmittance_img, froxel).rgb;
    }
    else if (detail) {
      float3 coord = (float3(froxel) + 0.5f) * uni.uniform_buf.volumes.inv_tex_size;
      float half_step = 0.5f / float(uni.uniform_buf.volumes.lighting_size.z);
      coord.z = clamp(coord.z, half_step, 1.0f - half_step);
      float3 medium = textureLod(srt.medium_scattering_tx, coord, 0.0f).rgb;
      extinction = textureLod(srt.medium_extinction_tx, coord, 0.0f).rgb;
      float layers = float(textureSize(srt.medium_weight_tx, 0).z) /
                     float(uni.uniform_buf.volumes.lighting_size.z);
      float3 mask = volume_lighting_slice(coord, 0.0f, layers);
      float3 scale = volume_lighting_slice(coord, 1.0f, layers);
      float inv_valid = safe_rcp(textureLod(srt.medium_weight_tx, mask, 0.0f).r);
      float strength = textureLod(srt.medium_weight_tx, scale, 0.0f).r * inv_valid;
      float3 emission_co = volume_lighting_slice(coord, 0.0f, 2.0f);
      float3 extra_co = volume_lighting_slice(coord, 1.0f, 2.0f);
      float3 direct = textureLod(srt.in_scattering_tx, coord, 0.0f).rgb;
      float3 extra = textureLod(srt.medium_emission_tx, extra_co, 0.0f).rgb;
      if (uni.uniform_buf.volumes.use_diffusion != 0 && inv_valid > 0.0f) {
        extra += volume_diffused_light(uni, srt.medium_diffusion_tx, coord, extra * inv_valid) /
                 inv_valid;
      }
      direct += extra * volume_multiple_factor(uni, strength, medium, extinction);
      froxel_scattering = volume_source(uni,
                                        medium * inv_valid,
                                        textureLod(srt.medium_emission_tx, emission_co, 0.0f).rgb,
                                        direct,
                                        textureLod(srt.in_extinction_tx, coord, 0.0f).rgb);
    }
    else {
      froxel_scattering = texelFetch(srt.in_scattering_tx, froxel, 0).rgb;
      extinction = texelFetch(srt.in_extinction_tx, froxel, 0).rgb;
      if (uni.uniform_buf.volumes.use_diffusion != 0 && !is_zero(extinction)) {
        float3 medium = texelFetch(srt.medium_scattering_tx, froxel, 0).rgb;
        int3 weight_cell = froxel + int3(0, 0, uni.uniform_buf.volumes.lighting_size.z);
        float strength = texelFetch(srt.medium_weight_tx, weight_cell, 0).r;
        float3 local_light = texelFetch(srt.medium_emission_tx, froxel, 0).rgb;
        float3 coord = volume_sample_coord(uni, froxel, 0.0f);
        float3 incoming = volume_diffused_light(uni, srt.medium_diffusion_tx, coord, local_light);
        incoming *= volume_multiple_factor(uni, strength, medium, extinction);
        froxel_scattering += volume_source(uni, medium, float3(0.0f), incoming, float3(0.0f));
      }
    }

    float step_len;
    if (uses_radial_depth) {
      float ray_len = -volume_z_to_view_z(
          uni, view, (float(i) + 1.0f) * uni.uniform_buf.volumes.inv_tex_size.z);
      step_len = abs(ray_len - prev_ray_len);
      prev_ray_len = ray_len;
    }
    else {
      float cell_depth = volume_z_to_view_z(
          uni, view, (float(i) + 1.0f) * uni.uniform_buf.volumes.inv_tex_size.z);
      float ray_len = orig_ray_len * cell_depth;

      /* Evaluate Scattering. */
      step_len = abs(ray_len - prev_ray_len);
      prev_ray_len = ray_len;
    }
    float3 froxel_transmittance = exp(-extinction * step_len);
    /* NOTE: Original calculation carries precision issues when compiling for AMD GPUs
     * and running Metal. This version of the equation retains precision well for all
     * macOS HW configurations.
     * Here is the original for reference:
     * `Lscat = (Lscat - Lscat * Tr) / safe_rcp(s_extinction)` */
    float3 froxel_opacity = 1.0f - froxel_transmittance;
    float3 froxel_step_opacity = froxel_opacity * safe_rcp(extinction);

    /* Emission does not work if there is no extinction because
     * `froxel_transmittance` evaluates to 1.0 leading to `froxel_opacity = 0.0 and 0.4 depth.`.
     * (See #65771) To avoid fiddling with numerical values, take the limit of
     * `froxel_step_opacity` as `extinction` approaches zero which is simply `step_len`. */
    float3 tau = extinction * step_len;
    bool3 is_small_tau = lessThan(tau, float3(1.0e-4f));
    froxel_step_opacity = mix(froxel_step_opacity, step_len * (1.0f - 0.5f * tau), is_small_tau);

    /* Integrate along the current step segment. */
    froxel_scattering = froxel_scattering * froxel_step_opacity;

    /* Accumulate and also take into account the transmittance from previous steps. */
    scattering += transmittance * froxel_scattering;
    transmittance *= froxel_transmittance;

    imageStoreFast(srt.out_scattering_img, froxel, float4(volume_finite_light(scattering), 1.0f));
    imageStoreFast(srt.out_transmittance_img, froxel, float4(transmittance, 1.0f));
  }
}

struct FragOut {
  [[frag_color(0), index(0)]] float4 radiance;
  [[frag_color(0), index(1)]] float4 transmittance;
};

[[vertex]]
void resolve_vert([[vertex_id]] const int vert_id, [[position]] float4 &out_position)
{
  fullscreen_vertex(vert_id, out_position);
}

/* Step 4 : Apply final integration on top of the scene color.
 * This is only for opaque geometry.
 *
 * Panoramic: each cubemap face resolves its own volumetric contribution independently. No
 * blending across face edges/corners, so results can disagree right at a face seam. */
[[fragment]]
void resolve_frag([[resource_table]] const Uniform &uni,
                  [[resource_table]] const UnifiedVolumeData &volumes,
                  [[resource_table]] RenderPassOutput &render_passes,
                  [[resource_table]] const HiZ &hiz,
                  [[frag_coord]] const float4 frag_co,
                  [[out]] FragOut &out_frag)
{
  float2 uvs = frag_co.xy * uni.uniform_buf.volumes.main_view_extent_inv;
  float scene_depth = texelFetch(hiz.hiz_tx, int2(frag_co.xy), 0).r;

  VolumeResolveSample vol = volumes.resolve(float3(uvs, scene_depth));

  out_frag.radiance = float4(vol.scattering, 0.0f);
  out_frag.transmittance = float4(vol.transmittance, saturate(average(vol.transmittance)));

  render_passes.store_color(
      int2(frag_co.xy), uni.uniform_buf.render_pass.volume_light_id, float4(vol.scattering, 1.0f));
}

/** Fog is applied once to newly shaded layer coverage; inverse is used around pre-fog filters. */
struct LayerResolve {
  [[sampler(0)]] sampler2D layer_color_tx;
  [[sampler(1)]] usampler2D layer_coverage_tx;
  [[push_constant]] int operation;
};
struct LayerResolveOut {
  [[frag_color(0)]] float4 color;
};
[[fragment]]
void layer_resolve_frag([[resource_table]] const LayerResolve &srt,
                        [[resource_table]] const Uniform &uni,
                        [[resource_table]] const UnifiedVolumeData &volumes,
                        [[resource_table]] const HiZ &hiz,
                        [[frag_coord]] const float4 frag_co,
                        [[out]] LayerResolveOut &result)
{
  int2 texel = int2(frag_co.xy);
  float4 color = texelFetch(srt.layer_color_tx, texel, 0);
  if (srt.operation == 0 && texelFetch(srt.layer_coverage_tx, texel, 0).r == 0u) {
    result.color = color;
    return;
  }
  float2 uv = frag_co.xy * uni.uniform_buf.volumes.main_view_extent_inv;
  float depth = texelFetch(hiz.hiz_tx, texel, 0).r;
  VolumeResolveSample vol = volumes.resolve(float3(uv, depth));
  float alpha_t = saturate(average(vol.transmittance));
  if (srt.operation == 1) {
    const float epsilon = 1.0e-4f;
    color.rgb = vol.remove_scattering(color.rgb);
    color.a = alpha_t > epsilon ? saturate(color.a / alpha_t) : 0.0f;
  }
  else {
    color.rgb = color.rgb * vol.transmittance + vol.scattering;
    color.a *= alpha_t;
  }
  result.color = color;
}
PipelineGraphic layer_resolve(resolve_vert, layer_resolve_frag,
                             LightEvalConstants{.light_closure_count_reflect = 1,
                                                .light_closure_count_transmit = 1});

PipelineCompute scatter(scatter_main,
                        ScatterConstants{.use_volume_light = false},
                        LightEvalConstants{.light_closure_count_reflect = 1,
                                           .light_closure_count_transmit = 1});
PipelineCompute scatter_with_lights(scatter_main,
                                    ScatterConstants{.use_volume_light = true},
                                    LightEvalConstants{.light_closure_count_reflect = 1,
                                                       .light_closure_count_transmit = 1});
PipelineCompute scatter_with_hwrt(scatter_main,
                                  ScatterConstants{.use_volume_light = true, .use_volume_hwrt = true},
                                  LightEvalConstants{.light_closure_count_reflect = 1,
                                                     .light_closure_count_transmit = 1});
PipelineCompute diffusion_seed(diffusion_seed_main,
                               LightEvalConstants{.light_closure_count_reflect = 1,
                                                  .light_closure_count_transmit = 1});
PipelineCompute diffusion_filter(diffusion_filter_main,
                                 LightEvalConstants{.light_closure_count_reflect = 1,
                                                    .light_closure_count_transmit = 1});
PipelineCompute scatter_filter(scatter_filter_main,
                               LightEvalConstants{.light_closure_count_reflect = 1,
                                                  .light_closure_count_transmit = 1});
PipelineCompute integration(integration_main,
                            LightEvalConstants{.light_closure_count_reflect = 1,
                                               .light_closure_count_transmit = 1});
PipelineGraphic resolve(resolve_vert,
                        resolve_frag,
                        LightEvalConstants{.light_closure_count_reflect = 1,
                                           .light_closure_count_transmit = 1});
}  // namespace eevee::volume
