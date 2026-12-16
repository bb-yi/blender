/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_margin_classify)

shared uint edges[8];
shared uint reach;
shared uint min_x;
shared uint min_y;
shared uint max_x;
shared uint max_y;

uint owner_at(int2 p, int2 extent)
{
  return all(greaterThanEqual(p, int2(0))) && all(lessThan(p, extent)) ?
             texelFetch(instance_tx, p, 0).x & 0x7fffffffu : 0x7fffffffu;
}

void main()
{
  uint lane = gl_LocalInvocationIndex;
  if (lane < 8u) {
    edges[lane] = 0u;
  }
  if (lane == 0u) {
    reach = 0u;
    min_x = min_y = 15u;
    max_x = max_y = 0u;
  }
  barrier();
  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 extent = textureSize(source_tx, 0);
  if (all(lessThan(p, extent))) {
    uint radius = texelFetch(source_tx, p, 0).x & 63u;
    if (radius != 0u) {
      uint owner = owner_at(p, extent);
      if (owner != 0x7fffffffu &&
          (owner_at(p + int2(1, 0), extent) != owner ||
           owner_at(p - int2(1, 0), extent) != owner ||
           owner_at(p + int2(0, 1), extent) != owner ||
           owner_at(p - int2(0, 1), extent) != owner))
      {
        atomicOr(edges[lane >> 5u], 1u << (lane & 31u));
        atomicMax(reach, radius);
        atomicMin(min_x, gl_LocalInvocationID.x);
        atomicMin(min_y, gl_LocalInvocationID.y);
        atomicMax(max_x, gl_LocalInvocationID.x);
        atomicMax(max_y, gl_LocalInvocationID.y);
      }
    }
  }
  barrier();
  if (reach == 0u) {
    return;
  }
  int2 tile = int2(gl_WorkGroupID.xy);
  int2 grid = int2(gl_NumWorkGroups.xy);
  int index = tile.y * grid.x + tile.x;
  if (lane < 8u) {
    edge_bits[uint(index) * 8u + lane] = edges[lane];
  }
  if (lane < 25u) {
    int2 delta = int2(int(lane % 5u), int(lane / 5u)) - 2;
    int2 dest = tile - delta;
    int2 lo = delta * 16 + int2(min_x, min_y);
    int2 hi = delta * 16 + int2(max_x, max_y);
    float2 gap = float2(max(max(lo - 15, -hi), int2(0)));
    if (all(greaterThanEqual(dest, int2(0))) && all(lessThan(dest, grid)) &&
        dot(gap, gap) <= float(reach * reach))
    {
      atomicOr(tile_flags[dest.y * grid.x + dest.x], 1u << lane);
    }
  }
}
