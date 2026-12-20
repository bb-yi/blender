/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

uint sharc_hash32(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

/* 相机级联世界空间 3D 体素 + 粗糙法线方向 64-bit 键（分两 uint 避开 GLSL int64 依赖） */
void sharc_compute_keys(
    float3 pos, float3 normal, float3 cam_pos, uint &out_lo, uint &out_hi)
{
  const float dist = max(length(pos - cam_pos), 0.5f);
  const int level = clamp(int(floor(log2(dist))), 0, 7);
  const float voxel = 0.05f * exp2(float(level));
  const int3 ip = int3(floor(pos / voxel));

  /* 法线量化成 6 个主方向/斜方向，确保纸张/桌面正反面绝不互相串光 */
  const int3 inorm = int3(round(normal * 1.5f)) + int3(2);
  const uint n_code = uint(clamp(inorm.x, 0, 4) + clamp(inorm.y, 0, 4) * 5 +
                           clamp(inorm.z, 0, 4) * 25);

  uint h0 = sharc_hash32(uint(ip.x) * 73856093u ^ uint(ip.y) * 19349663u ^
                         uint(ip.z) * 83492791u ^ uint(level) * 2654435761u);
  if (h0 == 0u) {
    h0 = 1u;
  }
  uint h1 = sharc_hash32(uint(ip.x + 17) * 2971215073u ^ uint(ip.y - 31) * 480752697u ^
                         uint(ip.z + 13) * 1000000007u) ^
            (n_code << 16u) ^ (uint(level) << 24u);
  h1 |= 0x80000000u; /* 非0哨兵位，标识 key_hi 已就绪 */
  out_lo = h0;
  out_hi = h1;
}

}  // namespace eevee::pathtracing
