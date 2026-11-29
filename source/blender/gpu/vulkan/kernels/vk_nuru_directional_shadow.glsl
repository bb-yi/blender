#version 460
#extension GL_EXT_ray_query : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_control_flow_attributes : enable

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

const uint HWRT_CLOSURE_REFRACTION = 12u;
const uint HWRT_PROXY_FLAG_ALPHA_BLEND_TRANSPARENT = 1u << 2u;
const uint HWRT_PROXY_FLAG_THIN_GLASS = 1u << 7u;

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
  ivec4 resolution_layer;
  vec4 light_direction_bias;
  vec4 shadow_params;
  ivec4 world_sun_slot_pad;
  vec4 sampling_rand;
  uvec4 shadow_options;
#ifdef NURU_SHADOW_TINT
  ivec4 tint_rect;
  ivec4 tint_params;
#endif
} uniforms;

layout(binding = 1) uniform accelerationStructureEXT scene;
layout(scalar, binding = 2) readonly buffer B2 { float world_sunlight_direction[]; };
layout(scalar, binding = 3) readonly buffer B3 { HardwareMaterialProxy material_proxies[]; };
layout(scalar, binding = 4) readonly buffer B4 { vec4 triangle_normals[]; };
layout(scalar, binding = 5) readonly buffer B5 { vec4 triangle_smooth_normals[]; };
layout(scalar, binding = 6) readonly buffer B6 { TriangleNormalRange triangle_normal_ranges[]; };

layout(binding = 16) uniform sampler2D depth_tx;
layout(binding = 17) uniform usampler2DArray gbuf_header_tx;
layout(binding = 18) uniform sampler2DArray gbuf_normal_tx;
layout(binding = 19) uniform sampler2D prepass_normal_tx;
layout(binding = 20) uniform usampler2D receiver_id_tx;
layout(binding = 43) uniform writeonly image2DArray shadow_visibility_img;
layout(binding = 44) uniform writeonly image2DArray shadow_overlap_img;

#include "vk_nuru_shadow_terminator_lib.glsl"

vec3 barycentric_expand(vec2 barycentric)
{
  return vec3(max(0.0f, 1.0f - barycentric.x - barycentric.y), barycentric.x, barycentric.y);
}

vec3 point_screen_to_world(vec2 uv, float depth, mat4 wininv, mat4 viewinv)
{
  vec3 ssP = vec3(uv, depth);
  vec3 ndc = ssP * 2.0f - 1.0f;
  vec4 viewP = wininv * vec4(ndc, 1.0f);
  vec3 vP = viewP.xyz / viewP.w;
  return (viewinv * vec4(vP, 1.0f)).xyz;
}

vec3 point_screen_to_world(ivec2 texel, float depth)
{
  const vec2 uv = (vec2(texel) + 0.5f) / vec2(uniforms.resolution_layer.xy);
  return point_screen_to_world(uv, depth, uniforms.wininv, uniforms.viewinv);
}

bool depth_is_valid(float depth)
{
  return depth > 0.0f && depth < 1.0f;
}

float receiver_depth(ivec2 texel, vec2 uv)
{
  if ((uniforms.shadow_options.z & 4u) != 0u) {
    uint surface = texelFetch(receiver_id_tx, texel, 0).y;
    if (surface != 0u) {
      return uintBitsToFloat(surface);
    }
  }
  return textureLod(depth_tx, uv, 0.0).r;
}

float sample_depth_clamped(ivec2 texel, sampler2D depth_tx)
{
  const ivec2 clamped = clamp(texel, ivec2(0), ivec2(uniforms.resolution_layer.xy) - ivec2(1));
  const vec2 uv = (vec2(clamped) + 0.5f) / vec2(uniforms.resolution_layer.xy);
  return 1.0 - receiver_depth(clamped, uv);
}

vec3 normal_unpack(vec2 N_packed)
{
  N_packed = N_packed * 2.0f - 1.0f;
  vec3 N = vec3(N_packed.x, N_packed.y, 1.0f - abs(N_packed.x) - abs(N_packed.y));
  const float t = clamp(-N.z, 0.0f, 1.0f);
  N.x += (N.x >= 0.0f) ? -t : t;
  N.y += (N.y >= 0.0f) ? -t : t;
  return normalize(N);
}

