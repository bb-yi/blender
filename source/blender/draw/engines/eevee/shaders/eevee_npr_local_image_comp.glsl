/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_local_image)

/* Region coordinates always use screen pixels, independent of the image resolution. */
void extend_region(int2 p)
{
  uint coverage = texelFetch(coverage_tx, p, 0).r;
  int2 offset = coverage == 2u ? texelFetch(offset_tx, p, 0).xy : int2(0);
  if (coverage == 0u) {
    float target_depth = texelFetch(depth_tx, p + origin, 0).r;
    int best_distance = radius * radius + 1;
    float best_depth = -1.0f;
    int2 lo = max(-p, int2(-radius));
    int2 hi = min(roi_size - p - 1, int2(radius));
    for (int y = lo.y; y <= hi.y; y++) {
      for (int x = lo.x; x <= hi.x; x++) {
        int distance_sq = x * x + y * y;
        if (distance_sq > radius * radius || distance_sq > best_distance) {
          continue;
        }
        int2 q = p + int2(x, y);
        uint candidate = texelFetch(coverage_tx, q, 0).r;
        if (candidate == 0u) {
          continue;
        }
        if (candidate == 2u) {
          q -= texelFetch(offset_tx, q, 0).xy;
        }
        /* Reverse Z. Read depth at the original surface, including on repeated extensions. */
        float z = texelFetch(depth_tx, q + origin, 0).r;
        if (z < target_depth || (distance_sq == best_distance && z <= best_depth)) {
          continue;
        }
        best_depth = z;
        best_distance = distance_sq;
        offset = p - q;
        coverage = 2u;
      }
    }
  }
  imageStore(coverage_img, p, uint4(coverage));
  imageStore(offset_img, p, int4(offset, 0, 0));
}

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, roi_size))) {
    return;
  }
  int2 screen_p = p + origin;
  if (radius > 0) {
    extend_region(p);
  }
  else if (source_layer < 0) {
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
    if (imageLoad(coverage_img, p).r == 1u) {
      imageStore(combined_img, screen_p, float4(color.rgb, 1.0f - color.a));
    }
    else if (color.a > 0.0f) {
      float4 background = imageLoad(combined_img, screen_p);
      imageStore(combined_img, screen_p, float4(color.rgb, 0.0f) + background * (1.0f - color.a));
    }
  }
}
