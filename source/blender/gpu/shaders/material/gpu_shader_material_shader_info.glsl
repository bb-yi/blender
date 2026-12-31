/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "gpu_shader_material_shader_info_shared.glsl"

/* Surface samples hold unlit reflectance and emission. PT evaluates light at the ray hit,
 * where the camera's light lists and shadow maps are not valid. */
#ifndef MAT_PT_SURFACE
bool shader_info_is_world_sun_light(uint light_index, LightData light, bool is_local)
{
  if (is_local || !is_sun_light(light.type)) {
    return false;
  }

  uint directional_index = light_index - light_cull_buf.local_lights_len;
  if (directional_index >= WORLD_SUN_MAX) {
    return false;
  }

  [[resource_table]] const eevee::LightRenderData &light_data = resource_table_get(
      eevee::LightRenderData);
  LightData world_sun = light_data.sunlight_buf[directional_index];
  if (shader_info_is_zero(world_sun.color)) {
    return false;
  }

  float3 world_sun_direction = world_sun.object_to_world.z_axis();
  float color_delta = length(light.color - world_sun.color);
  float direction_alignment = dot(light_sun_data_get(light).direction, world_sun_direction);
  return (color_delta < 1e-4f) && (direction_alignment > 0.9999f);
}

bool shader_info_apply_light_shader(uint light_index,
                                    LightData &light,
                                    LightVector lv,
                                    bool is_directional,
                                    float &attenuation)
{
#if defined(LIGHT_SHADER_TEXTURE_EVAL)
  int light_shader_index = light_shader_index_buf[light_index];
  int light_shader_uniform_index = (light_shader_index < -1) ? -light_shader_index - 2 : -1;
  float4 light_shader;
  if (light_shader_uniform_index >= 0) {
    light_shader = light_shader_uniform_buf[light_shader_uniform_index];
  }
  else if (light_shader_index >= 0) {
    light_shader = texelFetch(light_shader_tx, int3(int2(gl_FragCoord.xy), light_shader_index), 0);
  }
  else {
    return false;
  }

  light.color = light_shader.rgb;
  attenuation = light_attenuation_common(light, is_directional, lv.L) * light_shader.a;
  if (!is_directional) {
    attenuation *= light_influence_cutoff(lv.dist,
                                          light_local_data_get(light).local.influence_radius_invsqr_surface);
  }
  return true;
#else
  return false;
#endif
}

float shader_info_light_ltc(LightData light,
                            LightVector lv,
                            float3 normal,
                            float3 view_vector,
                            float4 ltc_mat,
                            bool light_shader_no_distance_falloff,
                            bool is_directional)
{
  float ltc_result = eevee_light_ltc(utility_tx, light, normal, view_vector, lv, ltc_mat);
  if (light_shader_no_distance_falloff) {
    ltc_result /= max(light_point_light(light, is_directional, lv), 1e-8f);
  }
  return ltc_result;
}

/* A same-frame cache is valid only for the actual opaque receiver. Custom node inputs,
 * displaced/depth-offset surfaces, probes and unrepresented layers keep direct evaluation. */
#if defined(MAT_NODE_SHADOW_CACHE) && defined(GPU_FRAGMENT_SHADER)
float3 shader_info_cache_position(KernelGlobals &kg, ShadingData &sd, int2 pixel, int2 extent)
{
  float2 uv = (float2(pixel) + 0.5f) / float2(extent);
  float depth = shader_info_shadow_screen_depth_fetch(kg, sd, uv);
  return kg.view_matrices_get(sd).point_screen_to_world(float3(uv, depth));
}
#endif

