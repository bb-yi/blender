#version 460
#extension GL_EXT_ray_query : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_control_flow_attributes : enable

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

const uint LIGHT_RECT = 20u;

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
  ivec4 resolution_layer_type;
  vec4 light_position_radius;
  vec4 light_x_axis_size_x;
  vec4 light_y_axis_size_y;
  vec4 shadow_offset_scale;
  vec4 normal_bias_pad;
  vec4 receiver_params;
  uvec4 shadow_options;
  ivec4 tint_rect;
#ifdef NURU_SHADOW_TINT
  ivec4 tint_params;
#endif
} uniforms;
layout(binding = 1) uniform accelerationStructureEXT scene;
layout(scalar, binding = 2) readonly buffer B2 { HardwareMaterialProxy material_proxies[]; };
layout(scalar, binding = 3) readonly buffer B3 { vec4 triangle_normals[]; };
layout(scalar, binding = 4) readonly buffer B4 { vec4 triangle_smooth_normals[]; };
layout(scalar, binding = 5) readonly buffer B5 { TriangleNormalRange triangle_normal_ranges[]; };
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
  return vec3(max(0.0, 1.0 - barycentric.x - barycentric.y), barycentric.x, barycentric.y);
}
vec3 point_screen_to_world(vec2 uv, float depth, mat4 wininv, mat4 viewinv)
{
  vec3 ssP = vec3(uv, depth);
  vec3 ndc = ssP * 2.0 - 1.0;
  vec4 viewP = wininv * vec4(ndc, 1.0);
  vec3 vP = viewP.xyz / viewP.w;
  return (viewinv * vec4(vP, 1.0)).xyz;
}
vec3 point_screen_to_world(ivec2 texel, float depth)
{
  const vec2 uv = (vec2(texel) + 0.5) / vec2(uniforms.resolution_layer_type.xy);
  return point_screen_to_world(uv, depth, uniforms.wininv, uniforms.viewinv);
}
bool depth_is_valid(float depth)
{
  return depth > 0.0 && depth < 1.0;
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
  const ivec2 clamped = clamp(texel, ivec2(0), ivec2(uniforms.resolution_layer_type.xy) - ivec2(1));
  const vec2 uv = (vec2(clamped) + 0.5) / vec2(uniforms.resolution_layer_type.xy);
  return 1.0 - receiver_depth(clamped, uv);
}
vec3 normal_unpack(vec2 N_packed)
{
  N_packed = N_packed * 2.0 - 1.0;
  vec3 N = vec3(N_packed.x, N_packed.y, 1.0 - abs(N_packed.x) - abs(N_packed.y));
  const float t = clamp(-N.z, 0.0, 1.0);
  N.x += (N.x >= 0.0) ? -t : t;
  N.y += (N.y >= 0.0) ? -t : t;
  return normalize(N);
}
vec3 geometry_normal_unpack(uint data, vec3 N)
{
  if ((data & (63u << 20u)) == 0u) {
    return N;
  }
  vec3 Ng = vec3((uvec3(data) >> (uvec3(0, 1, 2) + 20u)) & 1u) -
            vec3((uvec3(data) >> (uvec3(3, 4, 5) + 20u)) & 1u);
  return normalize(Ng);
}
bool load_gbuffer_receiver_normal(ivec2 texel,
                                  usampler2DArray gbuf_header_tx,
                                  sampler2DArray gbuf_normal_tx,
                                  out vec3 r_N)
{
  const uint header = texelFetch(gbuf_header_tx, ivec3(texel, 0), 0).x;
  if (header == 0u) {
    return false;
  }
  const vec2 packed_N = texelFetch(gbuf_normal_tx, ivec3(texel, 0), 0).xy;
  const vec3 surface_N = normal_unpack(packed_N);
  r_N = geometry_normal_unpack(header, surface_N);
  return !any(isnan(r_N)) && !any(isinf(r_N)) && (dot(r_N, r_N) > 1.0e-10);
}
vec3 estimate_world_normal(ivec2 texel, float depth, sampler2D depth_tx)
{
  const vec3 P = point_screen_to_world(texel, depth);
  const float depth_px = sample_depth_clamped(texel + ivec2(1, 0), depth_tx);
  const float depth_nx = sample_depth_clamped(texel + ivec2(-1, 0), depth_tx);
  const float depth_py = sample_depth_clamped(texel + ivec2(0, 1), depth_tx);
  const float depth_ny = sample_depth_clamped(texel + ivec2(0, -1), depth_tx);
  vec3 dPdx = vec3(0.0);
  vec3 dPdy = vec3(0.0);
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
  if (dot(dPdx, dPdx) <= 1.0e-16 || dot(dPdy, dPdy) <= 1.0e-16) {
    return vec3(0.0);
  }
  vec3 N = cross(dPdx, dPdy);
  const float len_sq = dot(N, N);
  if (!(len_sq > 1.0e-16)) {
    return vec3(0.0);
  }
  N *= inversesqrt(len_sq);
  if (dot(N, (uniforms.light_position_radius.xyz + uniforms.shadow_offset_scale.xyz) - P) < 0.0) {
    N = -N;
  }
  return N;
}
bool is_area_light(uint type)
{
  return type >= LIGHT_RECT;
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
                                          uint(uniforms.normal_bias_pad.z), int(uniforms.normal_bias_pad.y));
  return hwrt_shadow_local_target(uniforms.light_position_radius.xyz + uniforms.shadow_offset_scale.xyz,
                                  P, uniforms.light_position_radius.w, is_area_light(type),
                                  type == LIGHT_RECT, uniforms.light_x_axis_size_x.xyz,
                                  uniforms.light_y_axis_size_y.xyz, vec2(uniforms.light_x_axis_size_x.w,
                                  uniforms.light_y_axis_size_y.w) * uniforms.shadow_offset_scale.w, random_sample);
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
  const uvec2 tid = gl_GlobalInvocationID.xy + uvec2(uniforms.tint_rect.xy);
  if (any(greaterThanEqual(gl_GlobalInvocationID.xy, uvec2(uniforms.tint_rect.zw)))) {
    return;
  }
