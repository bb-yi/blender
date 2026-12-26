/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Unified PT-native hardware shadow compute pass.
 * Traces directly against PathTracingModule's single TLAS, InstanceRecord, PrimitiveRecord,
 * TriAuxRecord, MaterialRecord, bindless material textures, and surface_samples atlas.
 * Preserves sharp ray-traced shadows, self/cast classification, overlap mask, shadow linking,
 * transparent/colored shadows, soft emitter sampling, and position-fetch shadow terminator offset. */

#include "eevee_pathtracing_ray_flags.h"

static const float PT_PI = 3.14159265358979323846f;
static const uint LIGHT_RECT = 20u;
static const uint SHADOW_UNKNOWN_RECEIVER_ID = 0xFFFFFFFFu;
static const uint SHADOW_CAST_OVERLAP_BIT = 0x80000000u;
static const float3 SHADOW_LUMA = float3(0.2126f, 0.7152f, 0.0722f);

static const uint PT_MAT_FLAG_TRANSPARENT_SHADOW = (1u << 1u);
static const uint PT_MAT_FLAG_THIN_WALLED = (1u << 2u);
static const uint PT_MAT_FLAG_HAS_ALPHA = (1u << 4u);

static const uint PT_SH_OPT_CLASSIFY = (1u << 0u);
static const uint PT_SH_OPT_OVERLAP = (1u << 1u);
static const uint PT_SH_OPT_RECEIVER_DEPTH = (1u << 2u);
static const uint PT_SH_OPT_POS_FETCH = (1u << 3u);
static const uint PT_SH_OPT_TRANSPARENT = (1u << 4u);
static const uint PT_SH_OPT_SOFT_TERMINATOR = (1u << 5u);
static const uint PT_SH_OPT_RECEIVER_MASK = (1u << 6u);
static const uint PT_SH_OPT_CAPTURE_TINT = (1u << 7u);
static const uint PT_SH_OPT_LAYER_MASK = (1u << 8u);

struct PathTracingDataStub {
  uint4 r0;
};

struct InstanceRecord {
  float4 o2w_c0;
  float4 o2w_c1;
  float4 o2w_c2;
  float4 o2w_c3;
  float4 prev_c0;
  float4 prev_c1;
  float4 prev_c2;
  float4 prev_c3;
  uint primitive_offset;
  uint primitive_count;
  uint material_offset;
  uint object_id;
  uint visibility_mask; /* low 8 = ray mask; high 16 = shadow_terminator_geometry_offset */
  uint flags;           /* shadow_caster_id (resource_handle.index(), or 0xFFFFFFFFu) */
  uint blocker_shadow_set;
  uint emissive_end;
  uint2 emissive_excluded_light_sets;
  uint2 _pad_emissive_link;
};

struct PrimitiveRecord {
  uint normal_packed;
  float area;
  uint normal0_packed;
  uint material_id;
  uint normal1_packed;
  uint material_triangle_and_sign;
  uint normal2_packed;
  float tangent_z;
};

struct TriAuxRecord {
  float2 uv0;
  float2 uv1;
  float2 uv2;
  float2 tangent_xy;
};

struct MaterialRecord {
  float4 base_color;
  float4 params;
  float4 emission;
  float4 extra_params;
  float4 specular_tint;
  float4 coat_tint;
  float4 sheen_params;
  float4 sss_params;
  float4 film_params;
  float4 volume_params;
  float4 tex_tint;
  float4 tex_uv_st;
  int4 tex_indices0;
  int4 tex_indices1;
  uint flags;
  float dispersion_inv_abbe;
  float tex_uv_rot;
  float sss_anisotropy;
  uint4 surface_grid;
};

struct PTShadowPassHeader {
  float4 viewinv_c0;
  float4 viewinv_c1;
  float4 viewinv_c2;
  float4 viewinv_c3;
  float4 wininv_c0;
  float4 wininv_c1;
  float4 wininv_c2;
  float4 wininv_c3;
  int4 resolution_receiver;
  float4 shadow_params;
  uint4 options;
  int4 tint_rect;
  uint4 tint_params;
};

struct ShadowTintHit {
  uint4 identity;
  float4 barycentric;
  float4 origin;
  float4 before_visibility;
  float4 before_self;
  float4 transmission;
};

struct ShadowTintRay {
  uint4 range;
  float4 tail_visibility;
  float4 tail_self;
  float4 fallback;
};

struct PTShadowLightRecord {
  int4 layer_type_slot_pad;
  uint4 link_mask_pad;
  int4 receiver_rect;
  float4 dir_or_pos_radius;
  float4 x_axis_size_x;
  float4 y_axis_size_y;
  float4 shadow_offset_infl;
};

[[vk::binding(0, 0)]] RaytracingAccelerationStructure scene_as;
[[vk::binding(1, 0)]] ConstantBuffer<PathTracingDataStub> pt_stub;
[[vk::binding(2, 0)]] StructuredBuffer<InstanceRecord> instance_buf;
[[vk::binding(3, 0)]] StructuredBuffer<PrimitiveRecord> primitive_buf;
[[vk::binding(4, 0)]] StructuredBuffer<MaterialRecord> material_buf;
[[vk::binding(6, 0)]] StructuredBuffer<PTShadowPassHeader> shadow_header_buf;
[[vk::binding(7, 0)]] StructuredBuffer<PTShadowLightRecord> shadow_lights_buf;
[[vk::binding(8, 0)]] StructuredBuffer<TriAuxRecord> tri_aux_buf;
[[vk::binding(9, 0)]] StructuredBuffer<float> world_sunlight_dir_buf;
[[vk::binding(10, 0)]] StructuredBuffer<int4> shadow_tint_bounds_buf;
[[vk::binding(11, 0)]] StructuredBuffer<uint> shadow_replay_map;
[[vk::binding(13, 0)]] RWStructuredBuffer<ShadowTintHit> shadow_tint_hits;
[[vk::binding(15, 0)]] RWStructuredBuffer<uint> shadow_tint_count;
[[vk::binding(32, 0)]] RWStructuredBuffer<ShadowTintRay> shadow_tint_rays;
[[vk::binding(37, 0)]] StructuredBuffer<uint4> surface_samples;

[[vk::binding(16, 0)]] Sampler2D depth_tx;
[[vk::binding(17, 0)]] Sampler2DArray<uint4> gbuf_header_tx;
[[vk::binding(18, 0)]] Sampler2DArray<float4> gbuf_normal_tx;
[[vk::binding(19, 0)]] Sampler2D<float4> prepass_normal_tx;
[[vk::binding(20, 0)]] Sampler2D<uint4> receiver_id_tx;
[[vk::binding(21, 0)]] Sampler2D<float> receiver_mask_tx;
[[vk::binding(31, 0)]] Sampler2D mat_textures[256];

[[vk::binding(24, 0)]] RWTexture2DArray<float4> shadow_visibility_img;
[[vk::binding(25, 0)]] RWTexture2DArray<float> shadow_overlap_img;

float3 safe_normalize(float3 v, float3 fb)
{
  float l2 = dot(v, v);
  return (l2 > 1e-12f) ? (v * rsqrt(l2)) : fb;
}

float3 unpack_oct_normal_snorm16x2(uint packed_val)
{
  int sx = int(packed_val << 16u) >> 16;
  int sy = int(packed_val) >> 16;
  float2 p = clamp(float2(float(sx), float(sy)) * (1.0f / 32767.0f), -1.0f, 1.0f);
  float3 n = float3(p.x, p.y, 1.0f - abs(p.x) - abs(p.y));
  if (n.z < 0.0f) {
    float2 sgn = float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
    n.xy = (1.0f - abs(n.yx)) * sgn;
  }
  return safe_normalize(n, float3(0.0f, 0.0f, 1.0f));
}