vec3 geometry_normal_unpack(uint data, vec3 N)
{
  if ((data & (63u << 20u)) == 0u) {
    return N;
  }
  vec3 Ng = vec3((uvec3(data) >> (uvec3(0u, 1u, 2u) + 20u)) & 1u) -
            vec3((uvec3(data) >> (uvec3(3u, 4u, 5u) + 20u)) & 1u);
  return normalize(Ng);
}

bool load_gbuffer_receiver_normal(ivec2 texel,
                                  usampler2DArray gbuf_header_tx,
                                  sampler2DArray gbuf_normal_tx,
                                  inout vec3 r_N)
{
  const uint header = texelFetch(gbuf_header_tx, ivec3(texel, 0), 0).x;
  if (header == 0u) {
    return false;
  }
  const vec2 packed_N = texelFetch(gbuf_normal_tx, ivec3(texel, 0), 0).xy;
  const vec3 surface_N = normal_unpack(packed_N);
  r_N = geometry_normal_unpack(header, surface_N);
  return !any(isnan(r_N)) && !any(isinf(r_N)) && (dot(r_N, r_N) > 1.0e-10f);
}

vec3 estimate_world_normal(ivec2 texel, float depth, sampler2D depth_tx)
{
  const vec3 P = point_screen_to_world(texel, depth);
  const float depth_px = sample_depth_clamped(texel + ivec2(1, 0), depth_tx);
  const float depth_nx = sample_depth_clamped(texel + ivec2(-1, 0), depth_tx);
  const float depth_py = sample_depth_clamped(texel + ivec2(0, 1), depth_tx);
  const float depth_ny = sample_depth_clamped(texel + ivec2(0, -1), depth_tx);
  vec3 dPdx = vec3(0.0f);
  vec3 dPdy = vec3(0.0f);
  if (depth_is_valid(depth_px) && depth_is_valid(depth_nx)) {
    const bool use_pos = abs(depth_px - depth) < abs(depth_nx - depth);
    const vec3 Pn = point_screen_to_world(texel + (use_pos ? ivec2(1, 0) : ivec2(-1, 0)), use_pos ? depth_px : depth_nx);
    dPdx = use_pos ? (Pn - P) : (P - Pn);
  }
  else if (depth_is_valid(depth_px)) {
    dPdx = point_screen_to_world(texel + ivec2(1, 0), depth_px) - P;
  }
  else if (depth_is_valid(depth_nx)) {
    dPdx = P - point_screen_to_world(texel + ivec2(-1, 0), depth_nx);
  }
  if (depth_is_valid(depth_py) && depth_is_valid(depth_ny)) {
    const bool use_pos = abs(depth_py - depth) < abs(depth_ny - depth);
    const vec3 Pn = point_screen_to_world(texel + (use_pos ? ivec2(0, 1) : ivec2(0, -1)), use_pos ? depth_py : depth_ny);
    dPdy = use_pos ? (Pn - P) : (P - Pn);
  }
  else if (depth_is_valid(depth_py)) {
    dPdy = point_screen_to_world(texel + ivec2(0, 1), depth_py) - P;
  }
  else if (depth_is_valid(depth_ny)) {
    dPdy = P - point_screen_to_world(texel + ivec2(0, -1), depth_ny);
  }
  if (dot(dPdx, dPdx) <= 1.0e-16f || dot(dPdy, dPdy) <= 1.0e-16f) {
    return vec3(0.0f);
  }
  vec3 N = cross(dPdx, dPdy);
  const float len_sq = dot(N, N);
  if (!(len_sq > 1.0e-16f)) {
    return vec3(0.0f);
  }
  N *= inversesqrt(len_sq);
  if (dot(N, uniforms.light_direction_bias.xyz) < 0.0f) {
    N = -N;
  }
  return N;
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

vec3 directional_shadow_light_direction()
{
  if (uniforms.world_sun_slot_pad.x >= 0) {
    const int offset = uniforms.world_sun_slot_pad.x;
    vec3 direction = vec3(world_sunlight_direction[offset], world_sunlight_direction[offset + 1],
                          world_sunlight_direction[offset + 2]);
    if (dot(direction, direction) > 1.0e-10f)
    {
      return normalize(direction);
    }
  }
  return uniforms.light_direction_bias.xyz;
}

vec3 sample_directional_shadow_direction(uvec2 pixel, int sample_index)
{
  return hwrt_shadow_sun_direction(directional_shadow_light_direction(), uniforms.shadow_params.x,
                                   hwrt_shadow_random(pixel, sample_index, uniforms.resolution_layer.z,
                                                      uniforms.sampling_rand),
                                   sample_index, max(int(uniforms.shadow_params.y), 1));
}

#ifdef NURU_SOFT_TERMINATOR
/* The directional sampler is uniform on a disk projected onto the unit sphere.
 * Its CDF along either diameter equals the normalized area of a circular segment. */
float sun_disk_cdf(float x)
{
  return 0.5 + (asin(x) + x * sqrt(max(1.0 - x * x, 0.0))) * (1.0 / 3.14159265359);
}

float sun_disk_cut(float cosine, float disk_radius)
{
  return clamp(-cosine / max(1e-7, disk_radius * sqrt(max(1.0 - cosine * cosine, 0.0))),
               -1.0,
               1.0);
}

vec3 sample_sun_above_receiver(vec3 center, vec3 N, float disk_radius, float cut, vec3 sampled)
{
  const vec3 axis_x = normalize(N - center * dot(center, N));
  const vec3 axis_y = cross(center, axis_x);
  /* Recover the two uniform quantiles of the original disk sample, then use them
   * on the clipped disk. This retains the original sampler and ray budget. */
  const vec3 disk = (sampled / dot(sampled, center) - center) / disk_radius;
  const float original_x = clamp(dot(disk, axis_x), -1.0, 1.0);
  const float original_chord = sqrt(max(1e-8, 1.0 - original_x * original_x));
  const float chord_fraction = clamp(dot(disk, axis_y) / original_chord, -1.0, 1.0);
  float lo = cut, hi = 1.0;
  const float cdf = mix(sun_disk_cdf(cut), 1.0, sun_disk_cdf(original_x));
  for (int i = 0; i < 7; i++) {
    const float mid = (lo + hi) * 0.5;
    if (sun_disk_cdf(mid) < cdf) {
      lo = mid;
    }
    else {
      hi = mid;
    }
  }
  const float x = (lo + hi) * 0.5;
  const float y = chord_fraction * sqrt(max(1.0 - x * x, 0.0));
  return normalize(center + disk_radius * (axis_x * x + axis_y * y));
}
#endif

/* Nuru: classic opaque HWRT shadow. Thin Glass is pass-through; any other triangle blocks. */
/* Per-thread ray budget guarding against an NVIDIA shader-compiler miscompile (595.71,
 * RTX 5090) that spins ray-query loops until the GPU channel dies (Xid 109). Far above any
 * legitimate workload; exhausted threads treat further rays as unoccluded. See
 * vk_nuru_trace_override.glsl for the validation history. */
int g_ray_budget = 65536;

vec3 opaque_shadow_visibility(accelerationStructureEXT scene_as,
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
    rayQueryInitializeEXT(rq, scene_as, gl_RayFlagsOpaqueEXT, HWRT_SHADOW_CASTER_MASK, origin, current_tmin, dir, t_max);
    int proceed_guard_rq = 4096;
    while (rayQueryProceedEXT(rq) && (proceed_guard_rq-- > 0)) {
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      return vec3(1.0f);
    }
    const HardwareMaterialProxy proxy =
        material_proxies[uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true))];
    const uint proxy_flags = uint(proxy.ior_closure_type.w);
    if ((proxy_flags & HWRT_PROXY_FLAG_THIN_GLASS) == 0u) {
      return vec3(0.0f);
    }
    current_tmin = shadow_ray_after_hit(rayQueryGetIntersectionTEXT(rq, true));
    if (current_tmin >= t_max) {
      return vec3(1.0f);
    }
  }
  return vec3(0.0f);
}

