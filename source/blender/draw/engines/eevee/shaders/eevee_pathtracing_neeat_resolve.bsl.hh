/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

struct NEEATResolveResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read_write)]] NEEATTileSlot (&neeat_tile_buf)[];
  [[storage(1, read)]] const LightRecord (&light_buf)[];
  [[storage(2, read)]] const LightBVHNode (&light_bvh_buf)[];
  [[storage(3, read)]] const uint (&light_bvh_indices_buf)[];
  [[acceleration_structure(0)]] const accelerationStructure scene_as;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D sync_img;
};

uint regir_hash(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

float regir_rand(uint &s)
{
  s = s * 747796405u + 2891336453u;
  const uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
  return float((w >> 22u) ^ w) * (1.0f / 4294967295.0f);
}

float3 regir_safe_norm(float3 v, float3 fb)
{
  const float l = dot(v, v);
  return (l > 1e-12f) ? (v * inversesqrt(l)) : fb;
}

float regir_luma(float3 c)
{
  return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float regir_custom_att(float dist, float inv_sqr_inf)
{
  if (inv_sqr_inf <= 0.0f) {
    return 1.0f;
  }
  const float f = dist * dist * inv_sqr_inf;
  const float fac = saturate(1.0f - f * f);
  return fac * fac;
}

float regir_bvh_importance(float3 p, const LightBVHNode node)
{
  const float flux = node.bbox_min.w;
  if (flux <= 0.0f) {
    return 0.0f;
  }
  const float3 center = 0.5f * (node.bbox_min.xyz + node.bbox_max.xyz);
  const float r = length(0.5f * (node.bbox_max.xyz - node.bbox_min.xyz));
  const float d = max(length(center - p) - r, 0.1f);
  return flux / (d * d);
}

[[compute, local_size(64, 1, 1)]] void neeat_resolve_comp(
    [[global_invocation_id]] const uint3 gid, [[resource_table]] NEEATResolveResources &srt)
{
  const uint idx = gid.x;
  if (idx >= srt.pathtracing_data.neeat_params.z) {
    return;
  }

  NEEATTileSlot cell = srt.neeat_tile_buf[idx];
  if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_RESET_NEEAT) != 0u) {
    cell.key_lo = 0u;
    cell.key_hi = 0u;
    cell.age = 0u;
    cell.flags = 0u;
    cell.cand_lights0 = uint4(0xFFFFFFFFu);
    cell.cand_lights1 = uint4(0xFFFFFFFFu);
    cell.cand_weights0 = float4(0.0f);
    cell.cand_weights1 = float4(0.0f);
    srt.neeat_tile_buf[idx] = cell;
    return;
  }

  if (cell.key_lo == 0u) {
    return;
  }

  const bool touched = (cell.flags & 1u) != 0u;
  if (touched) {
    cell.age = 0u;
    cell.flags &= ~1u;
  }
  else {
    cell.age = cell.age + 1u;
  }

  if (cell.age > 45u) {
    cell.key_lo = 0u;
    cell.key_hi = 0u;
    cell.age = 0u;
    cell.flags = 0u;
    cell.cand_lights0 = uint4(0xFFFFFFFFu);
    cell.cand_lights1 = uint4(0xFFFFFFFFu);
    cell.cand_weights0 = float4(0.0f);
    cell.cand_weights1 = float4(0.0f);
    srt.neeat_tile_buf[idx] = cell;
    return;
  }

  /* 仅刷新活跃单元（age <= 1）；暂离视野的单元保留缓存但不消耗算力 */
  if (cell.age > 1u || srt.pathtracing_data.light_bvh_node_count == 0u ||
      srt.pathtracing_data.light_count == 0u)
  {
    srt.neeat_tile_buf[idx] = cell;
    return;
  }

  uint ids[8] = {cell.cand_lights0.x,
                 cell.cand_lights0.y,
                 cell.cand_lights0.z,
                 cell.cand_lights0.w,
                 cell.cand_lights1.x,
                 cell.cand_lights1.y,
                 cell.cand_lights1.z,
                 cell.cand_lights1.w};
  float ws[8] = {cell.cand_weights0.x,
                 cell.cand_weights0.y,
                 cell.cand_weights0.z,
                 cell.cand_weights0.w,
                 cell.cand_weights1.x,
                 cell.cand_weights1.y,
                 cell.cand_weights1.z,
                 cell.cand_weights1.w};

  const bool is_fresh = (cell.flags & 2u) == 0u;
  const float3 cpos = cell.cell_pos_r.xyz;
  const float crad = max(cell.cell_pos_r.w, 0.05f);
  const float3 cnorm = regir_safe_norm(cell.cell_norm_pad.xyz, float3(0.0f, 0.0f, 1.0f));
  const uint frame = srt.pathtracing_data.neeat_params.w;

  uint rng = regir_hash(idx * 1973u ^ cell.key_lo ^ (frame * 2654435761u));

  /* 新单元一次填满 8 个蓄水池槽位（0 延迟）；已初始化单元每帧轮流刷新 2 个槽位保持低耗时与稳定性 */
  const int pass_count = is_fresh ? 8 : 2;
  const uint base_slot = (frame + idx) & 7u;

  for (int p_i = 0; p_i < 8; p_i++) {
    if (p_i >= pass_count) {
      break;
    }
    const uint s_idx = is_fresh ? uint(p_i) : ((base_slot + uint(p_i) * 4u) & 7u);

    uint win_lid = 0xFFFFFFFFu;
    float win_target = 0.0f;
    float w_sum = 0.0f;
    const uint M = is_fresh ? 6u : 4u;

    for (uint m = 0u; m < M; m++) {
      /* 1. 遍历 LightBVH 抽 1 个候选光源（并展开 LightCluster） */
      float u = regir_rand(rng);
      uint node_idx = 0u;
      float c_pdf = 1.0f;
      uint cid = 0xFFFFFFFFu;
      bool found = false;

      for (int depth = 0; depth < 24; depth++) {
        const LightBVHNode node = srt.light_bvh_buf[node_idx];
        if (node.is_leaf != 0u) {
          if (node.right_or_count == 0u) {
            break;
          }
          const uint pick = min(uint(u * float(node.right_or_count)), node.right_or_count - 1u);
          cid = srt.light_bvh_indices_buf[node.left_or_first + pick];
          c_pdf *= (1.0f / float(node.right_or_count));
          found = true;
          break;
        }
        const float il = regir_bvh_importance(cpos, srt.light_bvh_buf[node.left_or_first]);
        const float ir = regir_bvh_importance(cpos, srt.light_bvh_buf[node.right_or_count]);
        const float isum = il + ir;
        if (isum <= 1e-12f) {
          break;
        }
        const float pl = il / isum;
        if (u < pl) {
          u = u / max(pl, 1e-6f);
          c_pdf *= pl;
          node_idx = node.left_or_first;
        }
        else {
          u = (u - pl) / max(1.0f - pl, 1e-6f);
          c_pdf *= (1.0f - pl);
          node_idx = node.right_or_count;
        }
      }

      if (found && cid < srt.pathtracing_data.light_count) {
        const LightRecord lr_chk = srt.light_buf[cid];
        if (uint(lr_chk.position_type.w) == 6u) {
          const uint m_first = uint(lr_chk.spot_flags.x);
          const uint m_cnt = max(uint(lr_chk.spot_flags.y), 1u);
          if ((m_first + m_cnt) <= srt.pathtracing_data.light_count) {
            const uint sub = min(uint(regir_rand(rng) * float(m_cnt)), m_cnt - 1u);
            cid = m_first + sub;
            c_pdf *= (1.0f / float(m_cnt));
          }
        }
      }
      else {
        continue;
      }

      if (cid >= srt.pathtracing_data.light_count || c_pdf <= 1e-10f) {
        continue;
      }

      /* 2. 在 3D 单元空间内评估该光源的目标贡献度（夹紧最小距离防止奇点霸占蓄水池） */
      const LightRecord l = srt.light_buf[cid];
      const uint lt = uint(l.position_type.w);
      if (lt == 1u || lt == 6u || (l.influence_shadow.x <= 0.0f && l.influence_shadow.y <= 0.0f)) {
        continue;
      }

      float3 lp = l.position_type.xyz;
      if (lt == 5u) {
        const float su = sqrt(regir_rand(rng));
        const float sv = regir_rand(rng);
        lp = l.position_type.xyz + l.direction_power.xyz * (1.0f - su) +
             l.spot_flags.xyz * (su * sv);
      }

      const float3 to_l = lp - cpos;
      const float d_raw = max(length(to_l), 1e-4f);
      const float3 wi = to_l / d_raw;
      const float cos_c = dot(cnorm, wi);
      if (cos_c <= -0.45f) {
        continue;
      }
      const float d_eff = max(d_raw, crad * 0.5f);
      const float d2_eff = d_eff * d_eff;
      float target = 0.0f;

      if (lt == 5u) {
        const float cos_e = saturate(dot(-wi, l.area_right.xyz));
        if (cos_e > 0.0f) {
          target = regir_luma(l.color_radius.rgb) *
                   (max(l.color_radius.a, 1e-6f) * cos_e / d2_eff);
        }
      }
      else if (lt == 4u) {
        const float cos_l = saturate(dot(-wi, l.direction_power.xyz));
        const float cust = regir_custom_att(d_raw, l.area_up.w);
        if (cos_l > 0.0f && cust > 0.0f) {
          target = regir_luma(l.color_radius.rgb) * l.direction_power.w * cos_l * cust /
                   max(3.14159265f * d2_eff, 1e-3f);
        }
      }
      else {
        const float cust = regir_custom_att(d_raw, l.area_up.w);
        if (cust > 0.0f) {
          const float r2 = l.color_radius.a * l.color_radius.a;
          const float falloff = 2.0f / max(d2_eff + r2 + d_eff * sqrt(d2_eff + r2), 1e-4f);
          target = regir_luma(l.color_radius.rgb) * l.direction_power.w * cust * falloff /
                   12.5663706f;
          if (lt == 2u) {
            const float ca = dot(-wi, l.direction_power.xyz);
            const float out_a = l.spot_flags.x * 0.5f;
            const float in_a = out_a * (1.0f - l.spot_flags.y);
            target *= (ca < cos(out_a)) ?
                          0.0f :
                          smoothstep(0.0f, 1.0f, (ca - cos(out_a)) / max(cos(in_a) - cos(out_a), 1e-5f));
          }
        }
      }

      target *= max(cos_c, 0.15f);
      if (target <= 1e-8f) {
        continue;
      }

      /* 无偏可见性引导：被不透明墙体/灯槽遮挡的候选灯降权 20 倍，大幅提升 ReGIR 命中率且数学期望严格无偏 */
      if (d_raw > 0.1f) {
        rayQuery vq;
        rayQueryInitialize(
            vq, srt.scene_as, gpu_RayFlagsNone, 0x01u, cpos, 1e-3f, wi, d_raw - 0.05f);
        while (rayQueryProceed(vq)) {
        }
        if (rayQueryGetIntersectionType(vq, true) != gpu_RayQueryCommittedIntersectionNone) {
          target *= 0.05f;
        }
      }

      const float cw = target / max(c_pdf, 1e-7f);
      w_sum += cw;
      if (regir_rand(rng) * w_sum <= cw) {
        win_lid = cid;
        win_target = target;
      }
    }

    ids[s_idx] = win_lid;
    ws[s_idx] = (win_lid < srt.pathtracing_data.light_count && win_target > 1e-8f) ?
                    min(w_sum / (float(M) * win_target), 1.0e7f) :
                    0.0f;
  }

  cell.flags |= 2u;
  cell.cand_lights0 = uint4(ids[0], ids[1], ids[2], ids[3]);
  cell.cand_lights1 = uint4(ids[4], ids[5], ids[6], ids[7]);
  cell.cand_weights0 = float4(ws[0], ws[1], ws[2], ws[3]);
  cell.cand_weights1 = float4(ws[4], ws[5], ws[6], ws[7]);
  srt.neeat_tile_buf[idx] = cell;
}

PipelineCompute neeat_resolve(neeat_resolve_comp);

}  // namespace eevee::pathtracing