bool shader_info_cache_surface(KernelGlobals &kg, ShadingData &sd, float3 P, float3 Ng, float3 N)
{
#if defined(MAT_NODE_SHADOW_CACHE) && defined(GPU_FRAGMENT_SHADER)
  int2 extent = textureSize(node_shadow_cache_tx, 0).xy - int2(1, 0);
  int2 pixel = int2(gl_FragCoord.xy);
  if (any(lessThan(extent, int2(2))) || any(greaterThanEqual(pixel, extent))) {
    return false;
  }
  /* The shared prepass stores 16-bit IDs. Larger instances must use their full ID in
   * direct shadow evaluation instead of aliasing a different cached receiver. */
  if (texelFetch(object_id_tx, pixel, 0).r != kg.resource_id_get(sd)) {
    return false;
  }
  float4 packed_normal = texelFetch(prepass_normal_tx, pixel, 0);
  if (packed_normal.a < 0.5f) {
    return false;
  }
  float3 N_ref = safe_normalize(packed_normal.xyz * 2.0f - 1.0f);
  if (dot(N, N_ref) < 0.995f) {
    return false;
  }
  float3 center = shader_info_cache_position(kg, sd, pixel, extent);
  int2 lo = max(pixel - 1, int2(0)), hi = min(pixel + 1, extent - 1);
  float3 dx0 = center - shader_info_cache_position(kg, sd, int2(lo.x, pixel.y), extent);
  float3 dx1 = shader_info_cache_position(kg, sd, int2(hi.x, pixel.y), extent) - center;
  float3 dy0 = center - shader_info_cache_position(kg, sd, int2(pixel.x, lo.y), extent);
  float3 dy1 = shader_info_cache_position(kg, sd, int2(pixel.x, hi.y), extent) - center;
  float lx0 = length_squared(dx0), lx1 = length_squared(dx1);
  float ly0 = length_squared(dy0), ly1 = length_squared(dy1);
  float3 dx = lx0 == 0.0f ? dx1 : lx1 == 0.0f ? dx0 : lx0 < lx1 ? dx0 : dx1;
  float3 dy = ly0 == 0.0f ? dy1 : ly1 == 0.0f ? dy0 : ly0 < ly1 ? dy0 : dy1;
  float3 Ng_ref = safe_normalize(cross(dx, dy));
  float pixel_world = min(length(dx), length(dy));
  float coordinate_error = reduce_max(abs(P)) * 4.0f * FLT_EPSILON;
  if (coordinate_error > pixel_world * 0.125f) {
    return false;
  }
  float tolerance = max(pixel_world * 0.25f, coordinate_error);
  return abs(dot(Ng_ref, Ng)) > 0.98f && distance(P, center) <= tolerance;
#else
  return false;
#endif
}

float4 shader_info_cached_shadow(uint light_index, float cache_eligible, int quality)
{
#if defined(MAT_NODE_SHADOW_CACHE) && defined(GPU_FRAGMENT_SHADER)
  if (cache_eligible > 0.5f) {
    int3 extent = textureSize(node_shadow_cache_tx, 0);
    for (int layer = 0; layer < extent.z; layer++) {
      float4 header = texelFetch(node_shadow_cache_tx, int3(extent.x - 1, 0, layer), 0);
      int index = int(header.x) | (int(header.y) << 8);
      if (header.z > 0.0f && index == int(light_index) && int(header.w) == quality) {
        return texelFetch(node_shadow_cache_tx, int3(int2(gl_FragCoord.xy), layer), 0);
      }
    }
  }
#endif
  return float4(-1.0f);
}
#endif

[[node]]
void node_shader_info_hardware_shadow(float primary_receiver, out float use_hardware_shadow)
{
#if defined(MAT_MATERIAL_HW_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  if (eevee::material_shadow_is_enabled()) {
    use_hardware_shadow = primary_receiver > 0.5f ? 1.0f : 2.0f;
    return;
  }
#endif
#if defined(MAT_SHADER_INFO_FORWARD_HARDWARE_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  use_hardware_shadow = 1.0f;
#elif defined(MAT_SHADER_INFO_HARDWARE_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  use_hardware_shadow = (primary_receiver > 0.5f && shader_info_hardware_shadow_layers > 0) ?
                            1.0f : 0.0f;
#else
  use_hardware_shadow = 0.0f;
#endif
}

