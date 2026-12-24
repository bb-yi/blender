/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

struct LightShaderResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read_write)]] LightRecord (&light_buf)[];
  [[storage(1, read)]] const float4 (&shader_results)[];
};

[[compute, local_size(64, 1, 1)]] void light_shaders_comp(
    [[global_invocation_id]] const uint3 gid, [[resource_table]] LightShaderResources &srt)
{
  const uint i = gid.x;
  if (i >= srt.pathtracing_data.analytical_light_count) {
    return;
  }
  const int slot = srt.light_buf[i].shader_slot;
  if (slot < -1) {
    const float4 value = srt.shader_results[-slot - 2];
    /* Always overwrite from the source. Successive samples reuse the same PT buffer. */
    srt.light_buf[i].color_radius.rgb = value.rgb * value.a;
  }
}

PipelineCompute light_shaders(light_shaders_comp);

}  // namespace eevee::pathtracing
