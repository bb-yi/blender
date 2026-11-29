/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

bool glsl_light_is_zero(float3 value)
{
  return all(lessThanEqual(abs(value), float3(1e-8f)));
}

float glsl_light_power_get(LightData light, LightingType type)
{
  /* Mask anything above 3. See LIGHT_TRANSLUCENT_WITH_THICKNESS. */
  return eevee::light::power_get(light, type);
}

bool glsl_light_linking_affects_receiver(uint2 light_set_membership, uchar receiver_light_set)
{
  return bitmask64_test(light_set_membership, receiver_light_set);
}

float glsl_light_shape_radiance(LightData light)
{
  if (light.type == LIGHT_RECT || light.type == LIGHT_ELLIPSE) {
    float area = light_area_data_get(light).size.x * light_area_data_get(light).size.y * 4.0f;
    if (light.type == LIGHT_ELLIPSE) {
      area *= M_PI / 4.0f;
    }
    return float(M_1_PI) / area;
  }

  if (light.type == LIGHT_OMNI_SPHERE || light.type == LIGHT_OMNI_DISK ||
      light.type == LIGHT_SPOT_SPHERE || light.type == LIGHT_SPOT_DISK)
  {
    float area = float(4.0f * M_PI) * square(light_local_data_get(light).local.shape_radius);
    return 1.0f / (area * float(M_PI));
  }

  if (is_sun_light(light.type)) {
    float inv_sin_sq = 1.0f + 1.0f / square(light_sun_data_get(light).shape_radius);
    return float(M_1_PI) * inv_sin_sq;
  }

  return 1.0f;
}

float glsl_light_point_radiance(LightData light)
{
  if (light.type == LIGHT_RECT || light.type == LIGHT_ELLIPSE) {
    float area = light_area_data_get(light).size.x * light_area_data_get(light).size.y * 4.0f;
    float tmp = M_PI_2 / (M_PI_2 + sqrt(area));
    float mrp_scaling = tmp + (1.0f - tmp) * M_1_PI;
    return float(M_1_PI) * mrp_scaling;
  }

  if (light.type == LIGHT_OMNI_SPHERE || light.type == LIGHT_OMNI_DISK ||
      light.type == LIGHT_SPOT_SPHERE || light.type == LIGHT_SPOT_DISK)
  {
    return float(1.0f / (4.0f * M_PI));
  }

  if (is_sun_light(light.type)) {
    return 1.0f;
  }

  return 1.0f;
}

float glsl_light_friendly_power(LightData light, LightingType type)
{
  float shape_power = glsl_light_shape_radiance(light);
  float point_power = glsl_light_point_radiance(light);
  if (shape_power <= 1e-16f) {
    return 0.0f;
  }
  return glsl_light_power_get(light, type) * (point_power / shape_power);
}

float3 glsl_light_resolve_normal(KernelGlobals &kg, ShadingData &sd, float3 normal_value)
{
  float normal_len_squared = dot(normal_value, normal_value);
  if (normal_len_squared > 1e-16f) {
    return normal_value * inversesqrt(normal_len_squared);
  }

  float geom_len_squared = dot(sd.Ng, sd.Ng);
  if (geom_len_squared > 1e-16f) {
    return sd.Ng * inversesqrt(geom_len_squared);
  }

  return float3(0.0f, 0.0f, 1.0f);
}

#define GLSL_LIGHT_TYPE_INVALID 0
#define GLSL_LIGHT_TYPE_SUN 1
#define GLSL_LIGHT_TYPE_POINT 2
#define GLSL_LIGHT_TYPE_SPOT 3
#define GLSL_LIGHT_TYPE_AREA_RECT 4
#define GLSL_LIGHT_TYPE_AREA_ELLIPSE 5

struct GLSLLight {
  bool valid;
  uint index;
  uint shader_parameter_uid;
  int type;
  int lightgroup_id;
  float3 vector;
  float3 position;
  float3 direction;
  float distance;
  float3 diffuse_color;
  float3 specular_color;
  float attenuation;
  /* Surface influence cutoff radius in world units. Sun/invalid lights return zero. */
  float influence_radius;
};

struct GLSLLightIterator {
  uint phase;
  uint light_index;
  uint public_index;
};

