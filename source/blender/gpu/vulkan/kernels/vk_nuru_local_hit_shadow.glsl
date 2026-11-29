#version 460
#extension GL_EXT_ray_query : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_control_flow_attributes : enable

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

const uint HWRT_CLOSURE_REFRACTION = 12u;
const uint HWRT_PROXY_FLAG_ALPHA_BLEND_TRANSPARENT = 1u << 2u;
const uint HWRT_PROXY_FLAG_THIN_GLASS = 1u << 7u;
const uint LIGHT_OMNI_SPHERE = 10u;
const uint LIGHT_SPOT_SPHERE = 12u;
const uint LIGHT_RECT = 20u;

struct HardwareMaterialProxy {
  vec4 reflection_color_roughness;
  vec4 transmission_color_roughness;
  vec4 ior_closure_type;
  vec4 packed_thickness;
};
struct TriangleNormalRange {
  uint offset;
  uint count;
};

layout(scalar, binding = 0) uniform NuruUniforms {
  mat4 viewinv;
  mat4 wininv;
  ivec4 resolution_layer_type;
  vec4 light_position_radius;
  vec4 light_x_axis_size_x;
  vec4 light_y_axis_size_y;
  vec4 shadow_offset_scale;
  vec4 normal_bias_pad;
  vec4 sampling_rand;
  vec4 caustic_params;
  uvec4 shadow_options;
} uniforms;
layout(binding = 1) uniform accelerationStructureEXT scene;
layout(scalar, binding = 2) readonly buffer B2 { uint tiles_coord_buf[]; };
layout(scalar, binding = 3) readonly buffer B3 { vec4 triangle_normals[]; };
layout(scalar, binding = 4) readonly buffer B4 { TriangleNormalRange triangle_normal_ranges[]; };
layout(scalar, binding = 5) readonly buffer B5 { HardwareMaterialProxy material_proxies[]; };
layout(scalar, binding = 6) readonly buffer B6 { vec4 triangle_smooth_normals[]; };
layout(binding = 16) uniform sampler2D hit_normal_img;
layout(binding = 17) uniform sampler2D hit_world_position_img;
layout(binding = 18) uniform usampler2D hit_identity_img;
layout(binding = 43) uniform writeonly image2DArray shadow_visibility_img;

#include "vk_nuru_shadow_terminator_lib.glsl"

uvec2 unpackUvec2x16(uint packed)
{
  return uvec2(packed & 0xFFFFu, packed >> 16u);
}
vec3 barycentric_expand(vec2 barycentric)
{
  return vec3(max(0.0, 1.0 - barycentric.x - barycentric.y), barycentric.x, barycentric.y);
}
vec3 hit_shadow_receiver_normal(uvec2 tid,
                                vec3 fallback_normal,
                                usampler2D hit_identity_img)
{
  vec3 receiver_normal = normalize(fallback_normal);
  const uvec4 hit_identity = texelFetch(hit_identity_img, ivec2(tid), 0);
  const uint user_id = hit_identity.x;
  const uint primitive_id = hit_identity.y;
  const uint identity_flags = hit_identity.z;
  if (user_id == 0xFFFFFFFFu) {
    return receiver_normal;
  }
  const TriangleNormalRange normal_range = triangle_normal_ranges[user_id];
  if (primitive_id < normal_range.count) {
    receiver_normal = triangle_normals[normal_range.offset + primitive_id].xyz;
  }
  const float len_sq = dot(receiver_normal, receiver_normal);
  if (!(len_sq > 1.0e-10)) {
    receiver_normal = normalize(fallback_normal);
  }
  else {
    receiver_normal *= inversesqrt(len_sq);
  }
  if ((identity_flags & 1u) == 0u) {
    receiver_normal = -receiver_normal;
  }
  return (dot(receiver_normal, fallback_normal) >= 0.0) ? receiver_normal : -receiver_normal;
}
bool is_area_light(uint type)
{
  return type >= LIGHT_RECT;
}
bool is_sphere_light(uint type)
{
  return type == LIGHT_OMNI_SPHERE || type == LIGHT_SPOT_SPHERE;
}
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define uint2 uvec2
#define uint4 uvec4
#include "gpu_shader_hwrt_light_sample.bsl.hh"
#undef float2
#undef float3
#undef float4
#undef uint2
#undef uint4