vec3 hardware_shadow_apply_color_transmission(vec3 tint, float color_intensity)
{
  const float luma = dot(tint, vec3(0.2126f, 0.7152f, 0.0722f));
  return mix(vec3(luma), tint, clamp(color_intensity, 0.0f, 1.0f));
}

/* Nuru: Snell-bent caustic trace. Returns ONLY the caustic contribution (tinted throughput
 * along the refracted path, modulated by a tight alignment cone against the light's
 * direction at the exit, scaled by Photons intensity). Returns vec3(0) if the ray never
 * actually bent (no refractive surface hit) so it contributes nothing to non-glass paths. */
vec3 transparent_shadow_caustic_only(accelerationStructureEXT scene_as,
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
  vec3 throughput = vec3(1.0f);
  float current_tmin = t_min;
  float current_tmax = t_max;
  bool ray_was_bent = false;
  for (int b = 0; b < max_transparent_bounces; b++) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, scene_as, gl_RayFlagsOpaqueEXT, HWRT_SHADOW_CASTER_MASK, origin, current_tmin, dir, current_tmax);
    int proceed_guard_rq = 4096;
    while (rayQueryProceedEXT(rq) && (proceed_guard_rq-- > 0)) {
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      if (!ray_was_bent) {
        return vec3(0.0f);
      }
      const vec3 to_light = is_directional ? light_pos_or_dir
                                           : normalize(light_pos_or_dir - origin);
      const float align = clamp(dot(dir, to_light), 0.0f, 1.0f);
      /* Nuru: smooth cone falloff. `pow(align, 128)` was too binary -> every receiver pixel
       * either fired at full brightness or got nothing, producing speckled fireflies. The
       * smoothstep gives partial credit across a ~10 degree band so adjacent pixels'
       * contributions vary smoothly. Caustic outline is wider but visibly less noisy. */
      const float caustic_peak = photons_intensity *
                                 smoothstep(0.985f, 0.999f, align);
      return throughput * caustic_peak;
    }
    const float hit_distance = rayQueryGetIntersectionTEXT(rq, true);
    const uint hit_primitive_id = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true));
    const vec2 hit_barycentric = rayQueryGetIntersectionBarycentricsEXT(rq, true);
    const uint user_id = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true));
    const HardwareMaterialProxy proxy = material_proxies[user_id];
    const uint proxy_flags = uint(proxy.ior_closure_type.w);
    if ((proxy_flags & HWRT_PROXY_FLAG_THIN_GLASS) != 0u) {
      current_tmin = shadow_ray_after_hit(hit_distance);
      if (current_tmin >= current_tmax) {
        return ray_was_bent ? throughput : vec3(0.0f);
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
    const float caustic_roughness_threshold = 0.15f;
    const bool is_caustic_refraction = (closure_type == HWRT_CLOSURE_REFRACTION) &&
                                       (refraction_roughness < caustic_roughness_threshold);
    const bool is_alpha_blend = ((proxy_flags & HWRT_PROXY_FLAG_ALPHA_BLEND_TRANSPARENT) != 0u);
    if (is_caustic_refraction) {
      throughput *= proxy.transmission_color_roughness.rgb;
    }
    else if (is_alpha_blend) {
      throughput *= vec3(clamp(1.0f - alpha, 0.0f, 1.0f));
    }
    else {
      /* Metal (any reflection closure), rough glass, diffuse, or any other surface
       * terminates the bent caustic ray. The tinted shadow path is independent. */
      return vec3(0.0f);
    }
    const float max_through = max(throughput.r, max(throughput.g, throughput.b));
    if (max_through < 1.0e-3f) {
      return vec3(0.0f);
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
      const vec3 N_smooth = (smooth_len_sq > 1.0e-10f) ? (smooth_N_raw * inversesqrt(smooth_len_sq))
                                                        : flat_N;
      const float cos_i_signed = dot(dir, N_smooth);
      const bool entering = (cos_i_signed < 0.0f);
      const vec3 N_oriented = entering ? N_smooth : -N_smooth;
      const float cos_i = -dot(dir, N_oriented);
      const float ior = max(proxy.ior_closure_type.y, 1.0f);
      const float eta = entering ? (1.0f / ior) : ior;
      const float sin2_t = eta * eta * (1.0f - cos_i * cos_i);
      if (sin2_t >= 1.0f) {
        /* Total internal reflection - no caustic path through this hit. */
        return vec3(0.0f);
      }
      const float cos_t = sqrt(1.0f - sin2_t);
      const vec3 refracted = normalize(eta * dir + (eta * cos_i - cos_t) * N_oriented);
      const vec3 hit_P = origin + dir * hit_distance;
      origin = hit_P;
      dir = refracted;
      current_tmin = 1.0e-3f;
      current_tmax = is_directional ? 100000.0f
                                    : max(length(light_pos_or_dir - origin), 1.0e-3f);
      ray_was_bent = true;
    }
    else {
      current_tmin = shadow_ray_after_hit(hit_distance);
      if (current_tmin >= current_tmax) {
        if (!ray_was_bent) {
          return vec3(0.0f);
        }
        const vec3 to_light = is_directional ? light_pos_or_dir
                                             : normalize(light_pos_or_dir - origin);
        const float align = clamp(dot(dir, to_light), 0.0f, 1.0f);
        const float caustic_peak = photons_intensity *
                                   smoothstep(0.985f, 0.999f, align);
        return throughput * caustic_peak;
      }
    }
  }
  return vec3(0.0f);
}

