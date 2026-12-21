#version 460
#extension GL_EXT_ray_query : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_control_flow_attributes : enable

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

struct HardwareMaterialProxy {
  vec4 color_alpha;
  vec4 params;
  vec4 flags_cutoff;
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
  vec2 uv = hwrt_shadow_random(pixel, sample_index, uniforms.resolution_layer.z,
                               uint(uniforms.world_sun_slot_pad.y), int(uniforms.shadow_params.y));
  return hwrt_shadow_sun_direction(directional_shadow_light_direction(),
                                   tan(uniforms.shadow_params.x), uv);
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
  const float color_intensity = clamp(uniforms.shadow_params.z, 0.0f, 1.0f);
  const float transparent_shadows = uintBitsToFloat(uint(uniforms.world_sun_slot_pad.w));
  vec4 visibility = vec4(0.0f);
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
    visibility += hardware_shadow_detailed_visibility(scene, origin, sample_dir, ray_tmin,
                                                       100000.0f, transparent_shadows,
                                                       color_intensity, receiver_id,
                                                       include_overlap, overlap);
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