float3 unpack_gbuf_normal(float2 np)
{
  np = np * 2.0f - 1.0f;
  float3 n = float3(np.x, np.y, 1.0f - abs(np.x) - abs(np.y));
  float t = clamp(-n.z, 0.0f, 1.0f);
  n.x += (n.x >= 0.0f) ? -t : t;
  n.y += (n.y >= 0.0f) ? -t : t;
  return normalize(n);
}

float3 geometry_normal_unpack(uint data, float3 N)
{
  if ((data & (63u << 20u)) == 0u) {
    return N;
  }
  float3 pos_bits = float3((data >> 20u) & 1u, (data >> 21u) & 1u, (data >> 22u) & 1u);
  float3 neg_bits = float3((data >> 23u) & 1u, (data >> 24u) & 1u, (data >> 25u) & 1u);
  return normalize(pos_bits - neg_bits);
}

float4 mul_col4(float4 c0, float4 c1, float4 c2, float4 c3, float4 v)
{
  return c0 * v.x + c1 * v.y + c2 * v.z + c3 * v.w;
}

float3 mul_col3(float3 c0, float3 c1, float3 c2, float3 v)
{
  return c0 * v.x + c1 * v.y + c2 * v.z;
}

float3x3 inverse3x3(float3 c0, float3 c1, float3 c2, out float det)
{
  float3 r0 = cross(c1, c2);
  float3 r1 = cross(c2, c0);
  float3 r2 = cross(c0, c1);
  det = dot(c0, r0);
  float inv_det = (abs(det) > 1e-20f) ? (1.0f / det) : 0.0f;
  return float3x3(r0 * inv_det, r1 * inv_det, r2 * inv_det);
}

float3 point_screen_to_world(int2 texel, float depth, PTShadowPassHeader hdr)
{
  float2 uv = (float2(texel) + 0.5f) / float2(hdr.resolution_receiver.xy);
  float3 ndc = float3(uv, depth) * 2.0f - 1.0f;
  float4 viewP = mul_col4(hdr.wininv_c0, hdr.wininv_c1, hdr.wininv_c2, hdr.wininv_c3, float4(ndc, 1.0f));
  float3 vP = viewP.xyz / viewP.w;
  return mul_col4(hdr.viewinv_c0, hdr.viewinv_c1, hdr.viewinv_c2, hdr.viewinv_c3, float4(vP, 1.0f)).xyz;
}

bool depth_is_valid(float d)
{
  return d > 0.0f && d < 1.0f;
}

float receiver_depth(int2 texel, PTShadowPassHeader hdr)
{
  if ((hdr.options.y & PT_SH_OPT_RECEIVER_DEPTH) != 0u) {
    uint surface = receiver_id_tx.Load(int3(texel, 0)).y;
    if (surface != 0u) {
      return asfloat(surface);
    }
  }
  return depth_tx.Load(int3(texel, 0)).r;
}

float sample_depth_clamped(int2 texel, PTShadowPassHeader hdr)
{
  int2 clamped = clamp(texel, int2(0, 0), hdr.resolution_receiver.xy - int2(1, 1));
  return 1.0f - receiver_depth(clamped, hdr);
}

bool load_gbuffer_receiver_normal(int2 texel, out float3 r_N)
{
  uint header = gbuf_header_tx.Load(int4(texel, 0, 0)).x;
  if (header == 0u) {
    r_N = float3(0.0f, 0.0f, 0.0f);
    return false;
  }
  float2 packed_N = gbuf_normal_tx.Load(int4(texel, 0, 0)).xy;
  float3 surface_N = unpack_gbuf_normal(packed_N);
  r_N = geometry_normal_unpack(header, surface_N);
  return !any(isnan(r_N)) && !any(isinf(r_N)) && (dot(r_N, r_N) > 1.0e-10f);
}

float3 estimate_world_normal(int2 texel, float depth, float3 hint_dir, PTShadowPassHeader hdr)
{
  float3 P = point_screen_to_world(texel, depth, hdr);
  float d_px = sample_depth_clamped(texel + int2(1, 0), hdr);
  float d_nx = sample_depth_clamped(texel + int2(-1, 0), hdr);
  float d_py = sample_depth_clamped(texel + int2(0, 1), hdr);
  float d_ny = sample_depth_clamped(texel + int2(0, -1), hdr);
  float3 dPdx = float3(0.0f, 0.0f, 0.0f);
  float3 dPdy = float3(0.0f, 0.0f, 0.0f);
  if (depth_is_valid(d_px) && depth_is_valid(d_nx)) {
    bool use_pos = abs(d_px - depth) < abs(d_nx - depth);
    float3 Pn = point_screen_to_world(texel + (use_pos ? int2(1, 0) : int2(-1, 0)), use_pos ? d_px : d_nx, hdr);
    dPdx = use_pos ? (Pn - P) : (P - Pn);
  }
  else if (depth_is_valid(d_px)) {
    dPdx = point_screen_to_world(texel + int2(1, 0), d_px, hdr) - P;
  }
  else if (depth_is_valid(d_nx)) {
    dPdx = P - point_screen_to_world(texel + int2(-1, 0), d_nx, hdr);
  }
  if (depth_is_valid(d_py) && depth_is_valid(d_ny)) {
    bool use_pos = abs(d_py - depth) < abs(d_ny - depth);
    float3 Pn = point_screen_to_world(texel + (use_pos ? int2(0, 1) : int2(0, -1)), use_pos ? d_py : d_ny, hdr);
    dPdy = use_pos ? (Pn - P) : (P - Pn);
  }
  else if (depth_is_valid(d_py)) {
    dPdy = point_screen_to_world(texel + int2(0, 1), d_py, hdr) - P;
  }
  else if (depth_is_valid(d_ny)) {
    dPdy = P - point_screen_to_world(texel + int2(0, -1), d_ny, hdr);
  }
  if (dot(dPdx, dPdx) <= 1.0e-16f || dot(dPdy, dPdy) <= 1.0e-16f) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  float3 N = cross(dPdx, dPdy);
  float len_sq = dot(N, N);
  if (!(len_sq > 1.0e-16f)) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  N *= rsqrt(len_sq);
  if (dot(N, hint_dir) < 0.0f) {
    N = -N;
  }
  return N;
}

float3 prepass_shadow_smooth_normal(int2 texel, int source, float3 fallback)
{
  if (source != 1) {
    return fallback;
  }
  float3 encoded = prepass_normal_tx.Load(int3(texel, 0)).xyz;
  return any(encoded > float3(0.0f, 0.0f, 0.0f)) ? normalize(encoded * 2.0f - 1.0f) : fallback;
}

float shadow_ray_after_hit(float dist)
{
  return asfloat(max(asuint(abs(dist)) + 1u, 0x00800000u));
}

float shadow_receiver_front_depth(float reverse_depth, bool is_orthographic)
{
  float depth = 1.0f - reverse_depth;
  uint reverse_steps = is_orthographic ? 1u : 4u;
  float reverse_front = asfloat(min(asuint(reverse_depth) + reverse_steps, asuint(1.0f)));
  return min(1.0f - reverse_front, asfloat(max(asuint(depth), 4u) - 4u));
}

float shadow_encode_overlap(float hits, int sample_count)
{
  uint partial_coverage = (uint(sample_count - 1) << 4u) | uint(hits);
  uint encoded_coverage = (hits == float(sample_count)) ? 1u : partial_coverage;
  return float(encoded_coverage) / 255.0f;
}

