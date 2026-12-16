/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_prepare)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (reset_command && all(equal(p, int2(0)))) {
    draw_args[0] = 0u;
    draw_args[1] = 1u;
    draw_args[2] = 0u;
    draw_args[3] = 0u;
  }
  int3 extent = imageSize(target_img);
  if (any(greaterThanEqual(p, extent.xy))) {
    return;
  }
  int2 source = int2((float2(p) + 0.5f) * float2(textureSize(region_tx, 0)) / float2(extent.xy));
  /* Active pixels are overwritten by the fragment pass, including its pass-through path. */
  if (texelFetch(region_tx, source, 0).r == 0u) {
    for (int layer = 0; layer < extent.z; layer++) {
      imageStore(target_img, int3(p, layer), float4(0.0f));
    }
  }
}