#ifndef MAT_PT_SURFACE
void shader_info_eval_light(KernelGlobals &kg, ShadingData &sd, uint l_idx,
                            bool is_local,
                            float3 position,
                            float3 shading_normal,
                            float3 geometry_normal,
                            float3 view_vector,
                            float safe_exponent,
                            int lightgroup_id,
                            uchar receiver_light_set,
                            float normal_offset,
                            float geometry_offset,
                            float shadow_mode,
                            float stable_shadow_samples,
                            float pcf_radius,
                            float max_penumbra,
                            float cache_eligible,
                            float use_hardware_shadow,
                            float smooth_self_shadow,
                            float3 &diffuse_shading_sum,
                            float3 &diffuse_visible_sum,
                            float &visibility_sum,
                            float &self_shadow_sum,
                            float &cast_shadow_sum,
                            float &shadow_weight_sum,
                            float &fallback_visibility_sum,
                            float &fallback_self_shadow_sum,
                            float &fallback_cast_shadow_sum,
                            float &fallback_weight_sum,
                            float &half_lambert_sum,
                            float &blinn_phong_sum)
{
  LightData light = light_buf[l_idx];
  bool is_directional = !is_local;

  if (!shader_info_light_linking_affects_receiver(light.light_set_membership,
                                                  receiver_light_set))
  {
    return;
  }
  if (light.lightgroup_id != lightgroup_id) {
    return;
  }

  LightVector lv = light_vector_get(light, is_directional, position);
  bool is_world_sun = shader_info_is_world_sun_light(l_idx, light, is_local);
  if (is_world_sun) {
    return;
  }

  float surface_attenuation = light_attenuation_surface(light, is_directional, lv);
  bool light_shader_no_distance_falloff = shader_info_apply_light_shader(
      l_idx, light, lv, is_directional, surface_attenuation);

  if (shader_info_is_zero(light.color) || surface_attenuation < LIGHT_ATTENUATION_THRESHOLD) {
    return;
  }

  float diffuse_power = light_shader_no_distance_falloff ?
                            shader_info_light_friendly_power_get(light, LIGHT_DIFFUSE) :
                            shader_info_light_power_get(light, LIGHT_DIFFUSE);
  float specular_power = light_shader_no_distance_falloff ?
                             shader_info_light_friendly_power_get(light, LIGHT_SPECULAR) :
                             shader_info_light_power_get(light, LIGHT_SPECULAR);
  if (max(diffuse_power, specular_power) < LIGHT_ATTENUATION_THRESHOLD) {
    return;
  }

  float ndotl = dot(shading_normal, lv.L);
  float half_lambert = saturate(ndotl * 0.5f + 0.5f);

  float3 diffuse_contrib = float3(0.0f);
  if (diffuse_power >= LIGHT_ATTENUATION_THRESHOLD) {
    float4 ltc_mat = float4(1.0f, 0.0f, 0.0f, 1.0f);
    /* Shader Info diffuse should stay on the same light-range envelope as Eevee's light culling
     * and shadow visibility paths. Omitting surface attenuation keeps the LTC response alive past
     * the intended local-light falloff and can show up as visibly blocky light-range boundaries. */
    float diffuse_radiance = shader_info_light_ltc(light,
                                                   lv,
                                                   shading_normal,
                                                   view_vector,
                                                   ltc_mat,
                                                   light_shader_no_distance_falloff,
                                                   is_directional) *
                             surface_attenuation;

    /* Keep Shader Info diffuse unshadowed and undisplay-remapped. */
    diffuse_contrib = max(light.color * diffuse_power * diffuse_radiance, float3(0.0f));
    diffuse_shading_sum += diffuse_contrib;
    half_lambert_sum += half_lambert * surface_attenuation;
  }

  if (specular_power >= LIGHT_ATTENUATION_THRESHOLD) {
    float3 half_vector = safe_normalize(lv.L + view_vector);
    float nh = saturate(dot(shading_normal, half_vector));
    float blinn_phong = pow(nh, safe_exponent);
    blinn_phong_sum += blinn_phong * surface_attenuation;
  }

  if (diffuse_power >= LIGHT_ATTENUATION_THRESHOLD &&
      surface_attenuation > LIGHT_ATTENUATION_THRESHOLD)
  {
    const float diffuse_weight = shader_info_luminance(diffuse_contrib);
    const float fallback_power = light_shader_no_distance_falloff ?
                                     diffuse_power :
                                     shader_info_light_friendly_power_get(light, LIGHT_DIFFUSE);
    const float fallback_attenuation = light_shader_no_distance_falloff ?
                                           surface_attenuation :
                                           light_point_light(light, is_directional, lv) *
                                               surface_attenuation;
    const float fallback_weight = max(fallback_power * fallback_attenuation, 0.0f) *
                                  shader_info_luminance(light.color);
    /* Add the shading-normal horizon to the existing self-occlusion for hardware shadows only. */
    const float horizon_shadow = float(smooth_self_shadow > 0.5f && ndotl <= 0.0f);
    float3 visibility_rgb = float3(-1.0f);
    float self_occ = 0.0f;
    float cast_occ = 0.0f;
#if defined(MAT_MATERIAL_HW_SHADOW) && defined(GPU_FRAGMENT_SHADER)
    /* Under hardware shadows and path tracing, all Shader Info shadow modes unify onto the
     * shared hardware shadow main pass. Only genuine receiver-geometry overrides (linked
     * World Position, terminator normal offset, or depth-offset surfaces) trace directly,
     * using built-in hardware visibility without shadow-map filter kernels. */
    bool query_here = use_hardware_shadow > 1.5f || normal_offset != 0.0f;
#  if defined(MAT_DEPTH) || defined(MAT_DEPTH_OFFSET)
    query_here = true;
#  endif
    if (use_hardware_shadow > 0.5f && eevee::material_shadow_is_enabled() && query_here) {
#  if defined(SHADOW_CASTER_CLASSIFY)
      const bool classify = true;
#  else
      const bool classify = false;
#  endif
      const float self_horizon = light.hwrt_shadow_layer >= 0 ? horizon_shadow : 0.0f;
      /* Below the shading horizon the smooth self-shadow term forces visibility to zero.
       * Cast classification still needs the actual blockers, even on the unlit side. */
      if (!classify && self_horizon > 0.0f) {
        visibility_rgb = float3(0.0f);
        self_occ = 1.0f;
        cast_occ = 0.0f;
      }
      else {
        if (light.hwrt_shadow_layer < 0) {
          visibility_rgb = float3(1.0f - self_horizon);
          self_occ = self_horizon;
          cast_occ = 0.0f;
        }
        else {
          eevee::MaterialShadowFilterResult classified = eevee::material_shadow_node_light_color(
              light, is_directional, position, geometry_normal,
              shading_normal, normal_offset, geometry_offset, kg.resource_id_get(sd), classify,
              0, 0.0f, 0.0f, 0, sd.frag_co.xy);
          visibility_rgb = classified.visibility_rgb * (1.0f - self_horizon);
          self_occ = max(classified.self_occlusion, self_horizon);
          cast_occ = classified.cast_occlusion;
        }
      }
    }
#endif
    if (visibility_rgb.x < 0.0f && use_hardware_shadow > 0.5f) {
#if defined(MAT_SHADER_INFO_FORWARD_HARDWARE_SHADOW) && defined(GPU_FRAGMENT_SHADER)
      float4 raw_hw = float4(-1.0f);
      float cast_overlap = 0.0f;
      if (light.hwrt_shadow_layer >= 0) {
        [[resource_table]] const eevee::LightEvalData &light_eval = resource_table_get(eevee::LightEvalData);
#  if defined(SHADOW_CASTER_CLASSIFY)
        const uint receiver_id = kg.resource_id_get(sd);
#  else
        const uint receiver_id = SHADER_INFO_SHADOW_UNKNOWN_CASTER_ID;
#  endif
        /* A blended fragment owns its position, including when another depth is stored at
         * the same screen pixel. Sample its shadow directly rather than using the prepass. */
        float4 result = eevee::forward_shadow_classified(
            light_eval, light, lv, is_directional, position, geometry_normal, receiver_id, sd.frag_co.xy);
        if (result.x >= 0.0f) {
#  if defined(MAT_FORWARD_HWRT_SHADOW_REUSE)
          const float3 origin = eevee::forward_shadow_origin(position, geometry_normal);
          const float3 lighting_origin = eevee::forward_shadow_origin(sd.forward_lighting_P, sd.Ng);
          if (all(equal(origin, lighting_origin))) {
            eevee::forward_shadow_cache_store(light.hwrt_shadow_layer, result.rgb);
          }
#  endif
          raw_hw = result;
#  if defined(SHADOW_CASTER_CLASSIFY)
          cast_overlap = light_eval.forward_shadow.cast_overlap(light.hwrt_shadow_layer);
#  endif
        }
      }
#else
      float4 raw_hw = shader_info_hardware_shadow_raw(light, sd.frag_co.xy);
      float cast_overlap = 0.0f;
#  if defined(SHADOW_CASTER_CLASSIFY) && defined(MAT_SHADER_INFO_HARDWARE_CAST_OVERLAP) && \
      defined(GPU_FRAGMENT_SHADER)
      if (raw_hw.x >= 0.0f) {
        int3 overlap_coord = int3(int2(sd.frag_co.xy), light.hwrt_shadow_layer);
        if (all(lessThan(overlap_coord, textureSize(shader_info_hardware_overlap_tx, 0)))) {
          float encoded_coverage = texelFetch(shader_info_hardware_overlap_tx, overlap_coord, 0).r;
          float overlap = eevee::hardware_shadow_cast_overlap(encoded_coverage);
          cast_overlap = unpackHalf2x16(packHalf2x16(float2(overlap, 0.0f))).x;
        }
      }
#  endif
#endif
      if (raw_hw.x >= 0.0f) {
        float3 raw_vis_rgb = saturate(raw_hw.rgb);
        float raw_vis_luma = saturate(shader_info_luminance(raw_vis_rgb));
        float raw_self = clamp(raw_hw.a, 0.0f, 1.0f - raw_vis_luma);
        float raw_cast = 1.0f - raw_vis_luma - raw_self;
#if defined(SHADOW_CASTER_CLASSIFY)
        raw_cast = saturate(raw_cast + cast_overlap);
#endif
        visibility_rgb = raw_vis_rgb * (1.0f - horizon_shadow);
        self_occ = max(raw_self, horizon_shadow);
        cast_occ = raw_cast;
      }
    }
    if (visibility_rgb.x < 0.0f) {
      float4 shadow_sample = shader_info_cached_shadow(l_idx, cache_eligible, int(stable_shadow_samples));
#if defined(SHADOW_CASTER_CLASSIFY)
      const bool classify = true;
#else
      const bool classify = false;
#endif
#if defined(MAT_NODE_SHADOW_FILTER_METHODS)
      if (int(shadow_mode) >= 3) {
        shadow_sample = eevee_shadow_filter_material(light, is_directional, sd.frag_co.xy, position,
                                                    geometry_normal, shading_normal, normal_offset,
                                                    geometry_offset, int(shadow_mode), pcf_radius, max_penumbra,
                                                    int(stable_shadow_samples), classify,
                                                    kg.resource_id_get(sd));
      }
#endif
      if (shader_info_shadow_is_builtin(shadow_mode) && pcf_radius >= 0.0f) {
        shadow_sample = eevee_shadow_node_raytrace(light, is_directional, sd.frag_co.xy,
                                                   position, geometry_normal, shading_normal,
                                                   normal_offset, geometry_offset,
                                                   eevee_uniform_data_get().shadow.ray_count,
                                                   classify, kg.resource_id_get(sd),
                                                   min(pcf_radius, 64.0f));
      }
#if defined(SHADOW_CASTER_CLASSIFY)
      ShaderInfoShadowClassification classification;
      if (shadow_sample.x >= 0.0f) {
        classification.visibility = shadow_sample.x;
        classification.self_shadow = shadow_sample.y;
        classification.cast_shadow = shadow_sample.z;
      }
      else {
        classification = shader_info_shadow_classified_visibility(kg, sd, light,
                                                                  is_directional,
                                                                  lv.L,
                                                                  position,
                                                                  geometry_normal,
                                                                  shading_normal,
                                                                  normal_offset,
                                                                  geometry_offset,
                                                                  shadow_mode,
                                                                  stable_shadow_samples);
      }
      visibility_rgb = float3(classification.visibility);
      self_occ = classification.self_shadow;
      cast_occ = classification.cast_shadow;
#else
      float visibility = shadow_sample.x >= 0.0f ? shadow_sample.x :
                                            shader_info_shadow_visibility(kg, sd, light,
                                                                          is_directional,
                                                                          lv.L,
                                                                          position,
                                                                          geometry_normal,
                                                                          shading_normal,
                                                                          normal_offset,
                                                                          geometry_offset,
                                                                          shadow_mode,
                                                                          stable_shadow_samples);
      visibility_rgb = float3(visibility);
#endif
    }

    const float3 visible_diffuse = diffuse_contrib * visibility_rgb;
    const float vis_luma = saturate(shader_info_luminance(visibility_rgb));
    diffuse_visible_sum += visible_diffuse;
    visibility_sum += shader_info_luminance(visible_diffuse);
    shadow_weight_sum += diffuse_weight;
#if defined(SHADOW_CASTER_CLASSIFY)
    self_shadow_sum += self_occ * diffuse_weight;
    cast_shadow_sum += cast_occ * diffuse_weight;
#endif

    fallback_visibility_sum += vis_luma * fallback_weight;
    fallback_weight_sum += fallback_weight;
#if defined(SHADOW_CASTER_CLASSIFY)
    fallback_self_shadow_sum += self_occ * fallback_weight;
    fallback_cast_shadow_sum += cast_occ * fallback_weight;
#endif
  }
}

