/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_local_image)

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, roi_size))) {
    return;
  }
  int2 screen_p = p + origin;
  if (source_layer < 0) {
    bool member = (texelFetch(instance_tx, screen_p, 0).r & 0x7fffffffu) == uint(instance_id) &&
                  (tree_id == 0 || texelFetch(owner_tx, screen_p, 0).r == uint(tree_id));
    float4 color = texelFetch(snapshot_tx, screen_p, 0);
    color.a = 1.0f - color.a;
    imageStore(coverage_img, p, uint4(member ? 1u : 0u));
    imageStore(result_img, int3(p, 0), member ? color : float4(0.0f));
  }
  else if (imageLoad(coverage_img, p).r != 0u) {
    float2 uv = (float2(p) + 0.5f) / float2(roi_size);
    float4 color = textureLod(source_tx, float3(uv, float(source_layer)), 0.0f);
    imageStore(combined_img, screen_p, float4(color.rgb, 1.0f - color.a));
  }
}
