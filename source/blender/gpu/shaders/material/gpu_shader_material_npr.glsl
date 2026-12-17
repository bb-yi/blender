/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER

#  if defined(NPR_SHADER) && defined(GPU_FRAGMENT_SHADER) && defined(MAT_NPR_LIGHTING)

bool npr_is_zero(float3 value)
{
  return all(lessThanEqual(abs(value), float3(1e-8f)));
}

bool npr_light_linking_affects_receiver(uint2 light_set_membership, uchar receiver_light_set)
{
  return bitmask64_test(light_set_membership, receiver_light_set);
}

float npr_light_power_get(LightData light, LightingType type)
{
  /* Mask anything above 3. See LIGHT_TRANSLUCENT_WITH_THICKNESS. */
  return eevee::light::power_get(light, type);
}

bool foreach_light_setup(KernelGlobals &kg, ShadingData &sd, uint l_idx,
                         bool is_directional,
                         float3 N,
                         out float4 out_color,
                         out float3 out_vector,
                         out float out_distance,
                         out float out_attenuation,
                         out float out_shadow_mask)
{
  LightData light = light_buf[l_idx];
  if (npr_is_zero(light.color)) {
    return false;
  }

  ObjectInfos object_infos = drw_infos[kg.resource_id_get(sd)];
  uchar receiver_light_set = receiver_light_set_get(object_infos);
  if (!npr_light_linking_affects_receiver(light.light_set_membership, receiver_light_set)) {
    return false;
  }

  LightVector lv = light_vector_get(light, is_directional, sd.P);
  float attenuation = light_attenuation_volume(light, is_directional, lv);
  if (attenuation < LIGHT_ATTENUATION_THRESHOLD) {
    return false;
  }

  float3 V = kg.view_matrices_get(sd).world_incident_vector(sd.P);
  float4 ltc_mat = float4(1.0f, 0.0f, 0.0f, 1.0f);
  float ltc = eevee_light_ltc(utility_tx, light, lv.L, V, lv, ltc_mat);
  attenuation *= ltc * npr_light_power_get(light, LIGHT_DIFFUSE);
  if (attenuation < LIGHT_ATTENUATION_THRESHOLD) {
    return false;
  }

  float shadow_mask = 1.0f;
  bool needs_native = true;
#if defined(MAT_MATERIAL_HW_SHADOW) && defined(GPU_FRAGMENT_SHADER)
  if (eevee::material_shadow_is_enabled()) {
    needs_native = false;
    if (light.hwrt_shadow_layer >= 0) {
      shadow_mask = dot(N, lv.L) > 0.0f ? eevee::material_shadow_node_light(
          light, is_directional, sd.P, sd.Ng, N, 0.0f, 0.0f, kg.resource_id_get(sd),
          false, 1, -1.0f, 0.0f, 0, sd.frag_co.xy).x : 0.0f;
    }
  }
#endif
  if (needs_native && light.tilemap_index != LIGHT_NO_SHADOW) {
    shadow_mask = eevee_shadow_eval(sd.frag_co.xy, light,
                                    is_directional,
                                    false,
                                    false,
                                    0.0f,
                                    sd.P,
                                    sd.Ng,
                                    N,
                                    0.0f,
                                    0.0f,
                                    eevee_uniform_data_get().shadow.ray_count,
                                    eevee_uniform_data_get().shadow.step_count);
    shadow_mask *= dot(N, lv.L) > 0.0f ? 1.0f : 0.0f;
  }

  out_color = float4(light.color, 1.0f);
  out_vector = lv.L;
  out_distance = lv.dist;
  out_attenuation = attenuation;
  out_shadow_mask = shadow_mask;
  return true;
}

#define NPR_LIGHT_CHUNK_LOCAL 0u
#define NPR_LIGHT_CHUNK_DIRECTIONAL 1u
#define NPR_LIGHT_CHUNK_DONE 2u

struct NPRLightChunkIterator {
  uint phase;
  uint tile_word_offset;
  uint word_index;
  uint word_end;
  uint zbin_min;
  uint zbin_max;
  uint directional_index;
};

