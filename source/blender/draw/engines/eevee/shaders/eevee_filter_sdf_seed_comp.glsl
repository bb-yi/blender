/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_sdf_seed)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 size = imageSize(seeds_img);
  if (any(greaterThanEqual(p, size))) {
    return;
  }
  bool boundary = false;
  if (texelFetch(mask_tx, int3(p, mask_layer), 0).r >= threshold) {
    for (int y = -1; y <= 1; y++) {
      for (int x = -1; x <= 1; x++) {
        int2 q = clamp(p + int2(x, y), int2(0), size - int2(1));
        if (texelFetch(mask_tx, int3(q, mask_layer), 0).r < threshold) {
          boundary = true;
        }
      }
    }
  }
  /* The compositor jump flood uses (-1, -1) for an unflooded texel. */
  imageStore(seeds_img, p, int4(boundary ? p : int2(-1), int2(0)));
}