vec3 sample_local_shadow_target(uvec2 pixel, int sample_index, vec3 P)
{
  uint type = uint(uniforms.resolution_layer_type.w);
  vec2 random_sample = hwrt_shadow_random(pixel, sample_index, uniforms.resolution_layer_type.z,
                                         uniforms.sampling_rand);
  return hwrt_shadow_local_target(uniforms.light_position_radius.xyz + uniforms.shadow_offset_scale.xyz,
                                  P, uniforms.light_position_radius.w, is_area_light(type),
                                  type == LIGHT_RECT, is_sphere_light(type), uniforms.light_x_axis_size_x.xyz,
                                  uniforms.light_y_axis_size_y.xyz, vec2(uniforms.light_x_axis_size_x.w,
                                  uniforms.light_y_axis_size_y.w) * uniforms.shadow_offset_scale.w, random_sample);
}

/* Nuru: classic opaque HWRT shadow. Thin Glass is pass-through; any other triangle blocks. */
/* Per-thread ray budget guarding against an NVIDIA shader-compiler miscompile (595.71,
 * RTX 5090) that spins ray-query loops until the GPU channel dies (Xid 109). Far above any
 * legitimate workload; exhausted threads treat further rays as unoccluded. See
 * vk_nuru_trace_override.glsl for the validation history. */
int g_ray_budget = 65536;

vec3 opaque_shadow_visibility(accelerationStructureEXT scene,
                              vec3 origin,
                              vec3 dir,
                              float t_min,
                              float t_max)
{
  if (g_ray_budget-- <= 0) {
    return vec3(1.0);
  }
  float current_tmin = t_min;
  for (int b = 0; b < 8; b++) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, scene, gl_RayFlagsOpaqueEXT, HWRT_SHADOW_CASTER_MASK, origin, current_tmin, dir, t_max);
    int proceed_guard_rq = 4096;
    while (rayQueryProceedEXT(rq) && (proceed_guard_rq-- > 0)) {
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      return vec3(1.0);
    }
    const float hit_distance = rayQueryGetIntersectionTEXT(rq, true);
    const uint hit_user_id = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true));
    const HardwareMaterialProxy proxy = material_proxies[hit_user_id];
    const uint proxy_flags = uint(proxy.ior_closure_type.w);
    if ((proxy_flags & HWRT_PROXY_FLAG_THIN_GLASS) == 0u) {
      return vec3(0.0);
    }
    current_tmin = shadow_ray_after_hit(hit_distance);
    if (current_tmin >= t_max) {
      return vec3(1.0);
    }
  }
  return vec3(0.0);
}
vec3 hardware_shadow_apply_color_transmission(vec3 tint, float color_intensity)
{
  const float luma = dot(tint, vec3(0.2126, 0.7152, 0.0722));
  return mix(vec3(luma), tint, clamp(color_intensity, 0.0, 1.0));
}
/* Nuru: Snell-bent caustic trace. Returns ONLY the caustic contribution (tinted throughput
 * along the refracted path, modulated by a tight alignment cone against the light's
 * direction at the exit, scaled by Photons intensity). Returns vec3(0) if the ray never
 * actually bent (no refractive surface hit) so it contributes nothing to non-glass paths. */
