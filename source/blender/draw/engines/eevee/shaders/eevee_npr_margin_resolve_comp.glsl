/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_margin_resolve)

#define background_id 0x7fffffffu

uint owner_at(int2 p)
{
  return texelFetch(instance_tx, p, 0).x & background_id;
}

void main()
{
  uint slot = gl_WorkGroupID.x + gl_WorkGroupID.y * 65535u;
  if (slot >= dispatch_args[3]) {
    return;
  }
  int2 extent = textureSize(source_tx, 0);
  int columns = (extent.x + 15) / 16;
  int index = int(active_tiles[slot]);
  int2 tile = int2(index % columns, index / columns);
  int2 p = tile * 16 + int2(gl_LocalInvocationID.xy);
  if (any(greaterThanEqual(p, extent))) {
    return;
  }
  uint target = owner_at(p);
  float depth = texelFetch(depth_tx, p, 0).x;
  float best_z = -1.0f;
  int best_dist = 0;
  uint best_seed = 0u;
  uint best_material = 0u;

  /* A steeper, more distant edge of the same mesh must never win on depth. Enumerate
   * only the distinct eligible IDs, in order, without a fixed-size per-pixel array. */
  uint first = 0u;
  while (first < background_id) {
    uint owner = background_id;
    uint next_owner = background_id;
    int nearest = 1025;
    uint seed = 0u;
    uint material = 0u;
    float z = -1.0f;
    uint sources = tile_flags[index];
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
          int2 q = src * 16 + int2(lane & 15, row * 2 + (lane >> 4));
          int2 delta = q - p;
          int d = delta.x * delta.x + delta.y * delta.y;
          if (d > 1024) {
            continue;
          }
          uint id = owner_at(q);
          if (id < first || id == target || id >= next_owner || (id == owner && d > nearest)) {
            continue;
          }
          uint field = texelFetch(source_tx, q, 0).x;
          int radius = int(field & 63u);
          if (d > radius * radius) {
            continue;
          }
          float candidate_z = texelFetch(depth_tx, q, 0).x;
          if (depth > candidate_z) {
            continue;
          }
          if (id > owner) {
            next_owner = id;
            continue;
          }
          uint coord = uint(q.y * extent.x + q.x) + 1u;
          if (id < owner) {
            next_owner = owner;
          }
          else if (d == nearest && (candidate_z < z || (candidate_z == z && coord >= seed))) {
            continue;
          }
          owner = id;
          nearest = d;
          seed = coord;
          material = field >> 6u;
          z = candidate_z;
        }
      }
    }
    if (z > best_z || (z == best_z && nearest < best_dist)) {
      best_z = z;
      best_dist = nearest;
      best_seed = seed;
      best_material = material;
    }
    first = next_owner;
  }
  imageStore(winner_img, p, uint4(best_seed));
  if (best_seed != 0u) {
    atomicOr(material_bits[index * tile_stride + int(best_material >> 5u)],
             1u << (best_material & 31u));
  }
}
