/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_screen_displace_classify)

shared uint edges[8];
shared uint active_tile;
shared uint reach;

uint owner_at(int2 p, int2 extent)
{
  return all(greaterThanEqual(p, int2(0))) && all(lessThan(p, extent)) ?
             texelFetch(instance_tx, p, 0).x & 0x7fffffffu :
             0x7fffffffu;
}

void main()
{
  uint lane = gl_LocalInvocationIndex;
  if (lane < 8u) {
    edges[lane] = 0u;
  }
  if (lane == 0u) {
    active_tile = 0u;
    reach = 0u;
  }
  barrier();

  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 extent = textureSize(displacement_tx, 0);
  if (all(lessThan(p, extent))) {
    float4 field = texelFetch(displacement_tx, p, 0);
    if (any(notEqual(field.xy, float2(0.0f)))) {
      atomicOr(active_tile, 0x80000000u);
      if (field.z > 0.0f) {
        uint owner = owner_at(p, extent);
        if (owner != 0x7fffffffu &&
            (owner_at(p + int2(1, 0), extent) != owner ||
             owner_at(p - int2(1, 0), extent) != owner ||
             owner_at(p + int2(0, 1), extent) != owner ||
             owner_at(p - int2(0, 1), extent) != owner))
        {
          atomicOr(edges[lane >> 5u], 1u << (lane & 31u));
          atomicMax(reach, uint(ceil(length(field.xy))));
        }
      }
    }
  }
  barrier();

  int2 tile = int2(gl_WorkGroupID.xy);
  int2 grid = int2(gl_NumWorkGroups.xy);
  int index = tile.y * grid.x + tile.x;
  if (lane < 8u) {
    edge_bits[uint(index) * 8u + lane] = edges[lane];
  }
  if (lane == 0u && active_tile != 0u) {
    atomicOr(tile_flags[index], active_tile);
  }
  /* Each destination can reach at most a 5 by 5 neighborhood at the 32 pixel limit.
   * Bits encode relative source tiles, so even a dense contour has bounded storage. */
  if (lane < 25u && reach != 0u) {
    int2 delta = int2(int(lane % 5u), int(lane / 5u)) - 2;
    int2 dest = tile - delta;
    int2 nearest = max(abs(delta) * 16 - 15, int2(0));
    if (all(greaterThanEqual(dest, int2(0))) && all(lessThan(dest, grid)) &&
        dot(float2(nearest), float2(nearest)) <= float(reach * reach))
    {
      atomicOr(tile_flags[dest.y * grid.x + dest.x], 1u << lane);
    }
  }
}