vec3 transparent_shadow_caustic_only(accelerationStructureEXT scene,
                                     vec3 origin,
                                     vec3 dir,
                                     float t_min,
                                     float t_max,
                                     bool is_directional,
                                     vec3 light_pos_or_dir,
                                     float photons_intensity)
{
  if (g_ray_budget-- <= 0) {
    return vec3(1.0);
  }
  const int max_transparent_bounces = 8;
  vec3 throughput = vec3(1.0);
  float current_tmin = t_min;
  float current_tmax = t_max;
  bool ray_was_bent = false;
  for (int b = 0; b < max_transparent_bounces; b++) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, scene, gl_RayFlagsOpaqueEXT, HWRT_SHADOW_CASTER_MASK, origin, current_tmin, dir, current_tmax);
    int proceed_guard_rq = 4096;
    while (rayQueryProceedEXT(rq) && (proceed_guard_rq-- > 0)) {
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      if (!ray_was_bent) {
        return vec3(0.0);
      }
      const vec3 to_light = is_directional ? light_pos_or_dir
                                           : normalize(light_pos_or_dir - origin);
      const float align = clamp(dot(dir, to_light), 0.0, 1.0);
      /* Nuru: smooth cone falloff. `pow(align, 128)` was too binary -> every receiver pixel
       * either fired at full brightness or got nothing, producing speckled fireflies. The
       * smoothstep gives partial credit across a ~10 degree band so adjacent pixels'
       * contributions vary smoothly. Caustic outline is wider but visibly less noisy. */
      const float caustic_peak = photons_intensity *
                                 smoothstep(0.985, 0.999, align);
      return throughput * caustic_peak;
    }
    const float hit_distance = rayQueryGetIntersectionTEXT(rq, true);
    const uint user_id = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true));
    const uint hit_primitive_id = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true));
    const vec2 hit_barycentric = rayQueryGetIntersectionBarycentricsEXT(rq, true);
    const HardwareMaterialProxy proxy = material_proxies[user_id];
    const uint proxy_flags = uint(proxy.ior_closure_type.w);
    if ((proxy_flags & HWRT_PROXY_FLAG_THIN_GLASS) != 0u) {
      current_tmin = shadow_ray_after_hit(hit_distance);
      if (current_tmin >= current_tmax) {
        return ray_was_bent ? throughput : vec3(0.0);
      }
      continue;
    }
    const uint closure_type = uint(proxy.ior_closure_type.z);
    const float alpha = proxy.packed_thickness.y;
    const float refraction_roughness = proxy.transmission_color_roughness.w;
    /* Nuru: caustic-bendable only for low-roughness REFRACTION (clear glass / refractive
     * BSDF). Reflection / metal is intentionally NOT handled here: the per-pixel bent-shadow
     * approach is geometrically sparse for mirrors and produces noisy fireflies that don't
     * converge cleanly. Metal caustics are best done as a separate forward photon-mapping
     * stage and that is left for a future change; for now metal is opaque in the caustic
     * trace (same as DIAMOND 19 behavior: metal hard-shadows correctly in `tint_only`). */
    const float caustic_roughness_threshold = 0.15;
    const bool is_caustic_refraction = (closure_type == HWRT_CLOSURE_REFRACTION) &&
                                       (refraction_roughness < caustic_roughness_threshold);
    const bool is_alpha_blend = ((proxy_flags & HWRT_PROXY_FLAG_ALPHA_BLEND_TRANSPARENT) != 0u);
    if (is_caustic_refraction) {
      throughput *= proxy.transmission_color_roughness.rgb;
    }
    else if (is_alpha_blend) {
      throughput *= vec3(clamp(1.0 - alpha, 0.0, 1.0));
    }
    else {
      /* Metal (any reflection closure), rough glass, diffuse, or any other surface
       * terminates the bent caustic ray. The tinted shadow path is independent. */
      return vec3(0.0);
    }
    const float max_through = max(throughput.r, max(throughput.g, throughput.b));
    if (max_through < 1.0e-3) {
      return vec3(0.0);
    }
    if (is_caustic_refraction) {
      /* Snell refraction via smooth normal. `eta = n_from / n_to`. */
      const TriangleNormalRange normal_range = triangle_normal_ranges[user_id];
      const uint primitive_offset = normal_range.offset + hit_primitive_id;
      const vec3 flat_N = triangle_normals[primitive_offset].xyz;
      const uint smooth_offset = primitive_offset * 3u;
      const vec3 bary = barycentric_expand(hit_barycentric);
      vec3 smooth_N_raw =
          triangle_smooth_normals[smooth_offset + 0u].xyz * bary.x +
          triangle_smooth_normals[smooth_offset + 1u].xyz * bary.y +
          triangle_smooth_normals[smooth_offset + 2u].xyz * bary.z;
      const float smooth_len_sq = dot(smooth_N_raw, smooth_N_raw);
      const vec3 N_smooth = (smooth_len_sq > 1.0e-10) ? (smooth_N_raw * inversesqrt(smooth_len_sq))
                                                      : flat_N;
      const float cos_i_signed = dot(dir, N_smooth);
      const bool entering = (cos_i_signed < 0.0);
      const vec3 N_oriented = entering ? N_smooth : -N_smooth;
      const float cos_i = -dot(dir, N_oriented);
      const float ior = max(proxy.ior_closure_type.y, 1.0);
      const float eta = entering ? (1.0 / ior) : ior;
      const float sin2_t = eta * eta * (1.0 - cos_i * cos_i);
      if (sin2_t >= 1.0) {
        /* Total internal reflection - no caustic path through this hit. */
        return vec3(0.0);
      }
      const float cos_t = sqrt(1.0 - sin2_t);
      const vec3 refracted = normalize(eta * dir + (eta * cos_i - cos_t) * N_oriented);
      const vec3 hit_P = origin + dir * hit_distance;
      origin = hit_P;
      dir = refracted;
      current_tmin = 1.0e-3;
      current_tmax = is_directional ? 100000.0
                                    : max(length(light_pos_or_dir - origin), 1.0e-3);
      ray_was_bent = true;
    }
    else {
      current_tmin = shadow_ray_after_hit(hit_distance);
      if (current_tmin >= current_tmax) {
        if (!ray_was_bent) {
          return vec3(0.0);
        }
        const vec3 to_light = is_directional ? light_pos_or_dir
                                             : normalize(light_pos_or_dir - origin);
        const float align = clamp(dot(dir, to_light), 0.0, 1.0);
        const float caustic_peak = photons_intensity *
                                   smoothstep(0.985, 0.999, align);
        return throughput * caustic_peak;
      }
    }
  }
  return vec3(0.0);
}
/* Nuru: single shadow trace with opacity/transmission blend and Color Transmission tint.
 * transparency = 0 uses one any-hit opaque test. Otherwise one material-aware walk:
 * glass/alpha attenuates throughput, opaque surfaces block. With any hit along the ray the
 * opaque component is fully blocked, so mix(opaque, tinted, t) reduces to tinted * t. */
