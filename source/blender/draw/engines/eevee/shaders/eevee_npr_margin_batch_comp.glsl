/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_screen_displace_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_margin_batch)

void main()
{
  int tile = int(gl_GlobalInvocationID.x);
  if (tile >= tile_len) {
    return;
  }
  uint bits = material_bits[tile * tile_stride + (material_index >> 5)];
  if ((bits & (1u << (material_index & 31))) != 0u) {
    uint slot = atomicAdd(draw_args[0], 6u) / 6u;
    material_tiles[slot] = uint(tile);
    atomicOr(draw_args[1], 1u);
  }
}