uint hash_u32(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

uint owen_scramble(uint v, uint seed)
{
  v = reversebits(v);
  v ^= v * 0x3d20adeau;
  v += seed;
  v *= (seed >> 16u) | 1u;
  v ^= v * 0x05526c56u;
  v ^= v * 0x53a22864u;
  return reversebits(v);
}

uint sobol_dim1(uint index)
{
  uint result = 0u;
  uint v = 1u << 31u;
  for (; index != 0u; index >>= 1u) {
    if ((index & 1u) != 0u) {
      result ^= v;
    }
    v ^= v >> 1u;
  }
  return result;
}

float2 stbn_2d(uint2 px, uint frame, uint salt)
{
  uint seed = hash_u32((px.x * 1973u + px.y * 9277u) ^ (salt * 0x9e3779b9u));
  float u0 = float(owen_scramble(reversebits(frame), seed)) * (1.0f / 4294967296.0f);
  float u1 = float(owen_scramble(sobol_dim1(frame), hash_u32(seed ^ 0x85ebca6bu))) *
             (1.0f / 4294967296.0f);
  return float2(u0, u1);
}

float2 shadow_random(uint2 pixel, int sample_index, int layer, uint frame, int samples)
{
  return stbn_2d(pixel, frame * uint(samples) + uint(sample_index), 10u + uint(layer));
}

float3 disk_position(float3 center, float3 dir, float radius, float2 uv)
{
  float3 up = abs(dir.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
  float3 t = safe_normalize(cross(up, dir), float3(1.0f, 0.0f, 0.0f));
  float3 b = cross(dir, t);
  float r = sqrt(uv.x) * radius;
  float phi = 2.0f * PT_PI * uv.y;
  return center + t * (r * cos(phi)) + b * (r * sin(phi));
}

float3 sample_sun_direction(float3 direction, float disk_radius, float2 uv)
{
  return safe_normalize(disk_position(direction, direction, disk_radius, uv), direction);
}

float2 area_offset(bool rectangle, float2 hs, float2 uv)
{
  if (rectangle) {
    return (uv * 2.0f - 1.0f) * hs;
  }
  float rad = sqrt(uv.x);
  float phi = 2.0f * PT_PI * uv.y;
  return float2(cos(phi) * hs.x, sin(phi) * hs.y) * rad;
}

float3 sample_local_target(PTShadowLightRecord light, uint2 pixel, int sample_index, uint frame, int samples, float3 P)
{
  uint type = uint(light.layer_type_slot_pad.y);
  bool is_area = type >= LIGHT_RECT;
  float2 uv = shadow_random(pixel, sample_index, light.layer_type_slot_pad.x, frame, samples);
  float3 center = light.dir_or_pos_radius.xyz + light.shadow_offset_infl.xyz;
  if (is_area) {
    float2 off = area_offset(type == LIGHT_RECT, float2(light.x_axis_size_x.w, light.y_axis_size_y.w), uv);
    return center + light.x_axis_size_x.xyz * off.x + light.y_axis_size_y.xyz * off.y;
  }
  float radius = light.dir_or_pos_radius.w;
  float3 delta = center - P;
  float dist = length(delta);
  if (dist <= radius || radius <= 1.0e-4f) {
    return center;
  }
  return disk_position(center, delta / dist, radius, uv);
}

float sun_disk_cdf(float x)
{
  return 0.5f + (asin(x) + x * sqrt(max(1.0f - x * x, 0.0f))) * (1.0f / PT_PI);
}

float sun_disk_cut(float cosine, float disk_radius)
{
  return clamp(-cosine / max(1e-7f, disk_radius * sqrt(max(1.0f - cosine * cosine, 0.0f))), -1.0f, 1.0f);
}

float3 sample_sun_above_receiver(float3 center, float3 N, float disk_radius, float cut, float3 sampled)
{
  float3 axis_x = normalize(N - center * dot(center, N));
  float3 axis_y = cross(center, axis_x);
  float3 disk = (sampled / dot(sampled, center) - center) / disk_radius;
  float original_x = clamp(dot(disk, axis_x), -1.0f, 1.0f);
  float original_chord = sqrt(max(1e-8f, 1.0f - original_x * original_x));
  float chord_fraction = clamp(dot(disk, axis_y) / original_chord, -1.0f, 1.0f);
  float lo = cut;
  float hi = 1.0f;
  float cdf = lerp(sun_disk_cdf(cut), 1.0f, sun_disk_cdf(original_x));
  for (int i = 0; i < 7; i++) {
    float mid = (lo + hi) * 0.5f;
    if (sun_disk_cdf(mid) < cdf) {
      lo = mid;
    }
    else {
      hi = mid;
    }
  }
  float x = (lo + hi) * 0.5f;
  float y = chord_fraction * sqrt(max(1.0f - x * x, 0.0f));
  return normalize(center + disk_radius * (axis_x * x + axis_y * y));
}

float2 transform_uv(float2 uv, float4 st, float rot)
{
  float2 p = uv * st.xy;
  float c = cos(rot);
  float s = sin(rot);
  return float2(p.x * c - p.y * s, p.x * s + p.y * c) + st.zw;
}

float pick_channel(float4 v, int ch)
{
  if (ch == 1) return v.y;
  if (ch == 2) return v.z;
  if (ch == 3) return v.w;
  return v.x;
}

float4 sample_mat_tex(int idx, float2 uv)
{
  int slot = clamp(idx, 0, 255);
  return mat_textures[NonUniformResourceIndex(slot)].SampleLevel(uv, 0.0f);
}

float3 unpack_half2(uint p)
{
  float2 h = f16tof32(uint2(p & 0xFFFFu, p >> 16u));
  return float3(h.x, h.y, 0.0f);
}

#ifndef PT_HW_SHADOW_POS_FETCH
#  define PT_HW_SHADOW_POS_FETCH 1
#endif

#if PT_HW_SHADOW_POS_FETCH
void fetch_committed_tri_positions<let F : int>(inout RayQuery<F> q, out float3 p0, out float3 p1, out float3 p2)
{
  uint committed = 1u;
  float3 arr[3] = spirv_asm {
    OpExtension "SPV_KHR_ray_tracing_position_fetch";
    OpCapability RayQueryPositionFetchKHR;
    result:$$float3[3] = OpRayQueryGetIntersectionTriangleVertexPositionsKHR &q $committed
  };
  p0 = arr[0];
  p1 = arr[1];
  p2 = arr[2];
}
#endif

struct TerminatorReceiver {
  float3 offset;
  float3 Ns;
  float3 Ng;
  float cutoff;
};

TerminatorReceiver terminator_none()
{
  TerminatorReceiver r;
  r.offset = float3(0.0f, 0.0f, 0.0f);
  r.Ns = float3(0.0f, 0.0f, 0.0f);
  r.Ng = float3(0.0f, 0.0f, 0.0f);
  r.cutoff = 0.0f;
  return r;
}

TerminatorReceiver terminator_from_hit(float3 P,
                                       float3 receiver_side,
                                       uint inst_id,
                                       uint prim_idx,
                                       float3 V0,
                                       float3 V1,
                                       float3 V2,
                                       PTShadowPassHeader hdr)
{
  if (inst_id >= hdr.options.z) {
    return terminator_none();
  }
  InstanceRecord inst = instance_buf[inst_id];
  float cutoff = float(inst.visibility_mask >> 16u) * (1.0f / 65535.0f);
  if (cutoff <= 0.0f || prim_idx >= inst.primitive_count) {
    return terminator_none();
  }
  uint pid = inst.primitive_offset + prim_idx;
  if (pid >= hdr.options.w) {
    return terminator_none();
  }
  PrimitiveRecord prim = primitive_buf[pid];
  float det;
  float3x3 inv_linear = inverse3x3(inst.o2w_c0.xyz, inst.o2w_c1.xyz, inst.o2w_c2.xyz, det);
  if (abs(det) < 1.0e-20f) {
    return terminator_none();
  }
  float3 N0 = unpack_oct_normal_snorm16x2(prim.normal0_packed);
  float3 N1 = unpack_oct_normal_snorm16x2(prim.normal1_packed);
  float3 N2 = unpack_oct_normal_snorm16x2(prim.normal2_packed);
  if (max(length(N1 - N0), length(N2 - N0)) < 1.0e-6f) {
    return terminator_none();
  }
  float3 e0 = V1 - V0;
  float3 e1 = V2 - V0;
  float3 local_P = mul(inv_linear, P - inst.o2w_c3.xyz);
  float3 d = local_P - V0;
  float a00 = dot(e0, e0);
  float a01 = dot(e0, e1);
  float a11 = dot(e1, e1);
  float bdet = a00 * a11 - a01 * a01;
  if (!(bdet > 1.0e-20f * max(a00 * a11, 1.0e-20f))) {
    return terminator_none();
  }
  float v = (dot(d, e0) * a11 - dot(d, e1) * a01) / bdet;
  float w = (dot(d, e1) * a00 - dot(d, e0) * a01) / bdet;
  float3 bary = float3(1.0f - v - w, v, w);
  if (any(bary < float3(-0.01f, -0.01f, -0.01f)) || any(bary > float3(1.01f, 1.01f, 1.01f))) {
    return terminator_none();
  }
  bary = max(bary, float3(0.0f, 0.0f, 0.0f));
  bary /= (bary.x + bary.y + bary.z);
  local_P = V0 * bary.x + V1 * bary.y + V2 * bary.z;
  float3 n = N0 * bary.x + N1 * bary.y + N2 * bary.z;
  float3x3 normal_mat = transpose(inv_linear);
  float3 Ns = normalize(mul(normal_mat, n));
  float3 mesh_Ng = normalize(mul(normal_mat, cross(e0, e1)));
  if (!(dot(Ns, mesh_Ng) >= 0.2f)) {
    return terminator_none();
  }
  float side = dot(mesh_Ng, receiver_side) < 0.0f ? -1.0f : 1.0f;
  float3 Ng = mesh_Ng * side;
  Ns *= side;
  n *= side;
  N0 *= side;
  N1 *= side;
  N2 *= side;
  float a = dot(N2 - N0, V0 - V2);
  float b = dot(N2 - N1, V1 - V2);
  float c = dot(N1 - N0, V1 - V0);
  float u = bary.x;
  float bv = bary.y;
  float h = a * u * (u - 1.0f) + (a + b + c) * u * bv + b * bv * (bv - 1.0f);
  float h0 = max(max(dot(V1 - V0, N0), dot(V2 - V0, N0)), 0.0f);
  float h1 = max(max(dot(V0 - V1, N1), dot(V2 - V1, N1)), 0.0f);
  float h2 = max(max(dot(V0 - V2, N2), dot(V1 - V2, N2)), 0.0f);
  h0 = max(dot(V0 - local_P, N0) + h0, 0.0f);
  h1 = max(dot(V1 - local_P, N1) + h1, 0.0f);
  h2 = max(dot(V2 - local_P, N2) + h2, 0.0f);
  h = max(min(min(h0, h1), h2), h * 0.5f);
  float3 offset = mul_col3(inst.o2w_c0.xyz, inst.o2w_c1.xyz, inst.o2w_c2.xyz, n * h);
  float len0 = length(mul_col3(inst.o2w_c0.xyz, inst.o2w_c1.xyz, inst.o2w_c2.xyz, e0));
  float len1 = length(mul_col3(inst.o2w_c0.xyz, inst.o2w_c1.xyz, inst.o2w_c2.xyz, e1));
  float len2 = length(mul_col3(inst.o2w_c0.xyz, inst.o2w_c1.xyz, inst.o2w_c2.xyz, V2 - V1));
  float limit = 0.25f * min(min(len0, len1), len2);
  float offset_len = length(offset);
  if (!(offset_len > 0.0f) || !(dot(offset, Ng) > 0.0f) || any(isnan(offset)) || any(isinf(offset))) {
    return terminator_none();
  }
  offset *= min(1.0f, limit / offset_len);
  TerminatorReceiver r;
  r.offset = offset;
  r.Ns = Ns;
  r.Ng = Ng;
  r.cutoff = cutoff;
  return r;
}

TerminatorReceiver terminator_raster_receiver(float3 P, float3 toward_camera, float eps, PTShadowPassHeader hdr)
{
#if PT_HW_SHADOW_POS_FETCH
  if ((hdr.options.y & PT_SH_OPT_POS_FETCH) == 0u) {
    return terminator_none();
  }
  RayDesc ray;
  ray.Origin = P + toward_camera * eps;
  ray.Direction = -toward_camera;
  ray.TMin = 0.0f;
  ray.TMax = 2.0f * eps;
  RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
  q.TraceRayInline(scene_as, RAY_FLAG_FORCE_OPAQUE, 0x04u, ray);
  int remaining = 4096;
  while (remaining-- > 0 && q.Proceed()) {
  }
  if (remaining < 0 || q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
    return terminator_none();
  }
  float3 p0, p1, p2;
  fetch_committed_tri_positions(q, p0, p1, p2);
  return terminator_from_hit(P, toward_camera, q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), p0, p1, p2, hdr);
#else
  return terminator_none();
#endif
}

float3 terminator_shadow_offset(TerminatorReceiver receiver, float3 origin, float3 L, float eps)
{
  if (receiver.cutoff <= 0.0f) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  float NL = dot(receiver.Ns, L);
  float NgL = dot(receiver.Ng, L);
  if (NL <= 0.0f) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  float amount = (NL < receiver.cutoff) ? clamp(2.0f - (NgL + NL) / receiver.cutoff, 0.0f, 1.0f) :
                                          clamp(1.0f - NgL / receiver.cutoff, 0.0f, 1.0f);
  float3 offset = receiver.offset * amount;
  float dist = length(offset);
  if (!(dist > eps)) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  RayDesc ray;
  ray.Origin = origin;
  ray.Direction = offset / dist;
  ray.TMin = 0.0f;
  ray.TMax = dist;
  RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> guard;
  guard.TraceRayInline(scene_as, RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, 0x04u, ray);
  int remaining = 4096;
  while (remaining-- > 0 && guard.Proceed()) {
  }
  if (remaining < 0 || guard.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  return offset;
}

float3 hwrt_shadow_apply_color_transmission(float3 tint, float color_intensity)
{
  float luma = dot(tint, SHADOW_LUMA);
  return lerp(float3(luma, luma, luma), tint, clamp(color_intensity, 0.0f, 1.0f));
}

float3 hwrt_shadow_transmission_scaled(float3 color,
                                       float transmission,
                                       float alpha,
                                       float metallic,
                                       float ior,
                                       float roughness,
                                       bool thin_walled,
                                       float strength)
{
  float f_frac = max(transmission * (1.0f - clamp(metallic, 0.0f, 1.0f)), 1.0f - alpha);
  float f_loss = 1.0f;
  if (transmission > 0.25f && !thin_walled) {
    float bend = clamp((max(ior, 1.0f) - 1.0f) * 3.0f, 0.0f, 1.0f) *
                 (1.0f - smoothstep(0.05f, 0.35f, clamp(roughness, 0.0f, 1.0f)));
    f_loss = lerp(1.0f, 0.55f, bend);
  }
  float3 tint = lerp(float3(1.0f, 1.0f, 1.0f), clamp(color, 0.0f, 1.0f), f_frac);
  float3 through = tint * f_frac * f_loss;
  return lerp(float3(0.0f, 0.0f, 0.0f), through, strength);
}

bool hwrt_shadow_extinguished(float3 trans)
{
  return max(trans.x, max(trans.y, trans.z)) < 0.005f;
}

uint hwrt_shadow_event(float3 transmission, bool self_hit, bool opaque_eligible)
{
  if (min(transmission.x, min(transmission.y, transmission.z)) >= 1.0f - 1.0e-5f) {
    return 0u;
  }
  bool opaque = opaque_eligible && max(transmission.x, max(transmission.y, transmission.z)) == 0.0f;
  return (opaque && self_hit ? 1u : 2u) | (opaque && !self_hit ? 4u : 0u);
}

uint hwrt_shadow_append(uint first, uint next)
{
  return ((first & 3u) != 0u ? (first & 3u) : (next & 3u)) | ((first | next) & 4u);
}

bool shadow_link_includes(uint set_id, uint2 membership)
{
  return set_id < 64u && (membership[set_id >> 5u] & (1u << (set_id & 31u))) != 0u;
}

struct TintRayState {
  bool active;
  uint pixel_index;
  uint ray_index;
  uint first_hit;
  uint last_hit;
  int sample_count;
  uint capacity;
  bool overflow;
  uint segment_events;
  float3 segment_visibility;
  float3 segment_self;
};

void tint_ray_init(inout TintRayState state, int sample_index, int sample_count)
{
  state.ray_index = state.pixel_index + uint(sample_index);
  state.sample_count = sample_count;
  state.first_hit = 0u;
  state.last_hit = 0u;
  state.overflow = false;
  state.segment_events = 0u;
  state.segment_visibility = float3(1.0f, 1.0f, 1.0f);
  state.segment_self = float3(0.0f, 0.0f, 0.0f);
}

void tint_ray_record(inout TintRayState state,
                     uint entry,
                     uint primitive,
                     float2 barycentric,
                     bool front_facing,
                     float3 origin,
                     float3 fallback,
                     float uncovered,
                     float tint_weight,
                     bool self_hit,
                     bool opaque_eligible)
{
  uint index;
  InterlockedAdd(shadow_tint_count[0], 1u, index);
  if (index >= state.capacity) {
    state.overflow = true;
    return;
  }
  uint flags = (front_facing ? 1u : 0u) | (self_hit ? 2u : 0u);
  ShadowTintHit hit;
  hit.identity = uint4(entry, primitive, (state.ray_index << 2u) | flags, 0u);
  hit.barycentric = float4(barycentric, uncovered, tint_weight);
  hit.origin = float4(origin, 0.0f);
  hit.before_visibility = float4(state.segment_visibility, float(state.segment_events));
  hit.before_self = float4(state.segment_self, opaque_eligible ? 1.0f : 0.0f);
  hit.transmission = float4(fallback, 0.0f);
  shadow_tint_hits[index] = hit;
  if (state.last_hit != 0u) {
    shadow_tint_hits[state.last_hit - 1u].identity.w = index + 1u;
  }
  else {
    state.first_hit = index + 1u;
  }
  state.last_hit = index + 1u;
  state.segment_visibility = float3(1.0f, 1.0f, 1.0f);
  state.segment_self = float3(0.0f, 0.0f, 0.0f);
  state.segment_events = 0u;
}

void tint_ray_finish(inout TintRayState state,
                     float4 fallback,
                     float3 upper_visibility,
                     uint receiver_id,
                     uint events,
                     bool classify_overlap)
{
  if (!state.active || state.first_hit == 0u || state.overflow ||
      (receiver_id == SHADOW_UNKNOWN_RECEIVER_ID && all(upper_visibility == float3(0.0f, 0.0f, 0.0f))))
  {
    return;
  }
  ShadowTintRay ray;
  ray.range = uint4(state.first_hit,
                    uint(state.sample_count),
                    uint(events == 5u),
                    state.segment_events | (classify_overlap ? 8u : 0u));
  ray.tail_visibility = float4(state.segment_visibility, 0.0f);
  ray.tail_self = float4(state.segment_self, 0.0f);
  ray.fallback = fallback;
  shadow_tint_rays[state.ray_index] = ray;
}

float4 sample_surface_atlas_trans(MaterialRecord mat, uint tri_bits, float2 bary, bool front)
{
  uint edge = mat.surface_grid.y;
  uint tri_id = tri_bits & 0x7FFFFFFFu;
  uint sides = ((mat.surface_grid.z & PT_SURFACE_TWO_SIDED) != 0u) ? 2u : 1u;
  uint side = (!front && sides == 2u) ? 1u : 0u;
  float2 c = float2(bary.x, bary.y) * float(edge - 1u);
  uint i = min(uint(c.x), edge - 1u);
  uint j = min(uint(c.y), edge - 1u);
  uint idx = mat.surface_grid.x + (tri_id * sides + side) * (edge * edge) + j * edge + i;
  uint4 packed = surface_samples[idx];
  return float4(unpack_half2(packed.x).xy, unpack_half2(packed.y).xy);
}

float4 trace_shadow_visibility(float3 origin,
                               float3 direction,
                               float tmin,
                               float tmax,
                               uint2 membership,
                               float transparency,
                               float color_intensity,
                               uint receiver_id,
                               bool include_overlap,
                               inout float overlap,
                               inout TintRayState tint_state,
                               PTShadowPassHeader hdr)
{
  bool restricted = any(membership != uint2(0xFFFFFFFFu, 0xFFFFFFFFu));
  bool has_trans = (hdr.options.y & PT_SH_OPT_TRANSPARENT) != 0u;
  bool capture_tint = tint_state.active;

  /* Fast opaque path: single hardware ray query loop with zero material fetches. */
  if (!restricted && !has_trans && !capture_tint) {
    bool classify = receiver_id != SHADOW_UNKNOWN_RECEIVER_ID;
    uint flags = RAY_FLAG_FORCE_OPAQUE | (classify ? 0u : RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH);
    bool self = false;
    while (tmin < tmax) {
      RayDesc ray;
      ray.Origin = origin;
      ray.Direction = direction;
      ray.TMin = tmin;
      ray.TMax = tmax;
      RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
      q.TraceRayInline(scene_as, flags, 0x03u, ray);
      while (q.Proceed()) {
      }
      if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
        return self ? float4(0.0f, 0.0f, 0.0f, 1.0f) : float4(1.0f, 1.0f, 1.0f, 0.0f);
      }
      uint iid = q.CommittedInstanceID();
      if (!classify || iid >= hdr.options.z || instance_buf[iid].flags != receiver_id) {
        overlap += float(self);
        return float4(0.0f, 0.0f, 0.0f, float(self));
      }
      self = true;
      if (!include_overlap) {
        break;
      }
      tmin = shadow_ray_after_hit(q.CommittedRayT());
    }
    return self ? float4(0.0f, 0.0f, 0.0f, 1.0f) : float4(1.0f, 1.0f, 1.0f, 0.0f);
  }

  float3 visibility = float3(1.0f, 1.0f, 1.0f);
  float3 upper_visibility = float3(1.0f, 1.0f, 1.0f);
  float self_shadow = 0.0f;
  bool transmitted = false;
  uint events = 0u;
  uint max_steps = capture_tint ? 64u : 32u;

  bool split_fast = !restricted;
  bool opaque_hit = false;
  bool opaque_self = false;
  float trans_tmax = tmax;
  if (split_fast) {
    RayDesc oray;
    oray.Origin = origin;
    oray.Direction = direction;
    oray.TMin = tmin;
    oray.TMax = tmax;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> oq;
    oq.TraceRayInline(scene_as, RAY_FLAG_FORCE_OPAQUE, 0x01u, oray);
    while (oq.Proceed()) {
    }
    if (oq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
      uint oiid = oq.CommittedInstanceID();
      opaque_self = (receiver_id != SHADOW_UNKNOWN_RECEIVER_ID &&
                     oiid < hdr.options.z && instance_buf[oiid].flags == receiver_id);
      if (opaque_self && include_overlap) {
        /* Need exact ordering past self-blocker for cast-overlap; use full 0x03u walk. */
        split_fast = false;
      }
      else {
        opaque_hit = true;
        trans_tmax = oq.CommittedRayT();
      }
    }
  }

  uint loop_mask = split_fast ? 0x02u : 0x03u;
  float loop_tmax = split_fast ? trans_tmax : tmax;
  bool extinguished = false;

  for (uint step = 0u; step < max_steps && tmin < loop_tmax; step++) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = tmin;
    ray.TMax = loop_tmax;
    /* Non-casters have both shadow bits cleared in the TLAS. Only shadow linking
     * needs a candidate callback. Use closest-hit traversal otherwise, then evaluate
     * alpha, tint, face exclusions and self/cast in the same ordered walk below. */
    RayQuery<RAY_FLAG_NONE> q;
    uint flags = restricted ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_FORCE_OPAQUE;
    q.TraceRayInline(scene_as, flags, loop_mask, ray);
    while (q.Proceed()) {
      if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
        uint cid = q.CandidateInstanceID();
        if (cid < hdr.options.z) {
          InstanceRecord cinst = instance_buf[cid];
          if (cinst.flags != 0xFFFFFFFFu &&
              shadow_link_includes(cinst.blocker_shadow_set & 0xFFu, membership))
          {
            q.CommitNonOpaqueTriangleHit();
          }
        }
      }
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
      break;
    }

    uint iid = q.CommittedInstanceID();
    uint pidx = q.CommittedPrimitiveIndex();
    float2 bary = q.CommittedTriangleBarycentrics();
    bool front_facing = q.CommittedTriangleFrontFace();
    tmin = shadow_ray_after_hit(q.CommittedRayT());
    if (iid >= hdr.options.z) {
      visibility = float3(0.0f, 0.0f, 0.0f);
      extinguished = true;
      break;
    }
    InstanceRecord inst = instance_buf[iid];
    bool self_hit = (receiver_id != SHADOW_UNKNOWN_RECEIVER_ID && inst.flags == receiver_id);
    bool is_shell = (inst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) != 0u;

    /* Opaque instance (mask bit 0) hits exit immediately on first solid blocker. */
    if ((inst.visibility_mask & 0x01u) != 0u) {
      float3 next_vis = float3(0.0f, 0.0f, 0.0f);
      uint ev = include_overlap ? hwrt_shadow_event(next_vis, self_hit, true) : 0u;
      events = hwrt_shadow_append(events, ev);
      if (self_hit) {
        self_shadow += dot(visibility, SHADOW_LUMA);
      }
      visibility = next_vis;
      if (capture_tint) {
        tint_state.segment_events = hwrt_shadow_append(tint_state.segment_events, ev);
        if (self_hit) {
          tint_state.segment_self += tint_state.segment_visibility;
        }
        tint_state.segment_visibility = float3(0.0f, 0.0f, 0.0f);
        upper_visibility = float3(0.0f, 0.0f, 0.0f);
        if (include_overlap && (events == 1u || (tint_state.first_hit != 0u && (events & 4u) == 0u))) {
          continue;
        }
        extinguished = true;
        break;
      }
      if (events != 1u) {
        extinguished = true;
        break;
      }
      continue;
    }

    uint pid = is_shell ? 0u : (inst.primitive_offset + pidx);
    if (!is_shell && pid >= hdr.options.w) {
      visibility = float3(0.0f, 0.0f, 0.0f);
      extinguished = true;
      break;
    }
    PrimitiveRecord prim;
    uint mat_idx = inst.material_offset;
    uint replay_prim = pidx;
    if (!is_shell) {
      prim = primitive_buf[pid];
      mat_idx = inst.material_offset + prim.material_id;
      replay_prim = prim.material_triangle_and_sign & 0x7FFFFFFFu;
    }
    MaterialRecord mat = material_buf[mat_idx];
    bool material_alpha = (mat.flags & PT_MAT_FLAG_SHADOW_MATERIAL_ALPHA) != 0u;
    bool replay_tint = (mat.flags & PT_MAT_FLAG_SHADOW_REPLAY_TINT) != 0u;
    uint replay_entry = capture_tint ? shadow_replay_map[mat_idx] : 0xFFFFFFFFu;
    bool has_replay = capture_tint && (replay_entry != 0xFFFFFFFFu) && (material_alpha || replay_tint);

    float mt = clamp(mat.params.z, 0.0f, 1.0f);
    float ma = clamp(mat.extra_params.w, 0.0f, 1.0f);
    float3 base_c = mat.base_color.rgb;
    bool has_alpha_tex = !is_shell && (mat.tex_indices1.y >= 0);
    if (!is_shell && !material_alpha &&
        (mat.tex_indices0.x >= 0 || has_alpha_tex || mat.tex_indices1.z >= 0))
    {
      TriAuxRecord ta = tri_aux_buf[pid];
      float3 b3 = float3(1.0f - bary.x - bary.y, bary.x, bary.y);
      float2 suv = transform_uv(ta.uv0 * b3.x + ta.uv1 * b3.y + ta.uv2 * b3.z, mat.tex_uv_st, mat.tex_uv_rot);
      if (mat.tex_indices0.x >= 0) {
        float4 btex = sample_mat_tex(mat.tex_indices0.x, suv);
        base_c = saturate(btex.rgb * mat.tex_tint.rgb);
        if (!has_alpha_tex && ((mat.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u) &&
            ((mat.surface_grid.z & PT_SURFACE_ALPHA) == 0u))
        {
          ma *= btex.a;
        }
      }
      if (has_alpha_tex) {
        float4 atex = sample_mat_tex(mat.tex_indices1.y, suv);
        ma = saturate(pick_channel(atex, (mat.tex_indices1.w >> 8u) & 0xFu));
      }
      if (mat.tex_indices1.z >= 0) {
        float4 ttex = sample_mat_tex(mat.tex_indices1.z, suv);
        mt = saturate(pick_channel(ttex, (mat.tex_indices1.w >> 12u) & 0xFu));
      }
    }
    bool cutout = has_alpha_tex || ((mat.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u && mt <= 1.0e-4f);
    bool opaque_eligible = (mt <= 1.0e-4f);
    bool is_opaque_slot = (mat.flags & PT_MAT_FLAG_TRANSPARENT_SHADOW) == 0u;
    float eff_strength = (transmitted && !cutout) ? 1.0f : transparency;
    float uncovered = 0.0f;
    float tint_weight = 0.0f;
    float3 through = float3(0.0f, 0.0f, 0.0f);
    if (material_alpha) {
      through = float3(1.0f, 1.0f, 1.0f);
      tint_weight = -1.0f - eff_strength;
    }
    else if (!is_opaque_slot) {
      float f_frac = max(mt * (1.0f - clamp(mat.params.y, 0.0f, 1.0f)), 1.0f - (cutout ? 1.0f : ma));
      float f_loss = 1.0f;
      if (mt > 0.25f && (mat.flags & PT_MAT_FLAG_THIN_WALLED) == 0u) {
        float bend = clamp((max(mat.params.w, 1.0f) - 1.0f) * 3.0f, 0.0f, 1.0f) *
                     (1.0f - smoothstep(0.05f, 0.35f, clamp(mat.params.x, 0.0f, 1.0f)));
        f_loss = lerp(1.0f, 0.55f, bend);
      }
      float weight = f_frac * f_loss * eff_strength * (cutout ? ma : 1.0f);
      uncovered = (cutout ? (1.0f - ma) : 0.0f) + weight * (1.0f - f_frac);
      tint_weight = weight * f_frac;
      through = float3(uncovered, uncovered, uncovered) + tint_weight * clamp(base_c, 0.0f, 1.0f);
      transmitted = transmitted || !cutout;
    }
    float3 next_vis = visibility * through;
    uint ev = include_overlap ? hwrt_shadow_event(through, self_hit, opaque_eligible) : 0u;
    events = hwrt_shadow_append(events, ev);
    if (self_hit) {
      self_shadow += dot(visibility - next_vis, SHADOW_LUMA);
    }
    visibility = next_vis;
    if (capture_tint) {
      bool dynamic_tint = has_replay && (material_alpha || (tint_weight > 0.0f && replay_tint));
      if (dynamic_tint) {
        tint_ray_record(tint_state,
                        replay_entry,
                        replay_prim,
                        bary,
                        front_facing,
                        origin,
                        through,
                        uncovered,
                        material_alpha ? (-1.0f - eff_strength) : tint_weight,
                        self_hit,
                        opaque_eligible);
        upper_visibility *= material_alpha ? float3(1.0f, 1.0f, 1.0f) :
                                             float3(uncovered + tint_weight, uncovered + tint_weight, uncovered + tint_weight);
      }
      else {
        tint_state.segment_events = hwrt_shadow_append(tint_state.segment_events, ev);
        float3 next_seg = tint_state.segment_visibility * through;
        if (self_hit) {
          tint_state.segment_self += tint_state.segment_visibility - next_seg;
        }
        tint_state.segment_visibility = next_seg;
        upper_visibility *= through;
      }
      if (include_overlap && (events == 1u || (tint_state.first_hit != 0u && (events & 4u) == 0u))) {
        continue;
      }
      if (hwrt_shadow_extinguished(upper_visibility)) {
        extinguished = true;
        break;
      }
    }
    else if (events != 1u && hwrt_shadow_extinguished(visibility)) {
      extinguished = true;
      break;
    }
  }
  if (split_fast && opaque_hit && !extinguished) {
    float3 next_vis = float3(0.0f, 0.0f, 0.0f);
    uint ev = include_overlap ? hwrt_shadow_event(next_vis, opaque_self, true) : 0u;
    events = hwrt_shadow_append(events, ev);
    if (opaque_self) {
      self_shadow += dot(visibility, SHADOW_LUMA);
    }
    visibility = next_vis;
    if (capture_tint) {
      tint_state.segment_events = hwrt_shadow_append(tint_state.segment_events, ev);
      if (opaque_self) {
        tint_state.segment_self += tint_state.segment_visibility;
      }
      tint_state.segment_visibility = float3(0.0f, 0.0f, 0.0f);
      upper_visibility = float3(0.0f, 0.0f, 0.0f);
    }
  }
  overlap += float(events == 5u);
  float4 result = float4(hwrt_shadow_apply_color_transmission(visibility, color_intensity), self_shadow);
  if (capture_tint) {
    tint_ray_finish(tint_state, result, upper_visibility, receiver_id, events, include_overlap);
  }
  return result;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID)
{
  PTShadowPassHeader hdr = shadow_header_buf[0];
  int light_idx = int(gid.z);
  if (light_idx >= hdr.resolution_receiver.w) {
    return;
  }
  PTShadowLightRecord light = shadow_lights_buf[light_idx];
  int2 local = int2(gid.xy);
  bool capture_tint = (hdr.options.y & PT_SH_OPT_CAPTURE_TINT) != 0u;
  TintRayState tint_state;
  tint_state.active = capture_tint;
  tint_state.pixel_index = 0u;
  tint_state.ray_index = 0u;
  tint_state.first_hit = 0u;
  tint_state.last_hit = 0u;
  tint_state.sample_count = 1;
  tint_state.capacity = hdr.tint_params.x;
  tint_state.overflow = false;
  tint_state.segment_events = 0u;
  tint_state.segment_visibility = float3(1.0f, 1.0f, 1.0f);
  tint_state.segment_self = float3(0.0f, 0.0f, 0.0f);
  int2 tid;
  if (capture_tint) {
    int4 rect = (hdr.tint_params.y != 0u) ? shadow_tint_bounds_buf[0] : hdr.tint_rect;
    if (any(local >= rect.zw)) {
      return;
    }
    tid = rect.xy + local;
    tint_state.pixel_index = uint(local.y * rect.z + local.x) * hdr.tint_params.z;
    for (uint i = 0u; i < hdr.tint_params.z; i++) {
      shadow_tint_rays[tint_state.pixel_index + i].range.x = 0u;
    }
  }
  else {
    if (any(local >= light.receiver_rect.zw)) {
      return;
    }
    tid = light.receiver_rect.xy + local;
  }
  if ((hdr.options.y & PT_SH_OPT_LAYER_MASK) != 0u) {
    if (receiver_mask_tx.Load(int3(tid, 0)) < 0.5f) {
      return;
    }
  }
  int shadow_layer = light.layer_type_slot_pad.x;
  bool is_sun = (light.layer_type_slot_pad.y == 0);
  int receiver_source = hdr.resolution_receiver.z;
  bool hit_receiver = (receiver_source == 3);

  float reverse_depth = receiver_depth(tid, hdr);
  float depth = 1.0f - reverse_depth;
  float3 hit_normal = hit_receiver ? prepass_normal_tx.Load(int3(tid, 0)).xyz : float3(0.0f, 0.0f, 0.0f);
  if (hit_receiver ? !(dot(hit_normal, hit_normal) > 1.0e-10f) : !depth_is_valid(depth)) {
    if (is_sun) {
      shadow_visibility_img[int3(tid, shadow_layer)] = float4(1.0f, 1.0f, 1.0f, 1.0f);
    }
    return;
  }
  if ((hdr.options.y & PT_SH_OPT_RECEIVER_MASK) != 0u) {
    if (prepass_normal_tx.Load(int3(tid, 0)).a < 0.5f) {
      return;
    }
  }

  float3 P = hit_receiver ? depth_tx.Load(int3(tid, 0)).xyz : point_screen_to_world(tid, depth, hdr);
  float3 sun_dir = light.dir_or_pos_radius.xyz;
  if (is_sun && light.layer_type_slot_pad.z >= 0) {
    int off = light.layer_type_slot_pad.z;
    float3 wd = float3(world_sunlight_dir_buf[off], world_sunlight_dir_buf[off + 1], world_sunlight_dir_buf[off + 2]);
    if (dot(wd, wd) > 1.0e-10f) {
      sun_dir = normalize(wd);
    }
  }
  if (!is_sun) {
    float influence = light.shadow_offset_infl.w;
    float3 from_light = P - light.dir_or_pos_radius.xyz;
    if (influence > 0.0f && dot(from_light, from_light) > influence * influence) {
      return;
    }
  }
  float3 light_center = light.dir_or_pos_radius.xyz + light.shadow_offset_infl.xyz;
  float3 hint_L = is_sun ? sun_dir : (light_center - P);
  float hint_dist = length(hint_L);
  if (!is_sun && !(hint_dist > 1.0e-5f)) {
    return;
  }
  if (!is_sun) {
    hint_L /= hint_dist;
  }

  float3 N = float3(0.0f, 0.0f, 0.0f);
  if (hit_receiver) {
    N = normalize(hit_normal);
  }
  else if (receiver_source != 0 || !load_gbuffer_receiver_normal(tid, N)) {
    N = estimate_world_normal(tid, depth, hint_L, hdr);
  }
  if (dot(N, N) < 1.0e-10f) {
    N = hint_L;
  }

  float3 cam_pos = hdr.viewinv_c3.xyz;
  float3 to_recv = P - cam_pos;
  float recv_dist = max(length(to_recv), 1.0e-6f);
  bool is_ortho = (hdr.wininv_c2.w == 0.0f);
  float3 toward_cam = is_ortho ? normalize(hdr.viewinv_c2.xyz) : (-to_recv / recv_dist);
  N = (hit_receiver || dot(N, toward_cam) >= 0.0f) ? N : -N;
  float pos_scale = max(max(abs(P.x), abs(P.y)), abs(P.z));
  float normal_bias = max(max(pos_scale, recv_dist) * 1.25e-6f, 1.0e-7f);
  float3 P_corr = hit_receiver ? P : point_screen_to_world(tid, shadow_receiver_front_depth(reverse_depth, is_ortho), hdr);
  float3 unshifted_origin = P_corr + N * normal_bias;

  float max_cutoff = hdr.shadow_params.w;
  float3 smooth_N = hit_receiver ? N :
                    (receiver_source == 0 ? unpack_gbuf_normal(gbuf_normal_tx.Load(int4(tid, 0, 0)).xy) :
                                            prepass_shadow_smooth_normal(tid, receiver_source, N));
  TerminatorReceiver receiver = terminator_none();
  if (max_cutoff > 0.0f && !hit_receiver) {
    float margin = max_cutoff + 0.25f + (is_sun ? 2.0f * sin(0.5f * light.dir_or_pos_radius.w) : 0.0f);
    if (min(dot(N, hint_L), dot(smooth_N, hint_L)) < margin) {
      float rec_dist = max(normal_bias * 16.0f, length(P_corr - P) * 2.0f);
      receiver = terminator_raster_receiver(P, toward_cam, rec_dist, hdr);
    }
  }

  uint type = uint(light.layer_type_slot_pad.y);
  bool is_area = (type >= LIGHT_RECT);
  bool is_soft = is_sun ? (light.dir_or_pos_radius.w > 1.0e-6f) :
                          (is_area ? (max(light.x_axis_size_x.w, light.y_axis_size_y.w) > 1.0e-6f) :
                                     (light.dir_or_pos_radius.w > 1.0e-6f));
  int sample_count = is_soft ? max(int(hdr.shadow_params.x), 1) : 1;
  float color_intensity = clamp(hdr.shadow_params.y, 0.0f, 1.0f);
  float transparency = hdr.shadow_params.z;

  uint packed_receiver = ((hdr.options.y & (PT_SH_OPT_CLASSIFY | PT_SH_OPT_OVERLAP)) != 0u) ?
                             receiver_id_tx.Load(int3(tid, 0)).r :
                             SHADOW_UNKNOWN_RECEIVER_ID;
  uint receiver_id = (packed_receiver == SHADOW_UNKNOWN_RECEIVER_ID) ?
                         packed_receiver :
                         (packed_receiver & ~SHADOW_CAST_OVERLAP_BIT);
  bool include_overlap = ((hdr.options.y & PT_SH_OPT_OVERLAP) != 0u) &&
                         (receiver_id != SHADOW_UNKNOWN_RECEIVER_ID) &&
                         (hit_receiver || (packed_receiver & SHADOW_CAST_OVERLAP_BIT) != 0u);
  uint2 sample_pixel = uint2(tid);
  if (hit_receiver) {
    uint4 identity = receiver_id_tx.Load(int3(tid, 0));
    if (identity.y == 0xFFFFFFFFu) {
      sample_pixel = identity.zw;
    }
  }

  float sun_radius = is_sun ? tan(light.dir_or_pos_radius.w) : 0.0f;
  bool soft_term_enabled = ((hdr.options.y & PT_SH_OPT_SOFT_TERMINATOR) != 0u) &&
                           is_sun && (light.dir_or_pos_radius.w > 0.04f);
  bool smooth_recv = soft_term_enabled && receiver.cutoff > 0.0f &&
                     dot(receiver.Ns, receiver.Ng) > 0.8f;
  float hemi_cut = smooth_recv ? sun_disk_cut(dot(sun_dir, receiver.Ng), sun_radius) : -1.0f;
  bool cond_sun = smooth_recv && hemi_cut < 0.9999f;
  float facet_cov = cond_sun ? (1.0f - sun_disk_cdf(hemi_cut)) : 1.0f;
  float smooth_cov = cond_sun ? (1.0f - sun_disk_cdf(sun_disk_cut(dot(sun_dir, receiver.Ns), sun_radius))) : 1.0f;
  float recv_cov = lerp(facet_cov, smooth_cov, smoothstep(0.0f, 0.007f, facet_cov));

  float4 visibility = float4(0.0f, 0.0f, 0.0f, 0.0f);
  float overlap = 0.0f;
  for (int s = 0; s < sample_count; s++) {
    if (capture_tint) {
      tint_ray_init(tint_state, s, sample_count);
    }
    float3 sample_dir;
    float ray_tmax = 100000.0f;
    float3 origin = unshifted_origin;
    if (is_sun) {
      float2 uv = shadow_random(sample_pixel, s, shadow_layer, hdr.options.x, sample_count);
      sample_dir = sample_sun_direction(sun_dir, sun_radius, uv);
      if (cond_sun && hemi_cut > -1.0f && recv_cov > 0.0f) {
        sample_dir = sample_sun_above_receiver(sun_dir, receiver.Ng, sun_radius, hemi_cut, sample_dir);
      }
      origin = unshifted_origin + terminator_shadow_offset(receiver, unshifted_origin, sample_dir, normal_bias);
    }
    else {
      float3 target = sample_local_target(light, sample_pixel, s, hdr.options.x, sample_count, P);
      float3 L = target - unshifted_origin;
      float dist = length(L);
      if (!(dist > 1.0e-5f)) {
        visibility += float4(1.0f, 1.0f, 1.0f, 0.0f);
        continue;
      }
      sample_dir = L / dist;
      ray_tmax = dist;
      float3 off = terminator_shadow_offset(receiver, unshifted_origin, sample_dir, normal_bias);
      origin = unshifted_origin + off;
      if (dot(off, off) > 0.0f) {
        L = target - origin;
        ray_tmax = length(L);
        if (!(ray_tmax > 1.0e-5f)) {
          visibility += float4(1.0f, 1.0f, 1.0f, 0.0f);
          continue;
        }
        sample_dir = L / ray_tmax;
      }
    }
    visibility += trace_shadow_visibility(
        origin, sample_dir, 0.0f, ray_tmax, light.link_mask_pad.xy,
        transparency, color_intensity, receiver_id, include_overlap, overlap, tint_state, hdr);
  }
  visibility /= float(sample_count);
  if (is_sun && cond_sun) {
    visibility = lerp(float4(0.0f, 0.0f, 0.0f, 1.0f), visibility, recv_cov);
  }
  shadow_visibility_img[int3(tid, shadow_layer)] = visibility;
  if (include_overlap && overlap > 0.0f) {
    shadow_overlap_img[int3(tid, shadow_layer)] = shadow_encode_overlap(overlap, sample_count);
  }
}
