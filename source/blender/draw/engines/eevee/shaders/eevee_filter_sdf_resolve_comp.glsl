/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_sdf_resolve)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  int2 size = imageSize(result_img).xy;
  if (any(greaterThanEqual(p, size))) {
    return;
  }
  int2 closest = texelFetch(nearest_tx, p, 0).xy;
  bool valid = closest.x >= 0;
  float2 value = float2(closest);
  if (output_kind == 0) {
    bool inside = texelFetch(mask_tx, int3(p, mask_layer), 0).r >= threshold;
    float dist = valid ? length(float2(p - closest)) : length(float2(size));
    value = float2(inside ? -dist : dist, 0.0f);
  }
  else if (output_kind == 1 && valid) {
    value = (value + 0.5f) / float2(size);
  }
  imageStore(result_img, int3(p, 0), float4(value, 0.0f, 1.0f));
}