#endif
  const vec2 uv = (vec2(tid) + 0.5) / vec2(uniforms.resolution_layer_type.xy);
  const float reverse_depth = receiver_depth(ivec2(tid), uv);
  const float depth = 1.0f - reverse_depth;
  const bool hit_receiver = uniforms.receiver_params.w == 3.0f;
  const vec3 hit_normal = hit_receiver ? texelFetch(prepass_normal_tx, ivec2(tid), 0).xyz : vec3(0.0f);
  if (hit_receiver ? !(dot(hit_normal, hit_normal) > 1.0e-10f) : !depth_is_valid(depth)) {
    imageStore(shadow_visibility_img, ivec3(ivec2(tid), int(uint(uniforms.resolution_layer_type.z))), vec4(1.0));
    return;
  }
  const vec3 P = hit_receiver ? texelFetch(depth_tx, ivec2(tid), 0).xyz : point_screen_to_world(ivec2(tid), depth);
  /* Screen coverage and depth both participate in the receiver-light intersection.
   * The visibility image was initialized to unoccluded. */
  vec3 from_light = P - uniforms.light_position_radius.xyz;
  float influence = uniforms.normal_bias_pad.x;
  if (influence > 0.0f && dot(from_light, from_light) > influence * influence) {
    return;
  }
  vec3 center = uniforms.light_position_radius.xyz + uniforms.shadow_offset_scale.xyz;
  vec3 L = center - P;
  const float light_distance = length(L);
  if (!(light_distance > 1.0e-5)) {
    imageStore(shadow_visibility_img, ivec3(ivec2(tid), int(uint(uniforms.resolution_layer_type.z))), vec4(1.0));
    return;
  }
  L /= light_distance;
  vec3 N = vec3(0.0);
  const int receiver_source = int(uniforms.receiver_params.w);
  if (hit_receiver) {
    N = normalize(hit_normal);
  }
  else if (receiver_source != 0 ||
      !load_gbuffer_receiver_normal(ivec2(tid), gbuf_header_tx, gbuf_normal_tx, N)) {
    N = estimate_world_normal(ivec2(tid), depth, depth_tx);
  }
  if (dot(N, N) < 1.0e-10) {
    N = L;
  }
  const vec3 camera_position = uniforms.viewinv[3].xyz;
  const vec3 to_receiver = P - camera_position;
  const float receiver_distance = max(length(to_receiver), 1.0e-6);
  const bool is_orthographic = uniforms.wininv[2].w == 0.0f;
  const vec3 toward_camera = is_orthographic ?
                                 normalize(uniforms.viewinv[2].xyz) :
                                 -to_receiver / receiver_distance;
  N = hit_receiver || dot(N, toward_camera) >= 0.0f ? N : -N;
  const float normal_bias = max(max(max(abs(P.x), abs(P.y)),
                                    max(abs(P.z), receiver_distance)) * 1.25e-6f, 1.0e-7f);
  const float ray_tmin = 0.0f;
  const vec3 P_corrected = hit_receiver ? P : point_screen_to_world(
      ivec2(tid), shadow_receiver_front_depth(reverse_depth, is_orthographic));
  const vec3 unshifted_origin = P_corrected + N * normal_bias;
  const vec3 smooth_N = hit_receiver ? N : receiver_source == 0 ?
      normal_unpack(texelFetch(gbuf_normal_tx, ivec3(tid, 0), 0).xy) :
      prepass_shadow_smooth_normal(prepass_normal_tx, ivec2(tid), receiver_source, N);
  const vec3 center_L = normalize(uniforms.light_position_radius.xyz +
                                  uniforms.shadow_offset_scale.xyz - P);
  TerminatorReceiver receiver = terminator_none();
  if (hit_receiver) {
    uvec4 identity = texelFetch(receiver_id_tx, ivec2(tid), 0);
    receiver = terminator_receiver(P, N, identity.x, identity.y);
  }
  else if (uniforms.receiver_params.z > 0.0 &&
      min(dot(N, center_L), dot(smooth_N, center_L)) < uniforms.receiver_params.z + 0.25) {
    const float recovery_distance = max(normal_bias * 16.0, length(P_corrected - P) * 2.0);
    receiver = terminator_raster_receiver(P, toward_camera, recovery_distance);
  }
  const bool area_soft = is_area_light(uint(uniforms.resolution_layer_type.w)) && (max(uniforms.light_x_axis_size_x.w, uniforms.light_y_axis_size_y.w) * uniforms.shadow_offset_scale.w > 1.0e-6);
  const bool local_soft = (!is_area_light(uint(uniforms.resolution_layer_type.w))) && (uniforms.light_position_radius.w > 1.0e-6);
  const int sample_count = (area_soft || local_soft) ? max(int(uniforms.normal_bias_pad.y), 1) : 1;
  const float color_intensity = clamp(uniforms.normal_bias_pad.w, 0.0, 1.0);
  const float transparent_shadows = uniforms.receiver_params.y;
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
  for (int sample_index = 0; sample_index < sample_count; sample_index++) {
    const vec3 target = sample_local_shadow_target(sample_pixel, sample_index, P);
    vec3 sample_L = target - unshifted_origin;
    const float sample_distance = length(sample_L);
    if (!(sample_distance > 1.0e-5)) {
      visibility += vec4(1.0, 1.0, 1.0, 0.0);
      continue;
    }
    sample_L /= sample_distance;
    float ray_tmax = max(ray_tmin, sample_distance);
    const vec3 offset = terminator_shadow_offset(receiver, unshifted_origin, sample_L, normal_bias);
    const vec3 origin = unshifted_origin + offset;
    if (dot(offset, offset) > 0.0) {
      /* Keep the sampled light point fixed when lifting the shadow-ray origin. */
      sample_L = target - origin;
      ray_tmax = length(sample_L);
      if (!(ray_tmax > 1.0e-5)) {
        visibility += vec4(1.0, 1.0, 1.0, 0.0);
        continue;
      }
      sample_L /= ray_tmax;
    }
#ifdef NURU_SHADOW_TINT
    shadow_tint_ray_init(sample_index, sample_count);
#endif
    visibility += hardware_shadow_detailed_visibility(scene, origin, sample_L, ray_tmin,
                                                       ray_tmax, transparent_shadows,
                                                       color_intensity, receiver_id,
                                                       include_overlap, overlap);
  }
  visibility /= float(sample_count);
  imageStore(shadow_visibility_img, ivec3(ivec2(tid), int(uint(uniforms.resolution_layer_type.z))), visibility);
  if (include_overlap && overlap > 0.0f) {
    imageStore(shadow_overlap_img,
               ivec3(ivec2(tid), uniforms.resolution_layer_type.z),
               vec4(shadow_encode_overlap(overlap, sample_count)));
  }
}