#if defined(CREATE_INFO_eevee_LightprobeRenderData)
float4 shader_info_ambient_lighting(KernelGlobals &kg, ShadingData &sd, float3 position,
                                    float3 view_vector,
                                    float3 shading_normal)
{
  /* Use the interpolated surface normal for probe lookup bias so smooth-shaded meshes do not
   * inherit face-normal stepping from the volume probe receiver path. */
  float3 probe_bias_normal = shader_info_resolve_normal(kg, sd, sd.Ni);
  [[resource_table]] const eevee::LightprobeRenderData &lightprobes = resource_table_get(
      eevee::LightprobeRenderData);
  eevee::LightProbeSample probe_sample = lightprobes.load(
      gl_FragCoord.xy, position, probe_bias_normal, view_vector);
  probe_sample.volume_irradiance = spherical_harmonics::clamp_energy(
      probe_sample.volume_irradiance, eevee_uniform_data_get().clamp.surface_indirect);
  float3 ambient = probe_sample.volume_irradiance.evaluate_lambert(shading_normal).rgb;
  return float4(max(ambient, float3(0.0f)), 1.0f);
}
#endif
#endif /* !MAT_PT_SURFACE */

[[node]]
void node_shader_info_ambient(float3 position,
                              float3 normal_in,
                              [[resource_table]] KernelGlobals &kg,
                              ShadingData &sd,
                              out float4 ambient_lighting)
{
  /* The full node returns zero in depth passes without a hardware shadow request. */
#if defined(GPU_FRAGMENT_SHADER) && !defined(MAT_PT_SURFACE) && !defined(MAT_DEPTH) && \
    defined(CREATE_INFO_eevee_LightprobeRenderData) && \
    (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(NPR_SHADER) || defined(MAT_BAKE_COLOR))
  float3 shading_normal = shader_info_resolve_normal(kg, sd, normal_in);
  const ViewMatrices view = kg.view_matrices_get(sd);
  ambient_lighting = shader_info_ambient_lighting(
      kg, sd, position, view.world_incident_vector(position), shading_normal);
#else
  ambient_lighting = float4(0.0f);
#endif
}

