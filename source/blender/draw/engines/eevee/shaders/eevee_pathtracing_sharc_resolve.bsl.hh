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

  /* Read only key_lo (4B) first so empty/tombstone slots skip loading the full 80B struct. */
  const uint key_lo = srt.sharc_buf[idx].key_lo;
  if (key_lo == PT_SHARC_KEY_EMPTY) {
    return;
  }

  if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_RESET_SHARC) != 0u) {
    srt.sharc_buf[idx].key_lo = PT_SHARC_KEY_EMPTY;
    srt.sharc_buf[idx].key_hi = 0u;
    srt.sharc_buf[idx].accum_r = 0u;
    srt.sharc_buf[idx].accum_g = 0u;
    srt.sharc_buf[idx].accum_b = 0u;
    srt.sharc_buf[idx].accum_samples = 0u;
    srt.sharc_buf[idx].age = 0u;
    srt.sharc_buf[idx].pad0 = 0u;
    srt.sharc_buf[idx].resolved = float4(0.0f);
    srt.sharc_buf[idx].accum_dir_x = 0u;
    srt.sharc_buf[idx].accum_dir_y = 0u;
    srt.sharc_buf[idx].accum_dir_z = 0u;
    srt.sharc_buf[idx].accum_dir_w = 0u;
    srt.sharc_buf[idx].guiding_vmf = float4(0.0f);
    return;
  }

  if (key_lo == PT_SHARC_KEY_TOMBSTONE) {
    return;
  }

  const bool has_decay = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_DECAY_SHARC) != 0u;
  const uint accum_samples = srt.sharc_buf[idx].accum_samples;
  const uint accum_dir_w = srt.sharc_buf[idx].accum_dir_w;
  const bool has_new_data = (accum_samples > 0u) || (accum_dir_w > 0u);
  /* 1-based monotonic train-iteration stamp (0 reserved for uninitialized/newly-claimed slots). */
  const uint frame_stamp = (srt.pathtracing_data.reuse_params.x == 0xFFFFFFFFu) ?
                               1u :
                               (srt.pathtracing_data.reuse_params.x + 1u);

  /* Lazy expiry for untouched occupied slots: zero writes while still within the 90-frame TTL.
   * guiding_vmf direction/concentration (s/len(s) and len(s)/w) are invariant to scalar decay,
   * and deferred decay pow(0.96, dt) is applied once new data or decay arrives. */
  if (!has_new_data && !has_decay) {
    const uint last_touch = srt.sharc_buf[idx].age;
    if (last_touch == 0u || frame_stamp < last_touch) {
      srt.sharc_buf[idx].age = frame_stamp;
      srt.sharc_buf[idx].pad0 = frame_stamp;
      return;
    }
    if ((frame_stamp - last_touch) <= 90u) {
      return;
    }
    /* Write tombstone so linear-probing chains remain intact for later entries. */
    srt.sharc_buf[idx].key_lo = PT_SHARC_KEY_TOMBSTONE;
    srt.sharc_buf[idx].key_hi = 0u;
    srt.sharc_buf[idx].age = 0u;
    srt.sharc_buf[idx].pad0 = 0u;
    srt.sharc_buf[idx].resolved = float4(0.0f);
    srt.sharc_buf[idx].guiding_vmf = float4(0.0f);
    return;
  }

  SharcSlot slot = srt.sharc_buf[idx];
  const uint last_touch = slot.age;
  if (!has_new_data && last_touch != 0u && frame_stamp >= last_touch &&
      (frame_stamp - last_touch) > 90u)
  {
    srt.sharc_buf[idx].key_lo = PT_SHARC_KEY_TOMBSTONE;
    srt.sharc_buf[idx].key_hi = 0u;
    srt.sharc_buf[idx].age = 0u;
    srt.sharc_buf[idx].pad0 = 0u;
    srt.sharc_buf[idx].resolved = float4(0.0f);
    srt.sharc_buf[idx].guiding_vmf = float4(0.0f);
    return;
  }

  float3 prev_rad = slot.resolved.rgb;
  float prev_w = slot.resolved.a;
  if (any(isnan(prev_rad)) || any(isinf(prev_rad)) || isnan(prev_w) || isinf(prev_w)) {
    prev_rad = float3(0.0f);
    prev_w = 0.0f;
  }
  prev_rad = max(prev_rad, float3(0.0f));
  prev_w = clamp(prev_w, 0.0f, 256.0f);
  if (has_decay) {
    prev_w = min(prev_w, 4.0f);
  }

  if (accum_samples > 0u) {
    const float inv_n = 1.0f / (1024.0f * float(accum_samples));
    float3 frame_rad = float3(float(slot.accum_r), float(slot.accum_g), float(slot.accum_b)) *
                       inv_n;
    if (any(isnan(frame_rad)) || any(isinf(frame_rad))) {
      frame_rad = prev_rad;
    }
    const float prev_luma = dot(prev_rad, float3(0.2126f, 0.7152f, 0.0722f));
    const float frame_luma = dot(frame_rad, float3(0.2126f, 0.7152f, 0.0722f));
    /* Smoothly transition spike clamping from cold-start (16.0) to steady-state (4x history). */
    const float steady_cap = max(prev_luma * 4.0f, 0.12f);
    const float spike_cap = has_decay ? 16.0f :
                                        mix(16.0f, steady_cap, smoothstep(4.0f, 24.0f, prev_w));
    if (frame_luma > spike_cap) {
      frame_rad *= (spike_cap / max(frame_luma, 1e-6f));
    }
    /* 对齐 NVIDIA SHARC 256 帧稳态累积窗口，解除 alpha >= 0.03f 硬下限消除体素频闪 */
    const float new_w = min(prev_w + float(accum_samples), 256.0f);
    float alpha = clamp(float(accum_samples) / max(new_w, 1.0f), 0.004f, 1.0f);
    if (has_decay) {
      alpha = max(alpha, 0.20f);
    }
    slot.resolved = float4(mix(prev_rad, frame_rad, alpha), new_w);
  }
  else {
    slot.resolved.a = has_decay ? (min(prev_w, 4.0f) * 0.75f) : prev_w;
  }

  /* 亮度加权方向矩 EMA：亮面样本自动压住暗面样本权重，持续锁向窄缝亮区。
   * Catch up deferred 0.96^k decay across skipped idle frames using slot.pad0. */
  const uint last_decay = slot.pad0;
  const uint decay_dt = (last_decay != 0u && frame_stamp > last_decay) ?
                            min(frame_stamp - last_decay, 90u) :
                            1u;
  const float base_decay = has_decay ? 0.5f : 0.96f;
  const float g_decay = (decay_dt > 1u) ? (base_decay * pow(0.96f, float(decay_dt - 1u))) :
                                          base_decay;
  float3 g_xyz = (any(isnan(slot.guiding_vmf.xyz)) || any(isinf(slot.guiding_vmf.xyz))) ?
                     float3(0.0f) :
                     slot.guiding_vmf.xyz;
  float g_w = (isnan(slot.guiding_vmf.w) || isinf(slot.guiding_vmf.w)) ? 0.0f : slot.guiding_vmf.w;
  float3 s_ema = g_xyz * g_decay;
  float w_ema = g_w * g_decay;
  if (accum_dir_w > 0u) {
    const float w_f = float(accum_dir_w) * (1.0f / 4096.0f);
    const float3 s_f = float3(float(slot.accum_dir_x),
                              float(slot.accum_dir_y),
                              float(slot.accum_dir_z)) *
                           (1.0f / 4096.0f) -
                       float3(w_f);
    if (!any(isnan(s_f)) && !any(isinf(s_f)) && !isnan(w_f) && !isinf(w_f)) {
      s_ema += s_f;
      w_ema += w_f;
    }
  }
  if (w_ema > 1024.0f) {
    const float sc = 1024.0f / w_ema;
    s_ema *= sc;
    w_ema = 1024.0f;
  }
  slot.guiding_vmf = float4(s_ema, w_ema);

  if (has_new_data || last_touch == 0u || frame_stamp < last_touch) {
    slot.age = frame_stamp;
  }
  slot.pad0 = frame_stamp;

  slot.accum_r = 0u;
  slot.accum_g = 0u;
  slot.accum_b = 0u;
  slot.accum_samples = 0u;
  slot.accum_dir_x = 0u;
  slot.accum_dir_y = 0u;
  slot.accum_dir_z = 0u;
  slot.accum_dir_w = 0u;
  srt.sharc_buf[idx] = slot;
  if (gid.x == 0u && srt.pathtracing_data.sharc_capacity == 0u) {
    imageStore(srt.sync_img, int2(0, 0), float4(0.0f));
  }
}

PipelineCompute sharc_resolve(sharc_resolve_comp);

}  // namespace eevee::pathtracing