NPRLightChunkIterator npr_light_chunk_iterator_init(float2 pixel, float linear_view_z)
{
  NPRLightChunkIterator iterator;
  iterator.phase = NPR_LIGHT_CHUNK_LOCAL;
  iterator.tile_word_offset = 0u;
  iterator.word_index = 0u;
  iterator.word_end = 0u;
  iterator.zbin_min = 0u;
  iterator.zbin_max = 0u;
  iterator.directional_index = light_cull_buf.local_lights_len;

#ifdef LIGHT_ITER_FORCE_NO_CULLING
  if (light_cull_buf.visible_count == 0u) {
    iterator.phase = NPR_LIGHT_CHUNK_DIRECTIONAL;
  }
  else {
    iterator.word_end = (light_cull_buf.visible_count - 1u) >> 5u;
  }
#else
  uint2 tile_co = uint2(pixel / light_cull_buf.tile_size);
  iterator.tile_word_offset =
      (tile_co.x + tile_co.y * light_cull_buf.tile_x_len) * light_cull_buf.tile_word_len;

  int zbin_index = eevee::light::culling_z_to_zbin(
      light_cull_buf.zbin_scale, light_cull_buf.zbin_bias, linear_view_z);
  zbin_index = clamp(zbin_index, 0, CULLING_ZBIN_COUNT - 1);
  uint zbin_data = light_zbin_buf[zbin_index];
  iterator.zbin_min = zbin_data & 0xFFFFu;
  iterator.zbin_max = zbin_data >> 16u;

#  ifdef GPU_METAL
  iterator.zbin_min = simd_broadcast_first(simd_min(iterator.zbin_min));
  iterator.zbin_max = simd_broadcast_first(simd_max(iterator.zbin_max));
#  endif

  iterator.word_index = iterator.zbin_min >> 5u;
  iterator.word_end = iterator.zbin_max >> 5u;
#endif

  return iterator;
}

bool npr_light_chunk_iterator_next(NPRLightChunkIterator &iterator,
                                   out uint chunk_base,
                                   out uint chunk_word,
                                   out bool is_local)
{
  if (iterator.phase == NPR_LIGHT_CHUNK_LOCAL) {
    if (iterator.word_index <= iterator.word_end) {
      uint word_index = iterator.word_index++;
      chunk_base = word_index * 32u;

#ifdef LIGHT_ITER_FORCE_NO_CULLING
      uint local_count = min(32u, light_cull_buf.visible_count - chunk_base);
      chunk_word = eevee::light::bitfield_mask(local_count, 0u);
#else
      chunk_word = light_tile_buf[iterator.tile_word_offset + word_index];
      chunk_word &= eevee::light::zbin_mask(
          word_index, iterator.zbin_min, iterator.zbin_max);

#  ifdef GPU_METAL
      chunk_word = simd_broadcast_first(simd_or(chunk_word));
#  endif
#endif

      is_local = true;
      return true;
    }
    iterator.phase = NPR_LIGHT_CHUNK_DIRECTIONAL;
  }

  if (iterator.phase == NPR_LIGHT_CHUNK_DIRECTIONAL) {
    if (iterator.directional_index < light_cull_buf.items_count) {
      chunk_base = iterator.directional_index++;
      chunk_word = 1u;
      is_local = false;
      return true;
    }
    iterator.phase = NPR_LIGHT_CHUNK_DONE;
  }

  chunk_base = 0u;
  chunk_word = 0u;
  is_local = false;
  return false;
}

NPRLightChunkIterator npr_light_chunk_iterator_init_for_shading(KernelGlobals &kg,
                                                               ShadingData &sd)
{
  return npr_light_chunk_iterator_init(
      sd.frag_co.xy, kg.view_matrices_get(sd).point_world_to_view(sd.P).z);
}

#    define FOREACH_LIGHT_BEGIN(N, out_color, out_vector, out_distance, out_attenuation, out_shadow_mask) \
      { \
        NPRLightChunkIterator npr_light_iterator = npr_light_chunk_iterator_init_for_shading(kg, sd); \
        uint npr_light_chunk_base; \
        uint npr_light_chunk_word; \
        bool is_local; \
        while (npr_light_chunk_iterator_next( \
            npr_light_iterator, npr_light_chunk_base, npr_light_chunk_word, is_local)) \
        { \
          int npr_light_bit_index; \
          while ((npr_light_bit_index = findLSB(npr_light_chunk_word)) != -1) { \
            npr_light_chunk_word &= ~(1u << uint(npr_light_bit_index)); \
            uint l_idx = npr_light_chunk_base + uint(npr_light_bit_index); \
      if (!foreach_light_setup(kg, sd, l_idx, \
                               !is_local, \
                               N, \
                               out_color, \
                               out_vector, \
                               out_distance, \
                               out_attenuation, \
                               out_shadow_mask)) \
      { \
        continue; \
      }

#    define FOREACH_LIGHT_END() \
  } \
  } \
  }

