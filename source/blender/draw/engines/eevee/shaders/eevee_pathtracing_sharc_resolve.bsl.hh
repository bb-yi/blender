/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

struct SharcResolveResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read_write)]] SharcSlot (&sharc_buf)[];
  /* 仅用于向 VKRenderGraph 声明图像写依赖，保证与 sharc_train / 主追踪严格串行 */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D sync_img;
};

[[compute, local_size(64, 1, 1)]] void sharc_resolve_comp(
    [[global_invocation_id]] const uint3 gid, [[resource_table]] SharcResolveResources &srt)
{
  const uint idx = gid.x;
  if (idx >= srt.pathtracing_data.sharc_capacity) {
    return;
  }

  SharcSlot slot = srt.sharc_buf[idx];
  if (slot.key_lo == 0u) {
    return;
  }

  if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_RESET_SHARC) != 0u) {
    srt.sharc_buf[idx].key_lo = 0u;
    srt.sharc_buf[idx].key_hi = 0u;
    srt.sharc_buf[idx].accum_r = 0u;
    srt.sharc_buf[idx].accum_g = 0u;
    srt.sharc_buf[idx].accum_b = 0u;
    srt.sharc_buf[idx].accum_samples = 0u;
    srt.sharc_buf[idx].age = 0u;
    srt.sharc_buf[idx].resolved = float4(0.0f);
    return;
  }

  float3 prev_rad = slot.resolved.rgb;
  float prev_w = slot.resolved.a;
  if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_DECAY_SHARC) != 0u) {
    /* 灯光或材质编辑发生：瞬间把历史权重砍到 2 以内，2 帧切到新光照 */
    prev_w = min(prev_w, 2.0f);
  }

  if (slot.accum_samples > 0u) {
    const float inv_n = 1.0f / (1024.0f * float(slot.accum_samples));
    float3 frame_rad = float3(float(slot.accum_r), float(slot.accum_g), float(slot.accum_b)) *
                       inv_n;
    if (any(isnan(frame_rad)) || any(isinf(frame_rad))) {
      frame_rad = prev_rad;
    }
    /* 抑制单帧极少数过爆萤火虫把整块 0.4m SHaRC 体素瞬间污染成亮方块 */
    if (prev_w >= 4.0f) {
      const float prev_luma = dot(prev_rad, float3(0.2126f, 0.7152f, 0.0722f));
      const float frame_luma = dot(frame_rad, float3(0.2126f, 0.7152f, 0.0722f));
      /* 放宽 spike_cap 下限 3→32：高亮灯条场景预热期不再把 10~40 辐射度硬截断导致系统性偏暗 */
      const float spike_cap = max(prev_luma * 4.0f, 32.0f);
      if (frame_luma > spike_cap) {
        frame_rad *= (spike_cap / max(frame_luma, 1e-6f));
      }
    }
    /* 上限设为 64，加快动态与视角旋转时的滞后收敛，防止旧照明拖影 */
    const float new_w = min(prev_w + float(slot.accum_samples), 64.0f);
    const float alpha = clamp(float(slot.accum_samples) / max(new_w, 1.0f), 0.03f, 1.0f);
    slot.resolved = float4(mix(prev_rad, frame_rad, alpha), new_w);
    slot.age = 0u;
  }
  else {
    slot.resolved.a = prev_w;
    slot.age = slot.age + 1u;
    if (slot.age > 180u) {
      slot.key_lo = 0u;
      slot.key_hi = 0u;
      slot.resolved = float4(0.0f);
    }
  }

  slot.accum_r = 0u;
  slot.accum_g = 0u;
  slot.accum_b = 0u;
  slot.accum_samples = 0u;
  srt.sharc_buf[idx] = slot;
}

PipelineCompute sharc_resolve(sharc_resolve_comp);

}  // namespace eevee::pathtracing