/* Nuru: single shadow trace with opacity/transmission blend and Color Transmission tint.
 * transparency = 0 uses one any-hit opaque test. Otherwise one material-aware walk:
 * glass/alpha attenuates throughput, opaque surfaces block. With any hit along the ray the
 * opaque component is fully blocked, so mix(opaque, tinted, t) reduces to tinted * t. */
vec3 hardware_shadow_visibility(accelerationStructureEXT scene_as,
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
  const float t = clamp(transparency, 0.0f, 1.0f);
  if (t <= 0.0f) {
    return opaque_shadow_visibility(scene_as, origin, dir, t_min, t_max);
  }
  const int max_transparent_bounces = 8;
  vec3 throughput = vec3(1.0f);
  float current_tmin = t_min;
  bool any_hit = false;
  const float vis_scale = min(t, 1.0f);
  for (int b = 0; b < max_transparent_bounces; b++) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, scene_as, gl_RayFlagsOpaqueEXT, HWRT_SHADOW_CASTER_MASK, origin, current_tmin, dir, t_max);
    int proceed_guard_rq = 4096;
    while (rayQueryProceedEXT(rq) && (proceed_guard_rq-- > 0)) {
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
      if (!any_hit) {
        return vec3(1.0f);
      }
      const vec3 tinted = hardware_shadow_apply_color_transmission(throughput, color_intensity);
      vec3 visibility = tinted * vis_scale;
      if (enable_caustics && vis_scale > 0.0f) {
        const vec3 caustic = transparent_shadow_caustic_only(
            scene_as, origin, dir, t_min, t_max,
            is_directional, light_pos_or_dir, photons_intensity);
        const float unoccluded = clamp(max(tinted.r, max(tinted.g, tinted.b)), 0.0f, 1.0f);
        visibility += caustic * clamp(1.0f - unoccluded, 0.0f, 1.0f) * vis_scale;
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
                         vec3(1.0f);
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
      throughput *= vec3(clamp(1.0f - alpha, 0.0f, 1.0f));
    }
    else {
      return vec3(0.0f);
    }
    const float max_through = max(throughput.r, max(throughput.g, throughput.b));
    if (max_through < 1.0e-3f) {
      return vec3(0.0f);
    }
    current_tmin = shadow_ray_after_hit(hit_distance);
    if (current_tmin >= t_max) {
      const vec3 tinted = hardware_shadow_apply_color_transmission(throughput, color_intensity);
      vec3 visibility = tinted * vis_scale;
      if (enable_caustics && vis_scale > 0.0f) {
        const vec3 caustic = transparent_shadow_caustic_only(
            scene_as, origin, dir, t_min, t_max,
            is_directional, light_pos_or_dir, photons_intensity);
        const float unoccluded = clamp(max(tinted.r, max(tinted.g, tinted.b)), 0.0f, 1.0f);
        visibility += caustic * clamp(1.0f - unoccluded, 0.0f, 1.0f) * vis_scale;
      }
      return visibility;
    }
  }
  return vec3(0.0f);
}

