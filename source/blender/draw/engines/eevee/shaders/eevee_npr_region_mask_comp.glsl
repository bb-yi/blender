/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_region_mask)

/* One 32-bit word per row segment. Keep interior candidates, since a nearer edge can be
 * occluded even when a more distant surface in the same instance is visible. */
shared uint rows[8];

void main()
{
  uint row = gl_LocalInvocationID.y;
  uint bit = gl_LocalInvocationID.x;
  if (bit == 0u) {
    rows[row] = 0u;
  }
  barrier();
  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 extent = textureSize(region_tx, 0);
  if (all(lessThan(p, extent)) && texelFetch(region_tx, p, 0).r != 0u) {
    atomicOr(rows[row], 1u << bit);
  }
  barrier();
  if (bit == 0u && p.y < extent.y) {
    imageStore(row_mask_img, int2(int(gl_WorkGroupID.x), p.y), uint4(rows[row]));
  }
}
