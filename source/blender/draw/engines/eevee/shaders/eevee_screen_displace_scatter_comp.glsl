/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_screen_displace_scatter)

#define background_id 0x7fffffffu
#define MAX_TRI_BBOX_SPAN 40
#define MIN_STRETCH_CAP 8.0f
#define MAX_STRETCH_CAP 32.0f

bool on_screen(int2 p, int2 extent)
{
  return all(greaterThanEqual(p, int2(0))) && all(lessThan(p, extent));
}

uint owner_at(int2 p)
{
  return texelFetch(instance_tx, p, 0).x & background_id;
}

bool in_front(float depth, float other_depth)
{
  return depth > other_depth + max(1e-7f, other_depth * 1e-5f);
}

bool depth_continuous(float a, float b)
{
  return abs(a - b) <= max(a, b) * 0.02f + 1e-4f;
}

/* Pack winning displaced cell into 32 bits for portable atomicMax:
 * - Bits 31..17 (15 bits): monotonic log reverse-Z key in [1..32767] (0 reserved for empty).
 *   IEEE-754 float in [0, 1] has max bits 0x3F800000; >> 15 maps to [0..32512] <= 32767.
 * - Bit 16 (1 bit): is_quad (1 = full interior micro-quad, 0 = silhouette edge splat).
 * - Bits 15..8 (8 bits): dx + 128, where dx = q_cell.x - p.x in [-128..127].
 * - Bits 7..0 (8 bits): dy + 128, where dy = q_cell.y - p.y in [-128..127]. */
bool pack_warp(float z, bool is_quad, int2 delta, out uint out_packed)
{
  out_packed = 0u;
  if (abs(delta.x) > 127 || abs(delta.y) > 127 || delta.x == -128 || delta.y == -128) {
    return false;
  }
  uint z_bits = floatBitsToUint(clamp(z, 0.0f, 1.0f));
  uint z_key = clamp(z_bits >> 15u, 1u, 32767u);
  uint qbit = is_quad ? 1u : 0u;
  uint dx = uint(delta.x + 128);
  uint dy = uint(delta.y + 128);
  out_packed = (z_key << 17u) | (qbit << 16u) | (dx << 8u) | dy;
  return true;
}

bool is_occluded(int2 p, uint src_owner, float src_z, bool depth_occ)
{
  if (!depth_occ) {
    return false;
  }
  uint dest_owner = owner_at(p);
  if (dest_owner == background_id || dest_owner == src_owner) {
    return false;
  }
  float4 dest_field = texelFetch(displacement_tx, p, 0);
  if (dest_field.z > 0.0f && any(notEqual(dest_field.xy, float2(0.0f)))) {
    /* Foreground pixel displaced away; let depth-sorted scatter resolve who wins. */
    return false;
  }
  float dest_depth = texelFetch(depth_tx, p, 0).x;
  return in_front(dest_depth, src_z);
}

bool edge_vec_ok(float2 a, float2 b, float limit)
{
  float2 d = a - b;
  float cap = clamp(limit, MIN_STRETCH_CAP, MAX_STRETCH_CAP);
  return dot(d, d) <= (cap * cap);
}

bool valid_quad_cell(int2 q, int2 extent, out float2 w00, out float2 w10, out float2 w01, out float2 w11,
                     out float z00, out float z10, out float z01, out float z11, out uint owner, out bool depth_occ)
{
  w00 = w10 = w01 = w11 = float2(0.0f);
  z00 = z10 = z01 = z11 = 0.0f;
  owner = background_id;
  depth_occ = false;
  if (!on_screen(q, extent) || !on_screen(q + int2(1, 1), extent)) {
    return false;
  }
  owner = owner_at(q);
  if (owner == background_id) {
    return false;
  }
  if (owner_at(q + int2(1, 0)) != owner || owner_at(q + int2(0, 1)) != owner ||
      owner_at(q + int2(1, 1)) != owner)
  {
    return false;
  }
  float4 f00 = texelFetch(displacement_tx, q, 0);
  float4 f10 = texelFetch(displacement_tx, q + int2(1, 0), 0);
  float4 f01 = texelFetch(displacement_tx, q + int2(0, 1), 0);
  float4 f11 = texelFetch(displacement_tx, q + int2(1, 1), 0);
  if (f00.z <= 0.0f || f10.z <= 0.0f || f01.z <= 0.0f || f11.z <= 0.0f) {
    return false;
  }
  if (all(equal(f00.xy, float2(0.0f))) && all(equal(f10.xy, float2(0.0f))) &&
      all(equal(f01.xy, float2(0.0f))) && all(equal(f11.xy, float2(0.0f))))
  {
    return false;
  }
  z00 = texelFetch(depth_tx, q, 0).x;
  z10 = texelFetch(depth_tx, q + int2(1, 0), 0).x;
  z01 = texelFetch(depth_tx, q + int2(0, 1), 0).x;
  z11 = texelFetch(depth_tx, q + int2(1, 1), 0).x;
  if (!depth_continuous(z00, z10) || !depth_continuous(z00, z01) || !depth_continuous(z00, z11) ||
      !depth_continuous(z10, z11) || !depth_continuous(z01, z11))
  {
    return false;
  }
  if (!edge_vec_ok(f00.xy, f10.xy, max(abs(f00.z), abs(f10.z))) ||
      !edge_vec_ok(f00.xy, f01.xy, max(abs(f00.z), abs(f01.z))) ||
      !edge_vec_ok(f10.xy, f11.xy, max(abs(f10.z), abs(f11.z))) ||
      !edge_vec_ok(f01.xy, f11.xy, max(abs(f01.z), abs(f11.z))))
  {
    return false;
  }
  w00 = float2(q) + f00.xy;
  w10 = float2(q + int2(1, 0)) + f10.xy;
  w01 = float2(q + int2(0, 1)) + f01.xy;
  w11 = float2(q + int2(1, 1)) + f11.xy;
  depth_occ = (f00.w > 0.0f) || (f10.w > 0.0f) || (f01.w > 0.0f) || (f11.w > 0.0f);
  return true;
}

