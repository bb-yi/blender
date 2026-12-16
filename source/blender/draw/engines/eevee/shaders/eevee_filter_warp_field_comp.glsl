/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_filter_material_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_filter_warp_field)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, textureSize(field_tx, 0)))) {
    return;
  }
  float2 value = texelFetch(field_tx, p, 0).xy;
  /* Map UV expects coverage in B. Mask to SDF returns (-1,-1) for invalid UVs. */
  float coverage = all(equal(value, float2(-1.0f))) ? 0.0f : 1.0f;
  imageStore(output_img, p, float4(value * scale, coverage, 1.0f));
}
