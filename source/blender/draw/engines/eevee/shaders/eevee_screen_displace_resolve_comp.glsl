/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_screen_displace_resolve)

#define background_id 0x7fffffffu

bool on_screen(int2 p, int2 extent)
{
  return all(greaterThanEqual(p, int2(0))) && all(lessThan(p, extent));
}

uint owner_at(int2 p)
{
  /* Ignore the hardware shadow overlap bit. The remaining bits identify the draw instance. */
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

void unpack_warp(uint entry, out uint z_key, out bool is_quad, out int2 delta)
{
  z_key = entry >> 17u;
  is_quad = ((entry >> 16u) & 1u) != 0u;
  int dx = int((entry >> 8u) & 0xffu) - 128;
  int dy = int(entry & 0xffu) - 128;
  delta = int2(dx, dy);
}

/* Sample in pixel-center coordinates. Normalize within one instance, retaining the fraction
 * covered by that instance for silhouette antialiasing. Combined alpha is transmittance. */
float4 sample_owner(float2 q, uint owner, int2 extent, out float coverage)
{
  int2 base = int2(floor(q));
  float2 f = fract(q);
  float4 color = float4(0.0f);
  coverage = 0.0f;
  for (int i = 0; i < 4; i++) {
    int2 offset = int2(i & 1, i >> 1);
    float2 w = mix(1.0f - f, f, float2(offset));
    float weight = w.x * w.y;
    int2 tap = base + offset;
    if (weight > 0.0f && on_screen(tap, extent) && owner_at(tap) == owner) {
      color += weight * texelFetch(color_tx, tap, 0);
      coverage += weight;
    }
  }
  return color / max(coverage, 1e-8f);
}

float4 fill_background(int2 p, float4 field, uint owner, float depth, int2 extent, float4 fallback)
{
  float distance = length(field.xy);
  float2 direction = field.xy / max(distance, 1e-8f);
  /* First try the exact inverse sample. Continue past foreground occluders up to the limit. */
  for (float d = distance; d <= field.z + 0.001f; d += 1.0f) {
    float2 q = float2(p) - direction * d;
    int2 tap = int2(floor(q + 0.5f));
    if (!on_screen(tap, extent)) {
      break;
    }
    uint behind = owner_at(tap);
    if (behind != owner && (behind == background_id || !in_front(texelFetch(depth_tx, tap, 0).x, depth))) {
      float coverage;
      return sample_owner(q, behind, extent, coverage);
    }
  }
  return fallback;
}

float tri_edge(float2 a, float2 b, float2 p)
{
  return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

bool solve_tri_bary(float2 a, float2 b, float2 c, float2 p, out float3 bary)
{
  float area = tri_edge(a, b, c);
  if (abs(area) < 1e-5f) {
    bary = float3(0.0f);
    return false;
  }
  float inv_a = 1.0f / area;
  bary = float3(tri_edge(b, c, p) * inv_a, tri_edge(c, a, p) * inv_a, tri_edge(a, b, p) * inv_a);
  return all(greaterThanEqual(bary, float3(-1e-3f)));
}

/* Reconstruct exact continuous source UV inside a scattered 2x2 micro-quad. */
float2 solve_quad_uv(int2 q_cell, float2 p)
{
  float2 w00 = float2(q_cell) + texelFetch(displacement_tx, q_cell, 0).xy;
  float2 w10 = float2(q_cell + int2(1, 0)) + texelFetch(displacement_tx, q_cell + int2(1, 0), 0).xy;
  float2 w01 = float2(q_cell + int2(0, 1)) + texelFetch(displacement_tx, q_cell + int2(0, 1), 0).xy;
  float2 w11 = float2(q_cell + int2(1, 1)) + texelFetch(displacement_tx, q_cell + int2(1, 1), 0).xy;

  float3 b;
  if (solve_tri_bary(w00, w10, w11, p, b)) {
    return clamp(b.y * float2(1.0f, 0.0f) + b.z * float2(1.0f, 1.0f), float2(0.0f), float2(1.0f));
  }
  if (solve_tri_bary(w00, w11, w01, p, b)) {
    return clamp(b.y * float2(1.0f, 1.0f) + b.z * float2(0.0f, 1.0f), float2(0.0f), float2(1.0f));
  }
  /* Fallback if numerical tie lands slightly outside both triangles. */
  return clamp(p - w00, float2(0.0f), float2(1.0f));
}

/* Fill isolated 1-px cracks created when steep noise gradients split adjacent quads. */
bool try_hole_fill(int2 p, int2 extent, out uint out_packed)
{
  out_packed = 0u;
  const int2 pairs_a[2] = int2[2](int2(-1, 0), int2(0, -1));
  const int2 pairs_b[2] = int2[2](int2(1, 0), int2(0, 1));
  uint best_z = 0u;
  for (int i = 0; i < 2; i++) {
    int2 pa = p + pairs_a[i];
    int2 pb = p + pairs_b[i];
    if (!on_screen(pa, extent) || !on_screen(pb, extent)) {
      continue;
    }
    uint wa = imageLoad(warped_img, pa).x;
    uint wb = imageLoad(warped_img, pb).x;
    if (wa == 0u || wb == 0u) {
      continue;
    }
    uint za, zb;
    bool qa, qb;
    int2 da, db;
    unpack_warp(wa, za, qa, da);
    unpack_warp(wb, zb, qb, db);
    int2 cell_a = pa + da;
    int2 cell_b = pb + db;
    if (!on_screen(cell_a, extent) || !on_screen(cell_b, extent)) {
      continue;
    }
    uint oa = owner_at(cell_a);
    uint ob = owner_at(cell_b);
    if (oa == background_id || oa != ob) {
      continue;
    }
    float depth_a = texelFetch(depth_tx, cell_a, 0).x;
    float depth_b = texelFetch(depth_tx, cell_b, 0).x;
    if (!depth_continuous(depth_a, depth_b)) {
      continue;
    }
    /* Adopt the closer neighbor's source cell with delta adjusted to p. */
    if (za >= zb && za > best_z) {
      int2 nd = cell_a - p;
      if (abs(nd.x) <= 127 && abs(nd.y) <= 127) {
        out_packed = (za << 17u) | ((qa ? 1u : 0u) << 16u) |
                     (uint(nd.x + 128) << 8u) | uint(nd.y + 128);
        best_z = za;
      }
    }
    else if (zb > za && zb > best_z) {
      int2 nd = cell_b - p;
      if (abs(nd.x) <= 127 && abs(nd.y) <= 127) {
        out_packed = (zb << 17u) | ((qb ? 1u : 0u) << 16u) |
                     (uint(nd.x + 128) << 8u) | uint(nd.y + 128);
        best_z = zb;
      }
    }
  }
  return best_z > 0u;
}

void main()
{
  int2 extent = textureSize(color_tx, 0);
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (!on_screen(p, extent)) {
    return;
  }

  uint entry = imageLoad(warped_img, p).x;
  float4 field = texelFetch(displacement_tx, p, 0);
  bool displaced = any(notEqual(field.xy, float2(0.0f)));
  if (entry == 0u && !displaced) {
    return;
  }

  uint owner = owner_at(p);
  float depth = texelFetch(depth_tx, p, 0).x;
  float4 base_color = texelFetch(color_tx, p, 0);

  if (entry == 0u) {
    uint filled;
    if (try_hole_fill(p, extent, filled)) {
      entry = filled;
    }
  }

  bool moved_away = (owner != background_id && field.z > 0.0f && displaced);

  if (entry != 0u) {
    uint z_key;
    bool is_quad;
    int2 delta;
    unpack_warp(entry, z_key, is_quad, delta);
    int2 q_cell = p + delta;
    if (on_screen(q_cell, extent)) {
      uint src_owner = owner_at(q_cell);
      if (src_owner != background_id) {
        float2 src_q;
        if (is_quad && on_screen(q_cell + int2(1, 1), extent)) {
          src_q = float2(q_cell) + solve_quad_uv(q_cell, float2(p));
        }
        else {
          src_q = float2(p) - texelFetch(displacement_tx, q_cell, 0).xy;
        }
        float coverage;
        float4 fg = sample_owner(src_q, src_owner, extent, coverage);
        if (coverage >= 0.99999f) {
          imageStore(combined_img, p, fg);
          return;
        }
        if (coverage > 0.0f) {
          float4 bg = moved_away ? fill_background(p, field, owner, depth, extent, base_color) :
                                   base_color;
          imageStore(combined_img, p, mix(bg, fg, coverage));
          return;
        }
      }
    }
  }

  /* Genuinely uncovered pixel that moved away under Affect Silhouette. */
  if (moved_away) {
    imageStore(combined_img, p, fill_background(p, field, owner, depth, extent, base_color));
    return;
  }

  /* Interior-only mode (Affect Silhouette disabled, field.z <= 0). */
  if (displaced && owner != background_id && field.z <= 0.0f) {
    float coverage;
    float4 color = sample_owner(float2(p) - field.xy, owner, extent, coverage);
    if (coverage > 0.0f) {
      imageStore(combined_img, p, color);
    }
  }
}
