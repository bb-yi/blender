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

void main()
{
  uint slot = gl_WorkGroupID.x + gl_WorkGroupID.y * 65535u;
  if (slot >= dispatch_args[3]) {
    return;
  }
  int2 extent = textureSize(color_tx, 0);
  int columns = (extent.x + 15) / 16;
  int index = int(active_tiles[slot]);
  int2 tile = int2(index % columns, index / columns);
  int2 p = tile * 16 + int2(gl_LocalInvocationID.xy);
  if (!on_screen(p, extent)) {
    return;
  }

  float4 field = texelFetch(displacement_tx, p, 0);
  uint sources = tile_flags[index] & 0x1ffffffu;
  bool displaced = any(notEqual(field.xy, float2(0.0f)));
  if (!displaced && sources == 0u) {
    return;
  }
  uint owner = owner_at(p);
  float depth = texelFetch(depth_tx, p, 0).x;
  float4 result = texelFetch(color_tx, p, 0);
  if (displaced && owner != background_id) {
    float coverage;
    float4 color = sample_owner(float2(p) - field.xy, owner, extent, coverage);
    if (field.z > 0.0f && coverage < 0.99999f) {
      result = mix(fill_background(p, field, owner, depth, extent, result), color, coverage);
    }
    else if (coverage > 0.0f) {
      result = color;
    }
  }

  /* Only consider edges that can carry this pixel back into their own instance. A nearer
   * edge pointing away from the pixel must not hide another valid source. */
  float best_depth = -1.0f;
  float best_dist = 0.0f;
  uint best_owner = background_id;
  float2 best_q = float2(0.0f);
  while (sources != 0u) {
    int bit = findLSB(sources);
    sources &= sources - 1u;
    int2 src = tile + int2(bit % 5, bit / 5) - 2;
    int start = (src.y * columns + src.x) * 8;
    for (int row = 0; row < 8; row++) {
      uint edges = edge_bits[start + row];
      while (edges != 0u) {
        int lane = findLSB(edges);
        edges &= edges - 1u;
        int2 seed = src * 16 + int2(lane & 15, row * 2 + (lane >> 4));
        uint candidate = owner_at(seed);
        if (candidate == owner) {
          continue;
        }
        float4 edge = texelFetch(displacement_tx, seed, 0);
        float2 offset = float2(p - seed);
        float dist = dot(offset, offset);
        if (dist > dot(edge.xy, edge.xy) + 2.0f * length(edge.xy) + 1.0f ||
            dot(edge.xy, offset) <= 0.0f)
        {
          continue;
        }
        float2 q = float2(p) - edge.xy;
        int2 tap = int2(floor(q + 0.5f));
        if (!on_screen(tap, extent)) {
          continue;
        }
        if (owner_at(tap) != candidate) {
          /* Fractional coverage can reach one pixel beyond the nearest sample. */
          float fraction;
          sample_owner(q, candidate, extent, fraction);
          if (fraction == 0.0f) {
            continue;
          }
          tap = seed;
        }
        float z = texelFetch(depth_tx, tap, 0).x;
        if (edge.w > 0.0f && owner != background_id && in_front(depth, z)) {
          continue;
        }
        if (z > best_depth || (z == best_depth &&
            (dist < best_dist || (dist == best_dist && candidate < best_owner))))
        {
          best_depth = z;
          best_dist = dist;
          best_owner = candidate;
          best_q = q;
        }
      }
    }
  }
  if (best_owner != background_id) {
    float coverage;
    float4 color = sample_owner(best_q, best_owner, extent, coverage);
    result = mix(result, color, coverage);
  }
  if (displaced || best_owner != background_id) {
    imageStore(combined_img, p, result);
  }
}