struct GLSLLightIteratorSample {
  GLSLLight light;
  uint light_index;
  bool is_local;
};

GLSLLight glsl_light_default()
{
  GLSLLight light;
  light.valid = false;
  light.index = 0u;
  light.shader_parameter_uid = 0u;
  light.type = GLSL_LIGHT_TYPE_INVALID;
  light.lightgroup_id = 0;
  light.vector = float3(0.0f, 0.0f, 1.0f);
  light.position = float3(0.0f);
  light.direction = float3(0.0f);
  light.distance = 0.0f;
  light.diffuse_color = float3(0.0f);
  light.specular_color = float3(0.0f);
  light.attenuation = 0.0f;
  light.influence_radius = 0.0f;
  return light;
}

float glsl_light_parameter_float(GLSLLight light, uint lo, uint hi, float fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 1u, value);
  return valid ? value.x : fallback;
}

int glsl_light_parameter_int(GLSLLight light, uint lo, uint hi, int fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 2u, value);
  return valid ? int(value.x) : fallback;
}

bool glsl_light_parameter_bool(GLSLLight light, uint lo, uint hi, bool fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 3u, value);
  return valid ? value.x != 0.0f : fallback;
}

float2 glsl_light_parameter_vec2(GLSLLight light, uint lo, uint hi, float2 fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 4u, value);
  return valid ? value.xy : fallback;
}

float3 glsl_light_parameter_vec3(GLSLLight light, uint lo, uint hi, float3 fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 5u, value);
  return valid ? value.xyz : fallback;
}

float4 glsl_light_parameter_vec4(GLSLLight light, uint lo, uint hi, float4 fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 6u, value);
  return valid ? value : fallback;
}

float4 glsl_light_parameter_color(GLSLLight light, uint lo, uint hi, float4 fallback, out bool valid)
{
  float4 value;
  valid = light_shader_parameter_read(light.shader_parameter_uid, lo, hi, 7u, value);
  return valid ? value : fallback;
}

#if defined(GPU_FRAGMENT_SHADER) && defined(MAT_GLSL_LIGHT_ACCESS)

bool glsl_light_index_matches_locality(uint light_index, bool is_local)
{
  bool expected_is_local = light_index < light_cull_buf.local_lights_len;
  return expected_is_local == is_local;
}

bool glsl_light_lookup(KernelGlobals &kg, ShadingData &sd, uint light_index,
                       bool is_local,
                       out LightData light,
                       out LightVector light_vector,
                       out bool is_directional)
{
  if ((light_index >= light_cull_buf.items_count) ||
      !glsl_light_index_matches_locality(light_index, is_local))
  {
    return false;
  }

  light = light_buf[light_index];
  if (glsl_light_is_zero(light.color)) {
    return false;
  }

  ObjectInfos object_infos = kg.object_infos_get(sd);
  uchar receiver_light_set = receiver_light_set_get(object_infos);
  if (!glsl_light_linking_affects_receiver(light.light_set_membership, receiver_light_set)) {
    return false;
  }

  is_directional = !is_local;
  light_vector = light_vector_get(light, is_directional, sd.P);
  return true;
}

bool glsl_light_loop_accept(KernelGlobals &kg, ShadingData &sd, uint light_index, bool is_local)
{
  LightData light;
  LightVector light_vector;
  bool is_directional;
  if (!glsl_light_lookup(kg, sd, light_index, is_local, light, light_vector, is_directional)) {
    return false;
  }

  float diffuse_power = glsl_light_power_get(light, LIGHT_DIFFUSE);
  float specular_power = glsl_light_power_get(light, LIGHT_SPECULAR);
  return max(diffuse_power, specular_power) >= LIGHT_ATTENUATION_THRESHOLD;
}