#  else

#    if !defined(FOREACH_LIGHT_BEGIN)
#      define FOREACH_LIGHT_BEGIN( \
          N, out_color, out_vector, out_distance, out_attenuation, out_shadow_mask) \
        if (false) {
#    endif

#    if !defined(FOREACH_LIGHT_END)
#      define FOREACH_LIGHT_END() }
#    endif

#  endif

#else

/**
 * Dummy functions for gpu_shader_dependency.
 * Functions need parameters to be reflected, but zones use custom IO handling.
 */
[[node]]
void FOREACH_LIGHT_BEGIN(float dummy)
{
}

[[node]]
void FOREACH_LIGHT_END(float dummy)
{
}

#endif

[[node]]
void npr_image_sample_view(TextureHandle image, float2 offset, [[resource_table]] KernelGlobals &kg, ShadingData &sd, float4 &color, float &alpha, float &value, float3 &data_vector)
{
#if (defined(NPR_SHADER) || defined(MAT_FILTER)) && defined(GPU_FRAGMENT_SHADER)
  color = TextureHandle_eval(kg, sd, image, offset.xy, false);
  alpha = color.a;
#  if defined(MAT_FILTER)
  if (TextureHandle_stores_transmittance_alpha(image)) {
    alpha = saturate(1.0f - alpha);
  }
  if (TextureHandle_is_scene_depth(image)) {
    alpha = color.r;
  }
#  else
  if (TextureHandle_is_scene_depth(image)) {
    alpha = color.r;
  }
#  endif
#else
  color = float4(0.0f);
  alpha = 0.0f;
#endif
  value = color.r;
  data_vector = color.rgb;
}

[[node]]
void npr_image_sample_texel(TextureHandle image, float2 offset, [[resource_table]] KernelGlobals &kg, ShadingData &sd, float4 &color, float &alpha, float &value, float3 &data_vector)
{
#if (defined(NPR_SHADER) || defined(MAT_FILTER)) && defined(GPU_FRAGMENT_SHADER)
  color = TextureHandle_eval(kg, sd, image, offset.xy, true);
  alpha = color.a;
#  if defined(MAT_FILTER)
  if (TextureHandle_stores_transmittance_alpha(image)) {
    alpha = saturate(1.0f - alpha);
  }
  if (TextureHandle_is_scene_depth(image)) {
    alpha = color.r;
  }
#  else
  if (TextureHandle_is_scene_depth(image)) {
    alpha = color.r;
  }
#  endif
#else
  color = float4(0.0f);
  alpha = 0.0f;
#endif
  value = color.r;
  data_vector = color.rgb;
}

[[node]]
void npr_image_sample_uv(TextureHandle image, float2 uv, [[resource_table]] KernelGlobals &kg, ShadingData &sd, float4 &color, float &alpha, float &value, float3 &data_vector)
{
#if (defined(NPR_SHADER) || defined(MAT_FILTER)) && defined(GPU_FRAGMENT_SHADER)
  color = TextureHandle_eval_uv(kg, sd, image, uv.xy);
  alpha = color.a;
#  if defined(MAT_FILTER)
  if (TextureHandle_stores_transmittance_alpha(image)) {
    alpha = saturate(1.0f - alpha);
  }
  if (TextureHandle_is_scene_depth(image)) {
    alpha = color.r;
  }
#  else
  if (TextureHandle_is_scene_depth(image)) {
    alpha = color.r;
  }
#  endif
#else
  color = float4(0.0f);
  alpha = 0.0f;
#endif
  value = color.r;
  data_vector = color.rgb;
}

[[node]]
void npr_input(TextureHandle &combined_color,
               TextureHandle &diffuse_color,
               TextureHandle &diffuse_direct,
               TextureHandle &diffuse_indirect,
               TextureHandle &specular_color,
               TextureHandle &specular_direct,
               TextureHandle &specular_indirect,
               TextureHandle &emission,
               TextureHandle &position,
               TextureHandle &normal)
{
#if defined(NPR_SHADER) && defined(GPU_FRAGMENT_SHADER)
  npr_input_impl(combined_color,
                 diffuse_color,
                 diffuse_direct,
                 diffuse_indirect,
                 specular_color,
                 specular_direct,
                 specular_indirect,
                 emission,
                 position,
                 normal);
#else
  combined_color = TEXTURE_HANDLE_DEFAULT;
  diffuse_color = TEXTURE_HANDLE_DEFAULT;
  diffuse_direct = TEXTURE_HANDLE_DEFAULT;
  diffuse_indirect = TEXTURE_HANDLE_DEFAULT;
  specular_color = TEXTURE_HANDLE_DEFAULT;
  specular_direct = TEXTURE_HANDLE_DEFAULT;
  specular_indirect = TEXTURE_HANDLE_DEFAULT;
  emission = TEXTURE_HANDLE_DEFAULT;
  position = TEXTURE_HANDLE_DEFAULT;
  normal = TEXTURE_HANDLE_DEFAULT;
#  if defined(MAT_FILTER) && defined(GPU_FRAGMENT_SHADER)
  combined_color = TextureHandle_new(TEX_HANDLE_SCENE, 0);
  emission = TextureHandle_new(TEX_HANDLE_SCENE, 5);
  position = TextureHandle_new(TEX_HANDLE_SCENE, 4);
#    ifdef MAT_FILTER_NPR_LIGHTING
  normal = TextureHandle_new(TEX_HANDLE_NORMAL, 0);
  diffuse_color = TextureHandle_new(TEX_HANDLE_DIFFUSE_COLOR, 0);
  diffuse_direct = TextureHandle_new(TEX_HANDLE_DIFFUSE_DIRECT, 0);
  diffuse_indirect = TextureHandle_new(TEX_HANDLE_DIFFUSE_INDIRECT, 0);
  specular_color = TextureHandle_new(TEX_HANDLE_SPECULAR_COLOR, 0);
  specular_direct = TextureHandle_new(TEX_HANDLE_SPECULAR_DIRECT, 0);
  specular_indirect = TextureHandle_new(TEX_HANDLE_SPECULAR_INDIRECT, 0);
#    endif
#  endif
#endif
}

[[node]]
void npr_rgba(float4 color, float alpha, float replace_alpha, float premultiply,
              float premultiplied, float4 &result)
{
  float a = saturate(replace_alpha != 0.0f ? alpha : color.a * alpha);
  /* Refraction already carries premultiplied background radiance, including holdouts. */
  float scale = premultiplied != 0.0f ? saturate(alpha) : a;
  result = float4(color.rgb * (premultiply != 0.0f ? scale : 1.0f), a);
}

[[node]]
void npr_output(float4 color, float4 &out_color)
{
  out_color = color;
}

[[node]]
void npr_output_float(float color, float4 &out_color)
{
  out_color = float4(float3(color), 1.0f);
}

[[node]]
void npr_output_vec3(float3 color, float4 &out_color)
{
  out_color = float4(color, 1.0f);
}

[[node]]
void npr_output_texture_handle(TextureHandle color, [[resource_table]] KernelGlobals &kg, ShadingData &sd, float4 &out_color)
{
#if (defined(NPR_SHADER) || defined(MAT_FILTER)) && defined(GPU_FRAGMENT_SHADER)
  out_color = TextureHandle_eval(kg, sd, color, float2(0.0f), false);
#else
  out_color = float4(0.0f);
#endif
}

[[node]]
void npr_displace_combined(float4 &color)
{
#if defined(MAT_DEFERRED_NPR) && defined(GPU_FRAGMENT_SHADER)
  color = g_combined_color;
#else
  color = float4(0.0f);
#endif
}

[[node]]
void npr_screen_displace(float4 image,
                         float3 displacement,
                         float scale,
                         float mask,
                         float max_distance,
                         float3 options,
                         ShadingData &sd,
                         float4 &color)
{
  color = image;
#if defined(MAT_DEFERRED_NPR) && defined(GPU_FRAGMENT_SHADER)
  [[resource_table]] const eevee::Uniform &uni = resource_table_get(eevee::Uniform);
  float2 extent = float2(uni.uniform_buf.film.extent);
  float2 render_size = float2(uni.uniform_buf.film.render_extent - uni.uniform_buf.film.overscan * 2);
  float2 pixel_size = render_size / extent;
  float2 delta = displacement.xy * (scale * saturate(mask));
  if (options.x != 0.0f) {
    delta *= extent;
  }
  float radius = clamp(max_distance, 0.0f, 32.0f);
  delta *= min(1.0f, radius / max(length(delta), 1e-8f));
  /* Some framebuffer conversions truncate to FP16. Avoid turning an integral translation
   * into a fractional edge due to round-off in the length clamp. */
  delta *= pixel_size;
  delta = mix(delta, round(delta), lessThan(abs(delta - round(delta)), float2(1e-5f)));
  /* Negative radius confines sampling to the original instance. */
  float limit = radius * max(pixel_size.x, pixel_size.y);
  sd.npr_screen_displace = float4(delta, options.y != 0.0f ? limit : -limit, options.z);
#endif
}

[[node]]
void npr_refraction(TextureHandle &combined_color, TextureHandle &position)
{
#if defined(NPR_SHADER) && defined(GPU_FRAGMENT_SHADER)
  npr_refraction_impl(combined_color, position);
#else
  combined_color = TEXTURE_HANDLE_DEFAULT;
  position = TEXTURE_HANDLE_DEFAULT;
#endif
}

float4 filter_parameter_value(float index)
{
#if defined(MAT_FILTER) && defined(GPU_FRAGMENT_SHADER)
  return filter_graph_input_buf[int(index)].parameter;
#else
  return float4(0.0f);
#endif
}

[[node]]
void node_filter_parameter_float(float index, out float value)
{
  value = filter_parameter_value(index).x;
}

[[node]]
void node_filter_parameter_vector(float index, out float3 value)
{
  value = filter_parameter_value(index).xyz;
}

[[node]]
void node_filter_parameter_color(float index, out float4 value)
{
  value = filter_parameter_value(index);
}

[[node]]
void node_filter_parameter_bool(float index, out bool value)
{
  value = filter_parameter_value(index).x != 0.0f;
}

[[node]]
void node_filter_parameter_int(float index, out int value)
{
  value = floatBitsToInt(filter_parameter_value(index).x);
}

[[node]]
void node_filter_sdf(float slot, [[resource_table]] KernelGlobals &kg, ShadingData &sd, float &sdf)
{
#if defined(MAT_FILTER) && defined(GPU_FRAGMENT_SHADER)
  TextureHandle image = TextureHandle_new(TEX_HANDLE_FILTER_GRAPH_INPUT, int(slot));
  sdf = TextureHandle_eval(kg, sd, image, float2(0.0f), true).r;
#else
  sdf = 0.0f;
#endif
}

[[node]]
void npr_region_info(TextureHandle image, bool &surface, bool &extended, float3 &source_uv, float3 &target_uv,
                     float3 &offset, float &distance_px)
{
  float3 data = float3(0.0f, 0.0f, 1.0f);
  float2 target = float2(0.0f);
  float2 extent = float2(1.0f);
#if defined(MAT_FILTER) && defined(GPU_FRAGMENT_SHADER)
  data = filter_region_data();
  target = filter_pixel_position();
  if (data.z == 2.0f && image.type != TEX_HANDLE_NULL) {
    data = image.type == TEX_HANDLE_FILTER_GRAPH_INPUT ?
               filter_input_region(image.index, int2(target) - filter_local_origin) :
               float3(0.0f);
  }
  extent = float2(filter_graph_output_extent());
#elif defined(MAT_DEFERRED_NPR) && defined(GPU_FRAGMENT_SHADER)
  target = gl_FragCoord.xy;
  extent = float2(npr_image_extent());
#endif
  surface = data.z == 1.0f;
  extended = data.z == 2.0f;
  offset = float3(data.xy, 0.0f);
  distance_px = length(offset);
  source_uv = float3((target - data.xy) / extent, 0.0f);
  target_uv = float3(target / extent, 0.0f);
}

[[node]]
void node_filter_graph_input(float index, TextureHandle &image)
{
#if defined(MAT_FILTER)
  image = TextureHandle_new(TEX_HANDLE_FILTER_GRAPH_INPUT, int(index));
#else
  image = TEXTURE_HANDLE_DEFAULT;
#endif
}

[[node]]
void node_input_aov(float hash, TextureHandle &color, TextureHandle &value)
{
#if (defined(NPR_SHADER) || defined(MAT_FILTER)) && defined(GPU_FRAGMENT_SHADER)
  input_aov_impl(floatBitsToUint(hash), color, value);
#else
  color = TEXTURE_HANDLE_DEFAULT;
  value = TEXTURE_HANDLE_DEFAULT;
#endif
}