[[node]]
void node_shader_info(float3 position,
                      float3 normal_in,
                      float exponent,
                      float pcf_radius,
                      float max_penumbra,
                      float shadow_mode,
                      float stable_shadow_samples,
                      float lightgroup_id_value,
                      float cache_eligible,
                      float use_hardware_shadow,
                      float smooth_self_shadow,
                      [[resource_table]] KernelGlobals &kg, ShadingData &sd,
                      out float4 diffuse_shading,
                      out float4 shadow,
                      out float4 ambient_lighting,
                      out float half_lambert_factor,
                      out float blinn_phong_factor,
                      out float self_shadow,
                      out float cast_shadow)
{
#if defined(GPU_FRAGMENT_SHADER) && !defined(MAT_PT_SURFACE) && \
    (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(NPR_SHADER) || \
     defined(MAT_BAKE_COLOR) || (defined(MAT_DEPTH) && defined(MAT_MATERIAL_HW_SHADOW)))
#  if defined(MAT_DEPTH)
  if (use_hardware_shadow < 0.5f) {
    diffuse_shading = ambient_lighting = float4(0.0f);
    shadow = float4(1.0f);
    self_shadow = cast_shadow = 1.0f;
    half_lambert_factor = blinn_phong_factor = 0.0f;
    return;
  }
#  endif
#  if defined(MAT_MATERIAL_HW_SHADOW) && defined(MAT_DEPTH_OFFSET) && (defined(MAT_DEPTH_OFFSET_NO_LIGHTING) || defined(MAT_DEPTH))
  if (use_hardware_shadow == 1.0f && eevee::material_shadow_is_enabled()) {
    position = sd.forward_lighting_P;
  }
#  endif
  float3 shading_normal = shader_info_resolve_normal(kg, sd, normal_in);
  float3 geometry_normal = shader_info_resolve_normal(kg, sd, sd.Ng);
  const ViewMatrices view = kg.view_matrices_get(sd);
  float3 view_vector = view.world_incident_vector(position);
  float safe_exponent = max(exponent, 1.0f);
  int lightgroup_id = int(round(lightgroup_id_value));

  ObjectInfos object_infos = kg.object_infos_get(sd);
  uchar receiver_light_set = receiver_light_set_get(object_infos);
  float normal_offset = object_infos.shadow_terminator_normal_offset;
  float geometry_offset = object_infos.shadow_terminator_geometry_offset;
  cache_eligible = cache_eligible > 0.5f && shader_info_shadow_is_soft_filtered(shadow_mode) &&
                           (normal_offset == 0.0f || geometry_offset == 0.0f) &&
                           shader_info_cache_surface(kg, sd, position, geometry_normal, shading_normal) ?
                       1.0f :
                       0.0f;

  float3 diffuse_shading_sum = float3(0.0f);
  float3 diffuse_visible_sum = float3(0.0f);
  float visibility_sum = 0.0f;
  float self_shadow_sum = 0.0f;
  float cast_shadow_sum = 0.0f;
  float shadow_weight_sum = 0.0f;
  float fallback_visibility_sum = 0.0f;
  float fallback_self_shadow_sum = 0.0f;
  float fallback_cast_shadow_sum = 0.0f;
  float fallback_weight_sum = 0.0f;
  float half_lambert_sum = 0.0f;
  float blinn_phong_sum = 0.0f;

  /* Keep the directional-first summation order. A single call site prevents the driver from
   * inlining a second copy of the complete light, material and shadow evaluation. */
  const uint directional_count = light_cull_buf.items_count - light_cull_buf.local_lights_len;
  for (uint i = 0u; i < directional_count + light_cull_buf.visible_count; i++) {
    const bool is_local = i >= directional_count;
    const uint l_idx = is_local ? i - directional_count : light_cull_buf.local_lights_len + i;
    shader_info_eval_light(kg, sd, l_idx,
                           is_local,
                           position,
                           shading_normal,
                           geometry_normal,
                           view_vector,
                           safe_exponent,
                           lightgroup_id,
                           receiver_light_set,
                           normal_offset,
                           geometry_offset,
                           shadow_mode,
                           stable_shadow_samples,
                           pcf_radius,
                           max_penumbra,
                           cache_eligible,
                           use_hardware_shadow,
                           smooth_self_shadow,
                           diffuse_shading_sum,
                           diffuse_visible_sum,
                           visibility_sum,
                           self_shadow_sum,
                           cast_shadow_sum,
                           shadow_weight_sum,
                           fallback_visibility_sum,
                           fallback_self_shadow_sum,
                           fallback_cast_shadow_sum,
                           fallback_weight_sum,
                           half_lambert_sum,
                           blinn_phong_sum);
  }

  diffuse_shading = float4(diffuse_shading_sum, 1.0f);
  float shadow_scalar;
  if (shadow_weight_sum > 1e-8f) {
    shadow_scalar = saturate(visibility_sum / shadow_weight_sum);
    self_shadow = 1.0f - saturate(self_shadow_sum / shadow_weight_sum);
    cast_shadow = 1.0f - saturate(cast_shadow_sum / shadow_weight_sum);
  }
  else if (fallback_weight_sum > 1e-8f) {
    shadow_scalar = saturate(fallback_visibility_sum / fallback_weight_sum);
    self_shadow = 1.0f - saturate(fallback_self_shadow_sum / fallback_weight_sum);
    cast_shadow = 1.0f - saturate(fallback_cast_shadow_sum / fallback_weight_sum);
  }
  else {
    shadow_scalar = 1.0f;
    self_shadow = 1.0f;
    cast_shadow = 1.0f;
  }
  shadow = float4(
      (diffuse_shading_sum.r > 1e-8f) ? saturate(diffuse_visible_sum.r / diffuse_shading_sum.r) :
                                        shadow_scalar,
      (diffuse_shading_sum.g > 1e-8f) ? saturate(diffuse_visible_sum.g / diffuse_shading_sum.g) :
                                        shadow_scalar,
      (diffuse_shading_sum.b > 1e-8f) ? saturate(diffuse_visible_sum.b / diffuse_shading_sum.b) :
                                        shadow_scalar,
      1.0f);

#  if defined(CREATE_INFO_eevee_LightprobeRenderData)
  ambient_lighting = shader_info_ambient_lighting(kg, sd,
      position, view_vector, shading_normal);
#  else
  ambient_lighting = float4(0.0f);
#  endif

  half_lambert_factor = saturate(half_lambert_sum);
  blinn_phong_factor = saturate(blinn_phong_sum);
#else
  diffuse_shading = float4(0.0f);
  shadow = float4(1.0f);
  ambient_lighting = float4(0.0f);
  half_lambert_factor = 0.0f;
  blinn_phong_factor = 0.0f;
  self_shadow = 1.0f;
  cast_shadow = 1.0f;
#endif
}

