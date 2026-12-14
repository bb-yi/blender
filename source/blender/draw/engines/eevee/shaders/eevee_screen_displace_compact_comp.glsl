/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_screen_displace_compact)

void main()
{
  int2 tile = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(tile, tile_count))) {
    return;
  }
  int index = tile.y * tile_count.x + tile.x;
  if (tile_flags[index] != 0u) {
    /* The fourth word stores the exact count for the incomplete row above 65535 tiles. */
    uint slot = atomicAdd(dispatch_args[3], 1u);
    active_tiles[slot] = uint(index);
    atomicMax(dispatch_args[0], min(slot + 1u, 65535u));
    atomicMax(dispatch_args[1], slot / 65535u + 1u);
    atomicOr(dispatch_args[2], 1u);
  }
}
