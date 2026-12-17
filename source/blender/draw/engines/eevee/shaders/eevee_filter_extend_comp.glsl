/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_extend)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 size = textureSize(nearest_tx, 0);
  if (any(greaterThanEqual(p, size))) {
    return;
  }
  int2 nearest = texelFetch(nearest_tx, p, 0).xy;
  bool outside = texelFetch(mask_tx, int3(p, mask_layer), 0).x < threshold;
  if (outside && nearest.x >= 0 && length(float2(nearest - p)) <= distance_limit) {
    imageStore(output_img, int3(p, 0), texelFetch(source_tx, int3(nearest, source_layer), 0));
  }
  else {
    imageStore(output_img, int3(p, 0), texelFetch(source_tx, int3(p, source_layer), 0));
  }
}