vec3 hardware_shadow_visibility(accelerationStructureEXT scene,
                                vec3 origin,
                                vec3 dir,
                                float t_min,
                                float t_max,
                                float transparency,
                                bool enable_caustics,
                                bool is_directional,
                                vec3 light_pos_or_dir,
                                float color_intensity,
                                float photons_intensity)
{
  if (g_ray_budget-- <= 0) {
    return vec3(1.0);
  }
  const float t = clamp(transparency, 0.0, 1.0);
  if (t <= 0.0) {
    return opaque_shadow_visibility(scene, origin, dir, t_min, t_max);
  }
  const int max_transparent_bounces = 8;
  vec3 throughput = vec3(1.0);
  float current_tmin = t_min;
  bool any_hit = false;
  const float vis_scale = min(t, 1.0);
  for (int b = 0; b < max_transparent_bounces; b++) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, scene, gl_RayFlagsOpaqueEXT, HWRT_SHADOW_CASTER_MASK, origin, current_tmin, dir, t_max);
    int proceed_guard_rq = 4096;
    while (rayQueryProceedEXT(rq) && (proceed_guard_rq-- > 0)) {
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      if (!any_hit) {
        return vec3(1.0);
      }
      const vec3 tinted = hardware_shadow_apply_color_transmission(throughput, color_intensity);
      vec3 visibility = tinted * vis_scale;
      if (enable_caustics && vis_scale > 0.0) {
        const vec3 caustic = transparent_shadow_caustic_only(
            scene, origin, dir, t_min, t_max,
            is_directional, light_pos_or_dir, photons_intensity);
        const float unoccluded = clamp(max(tinted.r, max(tinted.g, tinted.b)), 0.0, 1.0);
        visibility += caustic * clamp(1.0 - unoccluded, 0.0, 1.0) * vis_scale;
      }
      return visibility;
    }
    const float hit_distance = rayQueryGetIntersectionTEXT(rq, true);
    const uint user_id = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true));
    const HardwareMaterialProxy proxy = material_proxies[user_id];
    const uint proxy_flags = uint(proxy.ior_closure_type.w);
    if ((proxy_flags & HWRT_PROXY_FLAG_THIN_GLASS) != 0u) {
      /* Nuru: thin glass passes shadows without attenuation (matching the transparency=0 opaque
       * walk). It must not flag `any_hit`, otherwise a pure thin-glass path gets multiplied by
       * `vis_scale` and the shadow jumps from fully lit (transparency 0) to nearly black at
       * transparency 0.001. */
      current_tmin = shadow_ray_after_hit(hit_distance);
      if (current_tmin >= t_max) {
        return any_hit ? hardware_shadow_apply_color_transmission(throughput, color_intensity) *
                             vis_scale :
                         vec3(1.0);
      }
      continue;
    }
    any_hit = true;
    const uint closure_type = uint(proxy.ior_closure_type.z);
    const float alpha = proxy.packed_thickness.y;
    const bool is_refraction = (closure_type == HWRT_CLOSURE_REFRACTION);
    const bool is_alpha_blend = ((proxy_flags & HWRT_PROXY_FLAG_ALPHA_BLEND_TRANSPARENT) != 0u);
    if (is_refraction) {
      throughput *= proxy.transmission_color_roughness.rgb;
    }
    else if (is_alpha_blend) {
      throughput *= vec3(clamp(1.0 - alpha, 0.0, 1.0));
    }
    else {
      return vec3(0.0);
    }
    const float max_through = max(throughput.r, max(throughput.g, throughput.b));
    if (max_through < 1.0e-3) {
      return vec3(0.0);
    }
    current_tmin = shadow_ray_after_hit(hit_distance);
    if (current_tmin >= t_max) {
      const vec3 tinted = hardware_shadow_apply_color_transmission(throughput, color_intensity);
      vec3 visibility = tinted * vis_scale;
      if (enable_caustics && vis_scale > 0.0) {
        const vec3 caustic = transparent_shadow_caustic_only(
            scene, origin, dir, t_min, t_max,
            is_directional, light_pos_or_dir, photons_intensity);
        const float unoccluded = clamp(max(tinted.r, max(tinted.g, tinted.b)), 0.0, 1.0);
        visibility += caustic * clamp(1.0 - unoccluded, 0.0, 1.0) * vis_scale;
      }
      return visibility;
    }
  }
  return vec3(0.0);
}
#include "vk_nuru_shadow_visibility_lib.glsl"