bool glsl_light_find_ordinal(KernelGlobals &kg, ShadingData &sd, int light_ordinal, out uint r_light_index, out bool r_is_local)
{
  if (light_ordinal < 0) {
    return false;
  }

  int current = 0;
  for (uint light_index = 0u; light_index < light_cull_buf.visible_count; light_index++) {
    bool is_local = true;
    if (!glsl_light_loop_accept(kg, sd, light_index, is_local)) {
      continue;
    }
    if (current == light_ordinal) {
      r_light_index = light_index;
      r_is_local = is_local;
      return true;
    }
    current += 1;
  }
  for (uint light_index = light_cull_buf.local_lights_len; light_index < light_cull_buf.items_count;
       light_index++)
  {
    bool is_local = false;
    if (!glsl_light_loop_accept(kg, sd, light_index, is_local)) {
      continue;
    }
    if (current == light_ordinal) {
      r_light_index = light_index;
      r_is_local = is_local;
      return true;
    }
    current += 1;
  }
  return false;
}

int glsl_light_public_type(LightData light)
{
  if (is_sun_light(light.type)) {
    return GLSL_LIGHT_TYPE_SUN;
  }
  if (is_spot_light(light.type)) {
    return GLSL_LIGHT_TYPE_SPOT;
  }
  if (light.type == LIGHT_RECT) {
    return GLSL_LIGHT_TYPE_AREA_RECT;
  }
  if (light.type == LIGHT_ELLIPSE) {
    return GLSL_LIGHT_TYPE_AREA_ELLIPSE;
  }
  return GLSL_LIGHT_TYPE_POINT;
}

bool glsl_light_shader_eval(uint light_index,
                            LightData light,
                            LightVector light_vector,
                            bool is_directional,
                            GLSLLight &result)
{
#if defined(MAT_GLSL_LIGHT_SHADER_EVAL)
  int light_shader_index = light_shader_index_buf[light_index];
  int light_shader_uniform_index = (light_shader_index < -1) ? -light_shader_index - 2 : -1;
  float4 light_shader;
  if (light_shader_uniform_index >= 0) {
    light_shader = light_shader_uniform_buf[light_shader_uniform_index];
  }
#  if defined(LIGHT_SHADER_TEXTURE_EVAL)
  else if (light_shader_index >= 0) {
    light_shader = texelFetch(light_shader_tx, int3(int2(gl_FragCoord.xy), light_shader_index), 0);
  }
#  endif
  else {
    return false;
  }

  result.diffuse_color = light_shader.rgb * glsl_light_friendly_power(light, LIGHT_DIFFUSE);
  result.specular_color = light_shader.rgb * glsl_light_friendly_power(light, LIGHT_SPECULAR);
  result.attenuation = light_attenuation_common(light, is_directional, light_vector.L) *
                       light_shader.a;
  if (!is_directional) {
    result.attenuation *= light_influence_cutoff(
        light_vector.dist, light_local_data_get(light).local.influence_radius_invsqr_surface);
  }
  return true;
#else
  UNUSED_VARS(light_index);
  UNUSED_VARS(light);
  UNUSED_VARS(light_vector);
  UNUSED_VARS(is_directional);
  UNUSED_VARS(result);
  return false;
#endif
}

GLSLLight glsl_light_build(KernelGlobals &kg, ShadingData &sd, uint light_index, bool is_local, uint public_index)
{
  GLSLLight result = glsl_light_default();
  LightData light;
  LightVector light_vector;
  bool is_directional;
  if (!glsl_light_lookup(kg, sd, light_index, is_local, light, light_vector, is_directional)) {
    return result;
  }

  result.valid = true;
  result.index = public_index;
  result.shader_parameter_uid = light.shader_parameter_uid;
  result.type = glsl_light_public_type(light);
  result.lightgroup_id = light.lightgroup_id;
  result.vector = light_vector.L;
  result.position = is_directional ? float3(0.0f) : light.position();
  if (is_directional) {
    result.direction = light_sun_data_get(light).direction;
  }
  else if (is_spot_light(light.type) || is_area_light(light.type)) {
    result.direction = light.z_axis();
  }
  else {
    result.direction = float3(0.0f);
  }
  result.distance = light_vector.dist;
  if (!is_directional) {
    float inverse_radius_squared = light_local_data_get(light).local.influence_radius_invsqr_surface;
    result.influence_radius = inverse_radius_squared > 0.0f ?
                                  inversesqrt(inverse_radius_squared) : 0.0f;
  }
  result.diffuse_color = light.color * glsl_light_friendly_power(light, LIGHT_DIFFUSE);
  result.specular_color = light.color * glsl_light_friendly_power(light, LIGHT_SPECULAR);
  result.attenuation = light_point_light(light, is_directional, light_vector) *
                       light_attenuation_surface(light, is_directional, light_vector);
  glsl_light_shader_eval(light_index, light, light_vector, is_directional, result);
  return result;
}

