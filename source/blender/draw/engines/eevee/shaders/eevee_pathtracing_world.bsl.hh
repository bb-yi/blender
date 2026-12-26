/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_constants.bsl.hh"

namespace eevee::pathtracing {

struct WorldResources {
  [[sampler(0)]] samplerCube cubemap_tx;
  [[image(0, write, SFLOAT_32_32_32_32)]] image2D world_img;
};

[[compute, local_size(8, 8, 1)]] void world_comp([[global_invocation_id]] const uint3 gid,
                                                  [[resource_table]] WorldResources &srt)
{
  /* Inverse of pt_eval_world_lod. The cube already includes the Background strength.
   * Sample before sun extraction and indirect clamping in the probe atlas. */
  const int2 texel = int2(gid.xy);
  const float2 uv = (float2(texel) + 0.5f) / float2(imageSize(srt.world_img));
  const float theta = (1.0f - uv.y) * M_PI;
  const float phi = (0.5f - uv.x) * (2.0f * M_PI);
  const float3 dir = float3(sin(theta) * cos(phi), sin(theta) * sin(phi), cos(theta));
  float3 radiance = textureLod(srt.cubemap_tx, dir, 0.0f).rgb;
  if (any(isnan(radiance)) || any(isinf(radiance))) {
    radiance = float3(0.0f);
  }
  imageStore(srt.world_img, texel, float4(max(radiance, float3(0.0f)), 1.0f));
}

PipelineCompute world(world_comp);

}  // namespace eevee::pathtracing