void node_shader_info(float3 position,
                      float3 normal_in,
                      float exponent,
                      float shadow_mode,
                      float stable_shadow_samples,
                      float lightgroup_id_value,[[resource_table]] KernelGlobals &kg, ShadingData &sd,
                      out float4 diffuse_shading,
                      out float shadow,
                      out float4 ambient_lighting,
                      out float half_lambert_factor,
                      out float blinn_phong_factor,
                      out float self_shadow,
                      out float cast_shadow)
{
  float4 shadow_rgba;
  node_shader_info(position,
                   normal_in,
                   exponent,
                   -1.0f,
                   0.25f,
                   shadow_mode,
                   stable_shadow_samples,
                   lightgroup_id_value,
                   0.0f,
                   0.0f,
                   0.0f,
                   kg,
                   sd,
                   diffuse_shading,
                   shadow_rgba,
                   ambient_lighting,
                   half_lambert_factor,
                   blinn_phong_factor,
                   self_shadow,
                   cast_shadow);
  shadow = shader_info_luminance(shadow_rgba.rgb);
}

void node_shader_info(float3 position,
                      float3 normal_in,
                      float exponent,
                      float shadow_mode,
                      float stable_shadow_samples,
                      float lightgroup_id_value,
                      [[resource_table]] KernelGlobals &kg,
                      ShadingData &sd,
                      out float4 diffuse_shading,
                      out float shadow,
                      out float4 ambient_lighting,
                      out float half_lambert_factor,
                      out float blinn_phong_factor)
{
  float self_shadow;
  float cast_shadow;
  node_shader_info(position,
                   normal_in,
                   exponent,
                   shadow_mode,
                   stable_shadow_samples,
                   lightgroup_id_value,kg, sd,
                   diffuse_shading,
                   shadow,
                   ambient_lighting,
                   half_lambert_factor,
                   blinn_phong_factor,
                   self_shadow,
                   cast_shadow);
}