int glsl_light_count(KernelGlobals &kg, ShadingData &sd)
{
  int count = 0;
  for (uint light_index = 0u; light_index < light_cull_buf.visible_count; light_index++) {
    bool is_local = true;
    if (!glsl_light_loop_accept(kg, sd, light_index, is_local)) {
      continue;
    }
    count += 1;
  }
  for (uint light_index = light_cull_buf.local_lights_len; light_index < light_cull_buf.items_count;
       light_index++)
  {
    bool is_local = false;
    if (!glsl_light_loop_accept(kg, sd, light_index, is_local)) {
      continue;
    }
    count += 1;
  }
  return count;
}

GLSLLightIterator glsl_light_iterator_init()
{
  GLSLLightIterator iterator;
  iterator.phase = 0u;
  iterator.light_index = 0u;
  iterator.public_index = 0u;
  return iterator;
}

bool glsl_light_iterator_next(KernelGlobals &kg, ShadingData &sd, GLSLLightIterator &iterator, out GLSLLightIteratorSample light_sample)
{
  while (iterator.phase < 2u) {
    if (iterator.phase == 0u) {
      while (iterator.light_index < light_cull_buf.visible_count) {
        uint light_index = iterator.light_index++;
        if (!glsl_light_loop_accept(kg, sd, light_index, true)) {
          continue;
        }
        light_sample.light = glsl_light_build(kg, sd, light_index, true, iterator.public_index++);
        light_sample.light_index = light_index;
        light_sample.is_local = true;
        return true;
      }
      iterator.phase = 1u;
      iterator.light_index = light_cull_buf.local_lights_len;
      continue;
    }

    while (iterator.light_index < light_cull_buf.items_count) {
      uint light_index = iterator.light_index++;
      if (!glsl_light_loop_accept(kg, sd, light_index, false)) {
        continue;
      }
      light_sample.light = glsl_light_build(kg, sd, light_index, false, iterator.public_index++);
      light_sample.light_index = light_index;
      light_sample.is_local = false;
      return true;
    }
    iterator.phase = 2u;
  }

  light_sample.light = glsl_light_default();
  light_sample.light_index = 0u;
  light_sample.is_local = false;
  return false;
}

GLSLLight glsl_light_get(KernelGlobals &kg, ShadingData &sd, int light_ordinal)
{
  uint light_index = 0u;
  bool is_local = false;
  if (!glsl_light_find_ordinal(kg, sd, light_ordinal, light_index, is_local)) {
    return glsl_light_default();
  }
  return glsl_light_build(kg, sd, light_index, is_local, uint(light_ordinal));
}

#  if defined(MAT_MATERIAL_HW_SHADOW) && defined(GPU_FRAGMENT_SHADER)
float glsl_light_material_shadow(KernelGlobals &kg, ShadingData &sd, LightData light,
                                 bool directional, float3 normal, bool cast_only)
{
  if (!eevee::material_shadow_is_enabled()) {
    return -1.0f;
  }
  if (light.hwrt_shadow_layer < 0) {
    return 1.0f;
  }
  ObjectInfos object = kg.object_infos_get(sd);
#    if !defined(MAT_DEPTH_OFFSET) && !defined(MAT_DEPTH)
  if (object.shadow_terminator_normal_offset == 0.0f && light.filter_radius <= 0.0f) {
    return -1.0f;
  }
#    endif
  float3 position = sd.P;
#    if defined(MAT_DEPTH_OFFSET_NO_LIGHTING) || defined(MAT_DEPTH)
  position = sd.forward_lighting_P;
#    endif
  float3 result = eevee::material_shadow_node_light(light, directional, position, sd.Ng,
      glsl_light_resolve_normal(kg, sd, normal), object.shadow_terminator_normal_offset,
      object.shadow_terminator_geometry_offset, kg.resource_id_get(sd), cast_only,
      1, -1.0f, 0.0f, 0, sd.frag_co.xy);
  return cast_only ? 1.0f - result.z : result.x;
}
#  endif