#include "vk_nuru_shadow_visibility_lib.glsl"

void main()
{
#ifdef NURU_SHADOW_TINT
  uvec2 tid;
  if (!shadow_tint_pixel_init(ivec2(gl_GlobalInvocationID.xy), tid)) {
    return;
  }
#else
  const uvec2 tid = gl_GlobalInvocationID.xy;
  if (tid.x >= uint(uniforms.resolution_layer.x) || tid.y >= uint(uniforms.resolution_layer.y)) {
    return;
  }
#endif
  const vec2 uv = (vec2(tid) + 0.5f) / vec2(uniforms.resolution_layer.xy);
  const float reverse_depth = receiver_depth(ivec2(tid), uv);
  const float depth = 1.0f - reverse_depth;
  const bool hit_receiver = uniforms.resolution_layer.w == 3;
  const vec3 hit_normal = hit_receiver ? texelFetch(prepass_normal_tx, ivec2(tid), 0).xyz : vec3(0.0f);
  if (hit_receiver ? !(dot(hit_normal, hit_normal) > 1.0e-10f) : !depth_is_valid(depth)) {
    imageStore(shadow_visibility_img,
               ivec3(ivec2(tid), int(uint(uniforms.resolution_layer.z))),
               vec4(1.0f));
    return;
  }
  const vec3 P = hit_receiver ? texelFetch(depth_tx, ivec2(tid), 0).xyz : point_screen_to_world(ivec2(tid), depth);
  const int receiver_source = uniforms.resolution_layer.w;
  vec3 N = vec3(0.0f);
  if (hit_receiver) {
    N = normalize(hit_normal);
  }
  else if (receiver_source != 0 ||
      !load_gbuffer_receiver_normal(ivec2(tid), gbuf_header_tx, gbuf_normal_tx, N)) {
    N = estimate_world_normal(ivec2(tid), depth, depth_tx);
  }
  if (dot(N, N) < 1.0e-10f) {
    N = uniforms.light_direction_bias.xyz;
  }
  const vec3 camera_position = uniforms.viewinv[3].xyz;
  const vec3 to_receiver = P - camera_position;
  const float receiver_distance = max(length(to_receiver), 1.0e-6f);
  const bool is_orthographic = uniforms.wininv[2].w == 0.0f;
  const vec3 toward_camera = is_orthographic ?
                                 normalize(uniforms.viewinv[2].xyz) :
                                 -to_receiver / receiver_distance;
  N = hit_receiver || dot(N, toward_camera) >= 0.0f ? N : -N;
  const float position_scale = max(max(abs(P.x), abs(P.y)), abs(P.z));
  /* Keep the launch on the visible side at every scene scale. A fixed 5mm offset and
   * distance cutoff can cross an entire small wall or skip its neighboring face. */
  const float normal_bias = max(max(position_scale, receiver_distance) * 1.25e-6f, 1.0e-7f);
  const float ray_tmin = 0.0f;
  const vec3 P_corrected = hit_receiver ? P : point_screen_to_world(
      ivec2(tid), shadow_receiver_front_depth(reverse_depth, is_orthographic));
  const vec3 unshifted_origin = P_corrected + N * normal_bias;
  const float max_cutoff = uintBitsToFloat(uint(uniforms.world_sun_slot_pad.z));
  const vec3 smooth_N = hit_receiver ? N : receiver_source == 0 ?
      normal_unpack(texelFetch(gbuf_normal_tx, ivec3(tid, 0), 0).xy) :
      prepass_shadow_smooth_normal(prepass_normal_tx, ivec2(tid), receiver_source, N);
  TerminatorReceiver receiver = terminator_none();
  /* Include an angular margin for the G-buffer geometric-normal quantization. */
  if (hit_receiver) {
    uvec4 identity = texelFetch(receiver_id_tx, ivec2(tid), 0);
    receiver = terminator_receiver(P, N, identity.x, identity.y);
  }
  else if (max_cutoff > 0.0 &&
      min(dot(N, uniforms.light_direction_bias.xyz),
          dot(smooth_N, uniforms.light_direction_bias.xyz)) <
          max_cutoff + 0.25 + 2.0 * sin(0.5 * uniforms.shadow_params.x)) {
    const float recovery_distance = max(normal_bias * 16.0, length(P_corrected - P) * 2.0);
    receiver = terminator_raster_receiver(P, toward_camera, recovery_distance);
  }
  const int sample_count = (uniforms.shadow_params.x > 1.0e-6f) ? max(int(uniforms.shadow_params.y), 1) : 1;
  const bool enable_caustics = (uniforms.world_sun_slot_pad.y != 0);
  const float color_intensity = clamp(uniforms.shadow_params.z, 0.0f, 1.0f);
  const float photons_intensity = max(uniforms.shadow_params.w, 0.0f);
  const float transparent_shadows = uintBitsToFloat(uint(uniforms.world_sun_slot_pad.w));
  vec4 visibility = vec4(0.0f);
  const bool detailed = !enable_caustics || shadow_needs_hit_details();
  const uint packed_receiver = (uniforms.shadow_options.z & 3u) != 0u ?
                                   texelFetch(receiver_id_tx, ivec2(tid), 0).r :
                                   SHADOW_UNKNOWN_RECEIVER_ID;
  const uint receiver_id = packed_receiver == SHADOW_UNKNOWN_RECEIVER_ID ?
                               packed_receiver : packed_receiver & ~SHADOW_CAST_OVERLAP_BIT;
  const bool include_overlap = (uniforms.shadow_options.z & 2u) != 0u &&
                               receiver_id != SHADOW_UNKNOWN_RECEIVER_ID &&
                               (hit_receiver || (packed_receiver & SHADOW_CAST_OVERLAP_BIT) != 0u);
  /* Packed Forward records retain their original raster sample coordinates. */
  uvec2 sample_pixel = tid;
  if (hit_receiver) {
    uvec4 identity = texelFetch(receiver_id_tx, ivec2(tid), 0);
    if (identity.y == 0xffffffffu) {
      sample_pixel = identity.zw;
    }
  }
  float overlap = 0.0f;
#ifdef NURU_SOFT_TERMINATOR
  const vec3 sun_center = directional_shadow_light_direction();
  const float sun_radius = tan(uniforms.shadow_params.x);
  const bool smooth_receiver = receiver.cutoff > 0.0 && dot(receiver.Ns, receiver.Ng) > 0.8;
  const float hemisphere_cut = smooth_receiver ?
                                   sun_disk_cut(dot(sun_center, receiver.Ng), sun_radius) : -1.0;
  /* There is no valid conditional distribution when the entire disk is below the facet.
   * Keep the geometric result in that case. All remapped directions remain in the emitter. */
  const bool conditional_sun = smooth_receiver && hemisphere_cut < 0.9999;
  const float facet_coverage = conditional_sun ? 1.0 - sun_disk_cdf(hemisphere_cut) : 1.0;
  const float smooth_coverage = conditional_sun ?
      1.0 - sun_disk_cdf(sun_disk_cut(dot(sun_center, receiver.Ns), sun_radius)) : 1.0;
  /* Fade only the last sliver of the disk. A nearly tangent slice has too little
   * directional support, but a broader fade would expose the facet boundary again. */
  const float receiver_coverage = mix(
      facet_coverage, smooth_coverage, smoothstep(0.0, 0.007, facet_coverage));
#endif
  for (int sample_index = 0; sample_index < sample_count; sample_index++) {
#ifdef NURU_SOFT_TERMINATOR
    vec3 sample_dir = sample_directional_shadow_direction(sample_pixel, sample_index);
    if (conditional_sun && hemisphere_cut > -1.0 && receiver_coverage > 0.0) {
      sample_dir = sample_sun_above_receiver(
          sun_center, receiver.Ng, sun_radius, hemisphere_cut, sample_dir);
    }
#else
    const vec3 sample_dir = sample_directional_shadow_direction(sample_pixel, sample_index);
#endif
    const vec3 offset = terminator_shadow_offset(receiver, unshifted_origin, sample_dir, normal_bias);
    const vec3 origin = unshifted_origin + offset;
#ifdef NURU_SHADOW_TINT
    shadow_tint_ray_init(sample_index, sample_count);
#endif
    if (detailed) {
      visibility += hardware_shadow_detailed_visibility(scene, origin, sample_dir, ray_tmin,
                                                         100000.0f, transparent_shadows,
                                                         color_intensity, receiver_id,
                                                         include_overlap, overlap);
    }
    else {
      visibility.rgb += hardware_shadow_visibility(scene, origin, sample_dir, ray_tmin, 100000.0f, transparent_shadows, enable_caustics, true, sample_dir, color_intensity, photons_intensity);
    }
  }
  visibility /= float(sample_count);
#ifdef NURU_SOFT_TERMINATOR
  /* Apply the smooth-normal coverage to the conditional blocker visibility. The
   * complementary part of the disk contributes only to self shadow. */
  visibility = mix(vec4(0.0, 0.0, 0.0, 1.0), visibility, receiver_coverage);
#endif
  imageStore(shadow_visibility_img,
             ivec3(ivec2(tid), int(uint(uniforms.resolution_layer.z))),
             visibility);
  if (include_overlap && overlap > 0.0f) {
    imageStore(shadow_overlap_img,
               ivec3(ivec2(tid), uniforms.resolution_layer.z),
               vec4(shadow_encode_overlap(overlap, sample_count)));
  }
}
