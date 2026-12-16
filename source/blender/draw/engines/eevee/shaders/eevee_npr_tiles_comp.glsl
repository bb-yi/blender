/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_tiles)

shared uint occupied;

void main()
{
  if (gl_LocalInvocationIndex == 0u) {
    occupied = 0u;
  }
  barrier();
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (all(lessThan(p, target_size))) {
    int2 source = int2((float2(p) + 0.5f) * float2(textureSize(region_tx, 0)) / float2(target_size));
    if (texelFetch(region_tx, source, 0).r != 0u) {
      atomicOr(occupied, 1u);
    }
  }
  barrier();
  if (gl_LocalInvocationIndex == 0u && occupied != 0u) {
    uint slot = atomicAdd(draw_args[0], 6u) / 6u;
    atomicOr(draw_args[1], 1u);
    npr_tiles[slot] = gl_WorkGroupID.x | (gl_WorkGroupID.y << 16u);
  }
}