float glsl_light_shadow_raw(KernelGlobals &kg, ShadingData &sd, uint light_index, bool is_local, float3 shading_normal)
{
#  if defined(MAT_GLSL_LIGHT_SHADOW_ACCESS)
  LightData light;
  LightVector light_vector;
  bool is_directional;
  if (!glsl_light_lookup(kg, sd, light_index, is_local, light, light_vector, is_directional)) {
    return 0.0f;
  }

  ObjectInfos object_infos = kg.object_infos_get(sd);
#  if defined(MAT_MATERIAL_HW_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  float queried = glsl_light_material_shadow(kg, sd, light, is_directional, shading_normal, false);
  if (queried >= 0.0f) {
    return queried;
  }
#  endif
#  if defined(MAT_SHADER_INFO_FORWARD_HARDWARE_SHADOW)
  [[resource_table]] const eevee::LightEvalData &light_eval = resource_table_get(eevee::LightEvalData);
  float4 result = eevee::forward_shadow_classified(light_eval, light, light_vector, is_directional,
                                                  sd.P, sd.Ng, kg.resource_id_get(sd), sd.frag_co.xy);
  if (result.x >= 0.0f) {
    return dot(result.rgb, float3(0.2126f, 0.7152f, 0.0722f));
  }
#  endif
#  if defined(MAT_SHADER_INFO_HARDWARE_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  if (shader_info_hardware_shadow_layers > 0) {
    if (light.hwrt_shadow_layer < 0 || light.hwrt_shadow_layer >= shader_info_hardware_shadow_layers) {
      return 1.0f;
    }
    float3 visibility = texelFetch(shader_info_hardware_visibility_tx,
                                  int3(int2(sd.frag_co.xy), light.hwrt_shadow_layer), 0).rgb;
    return dot(visibility, float3(0.2126f, 0.7152f, 0.0722f));
  }
#  endif
  float3 geometry_normal = glsl_light_resolve_normal(kg, sd, sd.Ng);
  float3 resolved_shading_normal = glsl_light_resolve_normal(kg, sd, shading_normal);

  if (light.tilemap_index == LIGHT_NO_SHADOW) {
    return 1.0f;
  }

  return eevee_shadow_eval(sd.frag_co.xy, light,
                           is_directional,
                           false,
                           false,
                           0.0f,
                           sd.P,
                           geometry_normal,
                           resolved_shading_normal,
                           object_infos.shadow_terminator_normal_offset,
                           object_infos.shadow_terminator_geometry_offset,
                           eevee_uniform_data_get().shadow.ray_count,
                           eevee_uniform_data_get().shadow.step_count);
#  else
  return 0.0f;
#  endif
}

float glsl_light_shadow(KernelGlobals &kg, ShadingData &sd, int light_ordinal, float3 shading_normal)
{
  uint light_index = 0u;
  bool is_local = false;
  if (!glsl_light_find_ordinal(kg, sd, light_ordinal, light_index, is_local)) {
    return 0.0f;
  }
  return glsl_light_shadow_raw(kg, sd, light_index, is_local, shading_normal);
}