void main()
{
  const uvec2 tile_coord = unpackUvec2x16(tiles_coord_buf[gl_WorkGroupID.x]);
  const uvec2 tid = gl_LocalInvocationID.xy + tile_coord * 8u;
  if (tid.x >= uint(textureSize(hit_world_position_img, 0).x) ||
      tid.y >= uint(textureSize(hit_world_position_img, 0).y)) {
    return;
  }
  const vec3 P = texelFetch(hit_world_position_img, ivec2(tid), 0).xyz;
  vec3 N = texelFetch(hit_normal_img, ivec2(tid), 0).xyz;
  if (any(isnan(P)) || any(isinf(P)) || any(isnan(N)) || any(isinf(N)) || dot(N, N) < 1.0e-10) {
    return;
  }
  N = normalize(N);
  const vec3 shadow_N = hit_shadow_receiver_normal(tid, N, hit_identity_img);
  vec3 center = uniforms.light_position_radius.xyz + uniforms.shadow_offset_scale.xyz;
  vec3 L = center - P;
  const float light_distance = length(L);
  if (!(light_distance > 1.0e-5)) {
    imageStore(shadow_visibility_img, ivec3(ivec2(tid), int(uint(uniforms.resolution_layer_type.z))), vec4(1.0));
    return;
  }
  L /= light_distance;
  const float normal_bias = max(4.0e-3, uniforms.normal_bias_pad.x);
  const float ray_tmin = max(5.0e-4, normal_bias * 0.25);
  const uvec4 receiver_id = texelFetch(hit_identity_img, ivec2(tid), 0);
  const TerminatorReceiver receiver = terminator_receiver(P, N, receiver_id.x, receiver_id.y);
  const float precision_bias = max(max(max(abs(P.x), abs(P.y)), abs(P.z)) * 1.25e-6, 1.0e-7);
  const bool area_soft = is_area_light(uint(uniforms.resolution_layer_type.w)) && (max(uniforms.light_x_axis_size_x.w, uniforms.light_y_axis_size_y.w) * uniforms.shadow_offset_scale.w > 1.0e-6);
  const bool local_soft = (!is_area_light(uint(uniforms.resolution_layer_type.w))) && (uniforms.light_position_radius.w > 1.0e-6);
  const int sample_count = (area_soft || local_soft) ? max(int(uniforms.normal_bias_pad.y), 1) : 1;
  const bool enable_caustics = (uniforms.normal_bias_pad.z > 0.5);
  const float color_intensity = clamp(uniforms.normal_bias_pad.w, 0.0, 1.0);
  const float photons_intensity = max(uniforms.caustic_params.x, 0.0);
  const float transparent_shadows = uniforms.caustic_params.y;
  vec4 visibility = vec4(0.0f);
  const bool detailed = !enable_caustics || shadow_needs_hit_details();
  for (int sample_index = 0; sample_index < sample_count; sample_index++) {
    const vec3 target = sample_local_shadow_target(tid, sample_index, P);
    vec3 sample_L = target - P;
    const float sample_distance = length(sample_L);
    if (!(sample_distance > 1.0e-5)) {
      visibility += vec4(1.0, 1.0, 1.0, 0.0);
      continue;
    }
    sample_L /= sample_distance;
    float ray_tmax = max(ray_tmin, sample_distance);
    const vec3 unshifted_origin = P + shadow_N * normal_bias;
    const vec3 offset = terminator_shadow_offset(receiver, unshifted_origin, sample_L, precision_bias);
    const vec3 origin = unshifted_origin + offset;
    if (dot(offset, offset) > 0.0) {
      sample_L = target - origin;
      ray_tmax = max(ray_tmin, length(sample_L));
      sample_L = normalize(sample_L);
    }
    if (detailed) {
      visibility += hardware_shadow_detailed_visibility(scene, origin, sample_L, ray_tmin,
                                                         ray_tmax, transparent_shadows,
                                                         color_intensity,
                                                         SHADOW_UNKNOWN_RECEIVER_ID);
    }
    else {
      visibility.rgb += hardware_shadow_visibility(scene, origin, sample_L, ray_tmin, ray_tmax, transparent_shadows, enable_caustics, false, target, color_intensity, photons_intensity);
    }
  }
  visibility /= float(sample_count);
  imageStore(shadow_visibility_img, ivec3(ivec2(tid), int(uint(uniforms.resolution_layer_type.z))), visibility);
}