float tri_edge(float2 a, float2 b, float2 p)
{
  return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

bool point_in_tri_signed(float2 a, float2 b, float2 c, float2 p, out float3 bary)
{
  float area = tri_edge(a, b, c);
  if (abs(area) < 1e-5f) {
    bary = float3(0.0f);
    return false;
  }
  float inv_a = 1.0f / area;
  float w0 = tri_edge(b, c, p) * inv_a;
  float w1 = tri_edge(c, a, p) * inv_a;
  float w2 = tri_edge(a, b, p) * inv_a;
  const float eps = -1e-3f;
  if (w0 >= eps && w1 >= eps && w2 >= eps) {
    bary = float3(w0, w1, w2);
    return true;
  }
  bary = float3(0.0f);
  return false;
}

void raster_tri(int2 q, float2 a, float2 b, float2 c, float za, float zb, float zc,
                uint owner, bool depth_occ, int2 extent)
{
  float2 fmin = min(a, min(b, c));
  float2 fmax = max(a, max(b, c));
  int2 pmin = max(int2(floor(fmin)), int2(0));
  int2 pmax = min(int2(ceil(fmax)), extent - 1);
  /* Skip degenerate/extreme triangles exceeding the legal displacement span; boundary 2x2 splat
   * handles discontinuities cleanly without cropping to a bogus center 10x10 patch. */
  int2 psize = pmax - pmin + 1;
  if (psize.x <= 0 || psize.y <= 0 || psize.x > MAX_TRI_BBOX_SPAN || psize.y > MAX_TRI_BBOX_SPAN) {
    return;
  }
  for (int py = pmin.y; py <= pmax.y; py++) {
    for (int px = pmin.x; px <= pmax.x; px++) {
      int2 p = int2(px, py);
      float3 bary;
      if (point_in_tri_signed(a, b, c, float2(p), bary)) {
        float z_p = za * bary.x + zb * bary.y + zc * bary.z;
        uint packed_warp;
        if (!is_occluded(p, owner, z_p, depth_occ) && pack_warp(z_p, true, q - p, packed_warp)) {
          imageAtomicMax(warped_img, p, packed_warp);
        }
      }
    }
  }
}

bool is_boundary_pixel(int2 q, uint owner, float z0, float2 d0, float r0, int2 extent)
{
  const int2 dirs[4] = int2[4](int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1));
  for (int i = 0; i < 4; i++) {
    int2 n = q + dirs[i];
    if (!on_screen(n, extent) || owner_at(n) != owner) {
      return true;
    }
    float4 nf = texelFetch(displacement_tx, n, 0);
    if (nf.z <= 0.0f) {
      return true;
    }
    float nz = texelFetch(depth_tx, n, 0).x;
    if (!depth_continuous(z0, nz) || !edge_vec_ok(d0, nf.xy, max(abs(r0), abs(nf.z)))) {
      return true;
    }
  }
  return false;
}

void main()
{
  int2 extent = textureSize(displacement_tx, 0);
  int2 q = int2(gl_GlobalInvocationID.xy);
  if (!on_screen(q, extent)) {
    return;
  }

  /* 1. Continuous interior 2x2 micro-quad forward scatter. */
  float2 w00, w10, w01, w11;
  float z00, z10, z01, z11;
  uint q_owner;
  bool q_occ;
  if (valid_quad_cell(q, extent, w00, w10, w01, w11, z00, z10, z01, z11, q_owner, q_occ)) {
    raster_tri(q, w00, w10, w11, z00, z10, z11, q_owner, q_occ, extent);
    raster_tri(q, w00, w11, w01, z00, z11, z01, q_owner, q_occ, extent);
  }

  /* 2. Silhouette / depth-cliff / high-gradient boundary 2x2 splat for crisp sub-pixel AA. */
  float4 field = texelFetch(displacement_tx, q, 0);
  if (field.z <= 0.0f || all(equal(field.xy, float2(0.0f)))) {
    return;
  }
  uint owner = owner_at(q);
  if (owner == background_id) {
    return;
  }
  float z0 = texelFetch(depth_tx, q, 0).x;
  if (!is_boundary_pixel(q, owner, z0, field.xy, field.z, extent)) {
    return;
  }
  bool depth_occ = (field.w > 0.0f);
  float2 c = float2(q) + field.xy;
  int2 base = int2(floor(c));
  for (int dy = 0; dy <= 1; dy++) {
    for (int dx = 0; dx <= 1; dx++) {
      int2 p = base + int2(dx, dy);
      uint packed_warp;
      if (on_screen(p, extent) && !is_occluded(p, owner, z0, depth_occ) &&
          pack_warp(z0, false, q - p, packed_warp))
      {
        imageAtomicMax(warped_img, p, packed_warp);
      }
    }
  }
}