float glsl_light_cast_shadow_raw(KernelGlobals &kg, ShadingData &sd, uint light_index, bool is_local, float3 shading_normal)
{
#  if defined(SHADOW_CASTER_CLASSIFY)
  LightData light;
  LightVector light_vector;
  bool is_directional;
  if (!glsl_light_lookup(kg, sd, light_index, is_local, light, light_vector, is_directional)) {
    return 1.0f;
  }
#  if defined(MAT_MATERIAL_HW_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  float queried = glsl_light_material_shadow(kg, sd, light, is_directional, shading_normal, true);
  if (queried >= 0.0f) {
    return queried;
  }
#  endif
#  if defined(MAT_SHADER_INFO_FORWARD_HARDWARE_SHADOW)
  [[resource_table]] const eevee::LightEvalData &light_eval = resource_table_get(eevee::LightEvalData);
  float4 result = eevee::forward_shadow_classified(light_eval, light, light_vector, is_directional,
                                                  sd.P, sd.Ng, kg.resource_id_get(sd), sd.frag_co.xy);
  if (result.x >= 0.0f) {
    return saturate(dot(result.rgb, float3(0.2126f, 0.7152f, 0.0722f)) + result.a -
                    light_eval.forward_shadow.cast_overlap(light.hwrt_shadow_layer));
  }
#  elif defined(MAT_SHADER_INFO_HARDWARE_SHADOW)
  if (shader_info_hardware_shadow_layers > 0) {
    if (light.hwrt_shadow_layer < 0 || light.hwrt_shadow_layer >= shader_info_hardware_shadow_layers) {
      return 1.0f;
    }
    int3 pixel = int3(int2(sd.frag_co.xy), light.hwrt_shadow_layer);
    float4 result = texelFetch(shader_info_hardware_visibility_tx, pixel, 0);
    float visibility = dot(result.rgb, float3(0.2126f, 0.7152f, 0.0722f)) + result.a;
#    if defined(MAT_SHADER_INFO_HARDWARE_CAST_OVERLAP)
    if (all(lessThan(pixel, textureSize(shader_info_hardware_overlap_tx, 0)))) {
      uint code = uint(round(texelFetch(shader_info_hardware_overlap_tx, pixel, 0).r * 255.0f));
      visibility -= code == 1u ? 1.0f : float(code & 15u) / float((code >> 4u) + 1u);
    }
#    endif
    return saturate(visibility);
  }
#  endif
  if (light.tilemap_index == LIGHT_NO_SHADOW) {
    return 1.0f;
  }

  ObjectInfos object_infos = kg.object_infos_get(sd);
  float3 geometry_normal = glsl_light_resolve_normal(kg, sd, sd.Ng);
  float3 resolved_shading_normal = glsl_light_resolve_normal(kg, sd, shading_normal);
  /* Single-sample classification: harder than All + shadow_random. Do not
   * pull in gpu_shader_material_shader_info.glsl ([[node]] overloads). */
  float3 classification = eevee_shadow_caster_classification_seeded(
      light,
      is_directional,
      kg.resource_id_get(sd),
      sd.P,
      geometry_normal,
      resolved_shading_normal,
      object_infos.shadow_terminator_normal_offset,
      object_infos.shadow_terminator_geometry_offset,
      1,
      8,
      float3(0.5f),
      float2(0.0f));
  return 1.0f - saturate(classification.z);
#  else
  UNUSED_VARS(light_index);
  UNUSED_VARS(is_local);
  UNUSED_VARS(shading_normal);
  return 1.0f;
#  endif
}

#else

int glsl_light_count(KernelGlobals &kg, ShadingData &sd)
{
  return 0;
}

GLSLLightIterator glsl_light_iterator_init()
{
  GLSLLightIterator iterator;
  iterator.phase = 2u;
  iterator.light_index = 0u;
  iterator.public_index = 0u;
  return iterator;
}

bool glsl_light_iterator_next(KernelGlobals &kg, ShadingData &sd, GLSLLightIterator &iterator,
                              out GLSLLightIteratorSample light_sample)
{
  UNUSED_VARS(iterator);
  light_sample.light = glsl_light_default();
  light_sample.light_index = 0u;
  light_sample.is_local = false;
  return false;
}

GLSLLight glsl_light_get(KernelGlobals &kg, ShadingData &sd, int light_ordinal)
{
  UNUSED_VARS(light_ordinal);
  return glsl_light_default();
}

float glsl_light_shadow(KernelGlobals &kg, ShadingData &sd, int light_ordinal, float3 shading_normal)
{
  UNUSED_VARS(light_ordinal);
  UNUSED_VARS(shading_normal);
  return 0.0f;
}

float glsl_light_shadow_raw(KernelGlobals &kg, ShadingData &sd, uint light_index, bool is_local, float3 shading_normal)
{
  UNUSED_VARS(light_index);
  UNUSED_VARS(is_local);
  UNUSED_VARS(shading_normal);
  return 0.0f;
}

float glsl_light_cast_shadow_raw(KernelGlobals &kg, ShadingData &sd, uint light_index, bool is_local, float3 shading_normal)
{
  UNUSED_VARS(light_index);
  UNUSED_VARS(is_local);
  UNUSED_VARS(shading_normal);
  return 1.0f;
}

#endif
