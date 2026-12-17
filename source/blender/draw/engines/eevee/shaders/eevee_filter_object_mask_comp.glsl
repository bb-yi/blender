/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_object_mask)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, imageSize(mask_img).xy))) {
    return;
  }
  uint id = floatBitsToUint(texelFetch(cryptomatte_tx, p, 0).x);
  float coverage = 0.0f;
  for (int i = 0; i < object_count; i++) {
    if (id == floatBitsToUint(filter_object_buf[i].metadata.x)) {
      coverage = 1.0f;
      break;
    }
  }
  imageStore(mask_img, int3(p, 0), float4(coverage));
}
