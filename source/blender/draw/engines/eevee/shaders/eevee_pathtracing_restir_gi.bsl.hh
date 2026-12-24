/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

struct RestirGIResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read)]] const PathTracingAux (&in_aux_buf)[];
  [[storage(1, read)]] const RestirGIReservoir (&in_restir_curr_buf)[];
  [[storage(2, read)]] const RestirGIReservoir (&in_restir_prev_buf)[];
  [[storage(3, write)]] RestirGIReservoir (&out_restir_buf)[];
  [[acceleration_structure(0)]] const accelerationStructure scene_as;
  [[sampler(0)]] const sampler2D in_pos_t_tx;
  [[sampler(1)]] const sampler2D in_norm_rough_tx;
  [[sampler(2)]] const sampler2D in_diff_tx;
  [[sampler(3)]] const sampler2D in_motion_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_diffuse_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_indirect_diffuse_img;
};

float3 rgi_safe_norm(float3 v, float3 fb)
{
  const float l = dot(v, v);
  return (l > 1e-12f) ? (v * inversesqrt(l)) : fb;
}

float rgi_luma(float3 c)
{
  return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float3 rgi_clamp_luma(float3 c, float limit)
{
  if (any(isnan(c)) || any(isinf(c))) {
    return float3(0.0f);
  }
  if (limit <= 0.0f) {
    return max(c, float3(0.0f));
  }
  const float l = rgi_luma(c);
  return (l > limit) ? (c * (limit / max(l, 1e-20f))) : max(c, float3(0.0f));
}

float3 rgi_clamp_fp16(float3 c)
{
  if (any(isnan(c)) || any(isinf(c))) {
    return float3(0.0f);
  }
  c = max(c, float3(0.0f));
  const float pk = max(c.r, max(c.g, c.b));
  return (pk > 65504.0f) ? (c * (65504.0f / pk)) : c;
}

float3 rgi_linear_to_ycocg(float3 c)
{
  return float3(dot(c, float3(0.25f, 0.5f, 0.25f)),
                dot(c, float3(0.5f, 0.0f, -0.5f)),
                dot(c, float3(-0.25f, 0.5f, -0.25f)));
}

float3 rgi_unpack_unorm10x3(uint p)
{
  return float3(float(p & 1023u), float((p >> 10u) & 1023u), float((p >> 20u) & 1023u)) *
         (1.0f / 1023.0f);
}

float3 rgi_unpack_norm(uint p)
{
  return rgi_safe_norm(rgi_unpack_unorm10x3(p) * 2.0f - 1.0f, float3(0.0f, 0.0f, 1.0f));
}

uint rgi_hash(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

float rgi_rand(uint &s)
{
  s = s * 747796405u + 2891336453u;
  const uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
  return float((w >> 22u) ^ w) * (1.0f / 4294967295.0f);
}

bool rgi_eval_target(float3 x,
                     float3 n,
                     const RestirGIReservoir samp,
                     float &out_phat,
                     float3 &out_wi,
                     float &out_cos1,
                     float &out_dist2)
{
  out_phat = 0.0f;
  out_wi = float3(0.0f, 0.0f, 1.0f);
  out_cos1 = 1.0f;
  out_dist2 = 1.0f;

  const float flag = samp.x1_dist.w;
  if (isnan(flag) || isinf(flag) || flag == 0.0f || (flag > -1.5f && flag < 0.0f)) {
    return false;
  }
  if (any(isnan(samp.rad_w)) || any(isinf(samp.rad_w))) {
    return false;
  }
  const float rad_l = rgi_luma(samp.rad_w.rgb);
  if (!(rad_l > 1e-7f)) {
    return false;
  }

  if (flag <= -1.5f) {
    out_wi = rgi_safe_norm(samp.x1_dist.xyz, float3(0.0f, 0.0f, 1.0f));
    const float cos_x = dot(n, out_wi);
    if (cos_x <= 0.05f) {
      return false;
    }
    out_phat = rad_l * cos_x;
    return true;
  }

  const float3 to_x1 = samp.x1_dist.xyz - x;
  const float d2 = dot(to_x1, to_x1);
  if (d2 <= 1e-4f) {
    return false;
  }
  const float inv_d = inversesqrt(d2);
  out_wi = to_x1 * inv_d;
  const float cos_x = dot(n, out_wi);
  if (cos_x <= 0.05f) {
    return false;
  }
  const float3 n1 = rgi_unpack_norm(samp.meta.y);
  const float cos_1 = dot(n1, -out_wi);
  if (cos_1 <= 0.05f) {
    return false;
  }
  /* 钳制 Jacobian 用的 cos1 下限 0.25：背面剔除仍 0.05，但墙角低 cos1 不再放大方差 */
  out_cos1 = max(cos_1, 0.25f);
  out_dist2 = d2;
  out_phat = rad_l * cos_x;
  return true;
}

float rgi_jacobian(float flag, float cos1_to, float d2_from, float cos1_from, float d2_to)
{
  if (flag <= -1.5f) {
    return 1.0f;
  }
  return (cos1_to * d2_from) / max(cos1_from * d2_to, 1e-6f);
}

[[compute, local_size(8, 8, 1)]] void restir_gi_comp([[global_invocation_id]] const uint3 gid,
                                                      [[resource_table]] RestirGIResources &srt)
{
  const int2 px = int2(gid.xy);
  const int2 res = int2(srt.pathtracing_data.resolution);
  if (px.x >= res.x || px.y >= res.y) {
    return;
  }

  const uint idx = uint(px.y) * uint(res.x) + uint(px.x);
  const bool dlss_rr_mode = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_DLSS_RR_MODE) != 0u;
  const PathTracingAux aux = srt.in_aux_buf[idx];

  /* DLSS-RR 模式下稳态像素（>=2.5 帧历史）直接直通，只对新露出/解遮挡区做单向大核矢量空间复用 */
  if (dlss_rr_mode && aux.psr_throughput.w >= 2.5f) {
    return;
  }

  const RestirGIReservoir r_curr = srt.in_restir_curr_buf[idx];

  /* 不符合 ReSTIR GI 条件的像素（天空 / 玻璃 / PSR）清零输出蓄水池并保持原图像不变 */
  if (r_curr.meta.z == 0u) {
    if (!dlss_rr_mode) {
      RestirGIReservoir empty_r;
      empty_r.x1_dist = float4(0.0f);
      empty_r.rad_w = float4(0.0f);
      empty_r.x0_vz = float4(0.0f);
      empty_r.meta = uint4(0u);
      srt.out_restir_buf[idx] = empty_r;
    }
    return;
  }

  const float4 pos_t = texelFetch(srt.in_pos_t_tx, px, 0);
  const float4 nr = texelFetch(srt.in_norm_rough_tx, px, 0);
  const float4 diff = texelFetch(srt.in_diff_tx, px, 0);
  const float4 motion = texelFetch(srt.in_motion_tx, px, 0);
  const float3 x0 = pos_t.xyz;
  const float3 n0 = rgi_safe_norm(nr.xyz, float3(0.0f, 0.0f, 1.0f));
  const float vz0 = abs(motion.w);
  const float eps = max(2e-4f, vz0 * 2e-5f);

  uint rng = rgi_hash((uint(px.x) * 1973u + uint(px.y) * 9277u) ^
                      (srt.pathtracing_data.sample_index * 2654435761u) ^ 0x52474931u);

  const float m_curr = uintBitsToFloat(r_curr.meta.z);
  float phat0_curr = 0.0f;
  float3 wi0_curr = float3(0.0f);
  float cos1_0_curr = 1.0f;
  float d2_0_curr = 1.0f;
  rgi_eval_target(x0, n0, r_curr, phat0_curr, wi0_curr, cos1_0_curr, d2_0_curr);

  /* Stage A: 轻量化时间重投影，同时记录像素时间龄 temp_age 供 Disocclusion 自适应半径与随机去相关使用 */
  RestirGIReservoir r_temp = r_curr;
  float m0 = m_curr;
  float w0 = r_curr.rad_w.w;
  float phat0_0 = phat0_curr;
  float3 wi0_0 = wi0_curr;
  float cos1_0_0 = cos1_0_curr;
  float d2_0_0 = d2_0_curr;
  float temp_age = 0.0f;
  bool picked_prev = false;

  const bool reset_hist = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_RESET_RESTIR_GI) != 0u;
  const float mv_len = length(motion.xy);
  const float m_prev_cap = (mv_len > 4.0f) ? 1.5f : ((mv_len > 1.5f) ? 4.0f : 12.0f);
  const float2 prev_px_f = float2(px) + float2(0.5f) + float2(motion.x, -motion.y);
  const int2 prev_px = int2(floor(prev_px_f));
  if (!dlss_rr_mode && !reset_hist && prev_px.x >= 0 && prev_px.y >= 0 && prev_px.x < res.x &&
      prev_px.y < res.y)
  {
    const uint pidx = uint(prev_px.y) * uint(res.x) + uint(prev_px.x);
    const RestirGIReservoir r_prev = srt.in_restir_prev_buf[pidx];
    const float m_prev = min(uintBitsToFloat(r_prev.meta.z), m_prev_cap);
    if (m_prev > 0.0f) {
      const float3 prev_n0 = rgi_unpack_norm(r_prev.meta.x);
      const float prev_vz = r_prev.x0_vz.w;
      const float exp_prev_vz = vz0 + motion.z;
      const bool geo_ok = (dot(n0, prev_n0) >= 0.90f) &&
                          (abs(prev_vz - exp_prev_vz) <= max(0.08f, vz0 * 0.05f));
      if (geo_ok) {
        /* 从上一帧 meta.x/y 高 2 位读取时间龄，供 Disocclusion 自适应半径与随机去相关；meta.w 全程只存 vol_tr */
        const uint prev_age_i = ((r_prev.meta.x >> 30u) & 3u) | (((r_prev.meta.y >> 30u) & 3u) << 2u);
        temp_age = float(min(prev_age_i + 1u, 8u));

        float phat_0_p = 0.0f;
        float cos1_0_p = 1.0f;
        float d2_0_p = 1.0f;
        float3 wi_p = float3(0.0f);
        const bool ok_0p = rgi_eval_target(x0, n0, r_prev, phat_0_p, wi_p, cos1_0_p, d2_0_p);

        float phat_p_p = 0.0f;
        float cos1_p_p = 1.0f;
        float d2_p_p = 1.0f;
        float3 wi_pp = float3(0.0f);
        const bool ok_pp = rgi_eval_target(
            r_prev.x0_vz.xyz, prev_n0, r_prev, phat_p_p, wi_pp, cos1_p_p, d2_p_p);

        if (ok_0p && ok_pp) {
          const float j_p_to_0 = rgi_jacobian(
              r_prev.x1_dist.w, cos1_0_p, d2_p_p, cos1_p_p, d2_0_p);
          if (j_p_to_0 >= 0.50f && j_p_to_0 <= 1.50f) {
            const float max_vt = (r_prev.x1_dist.w <= -1.5f) ?
                                     1.0e20f :
                                     max(sqrt(d2_0_p) - eps * 2.0f, 0.0f);
            rayQuery vq_t;
            rayQueryInitialize(
                vq_t, srt.scene_as, gpu_RayFlagsNone, 0xFFu, x0 + n0 * eps, 1e-4f, wi_p, max_vt);
            while (rayQueryProceed(vq_t)) {
            }
            if (rayQueryGetIntersectionType(vq_t, true) == gpu_RayQueryCommittedIntersectionNone) {
              float phat_p_c = 0.0f;
              float cos1_p_c = 1.0f;
              float d2_p_c = 1.0f;
              float3 wi_pc = float3(0.0f);
              float j_0_to_p = 1.0f;
              if (rgi_eval_target(
                      r_prev.x0_vz.xyz, prev_n0, r_curr, phat_p_c, wi_pc, cos1_p_c, d2_p_c))
              {
                j_0_to_p = clamp(
                    rgi_jacobian(r_curr.x1_dist.w, cos1_p_c, d2_0_curr, cos1_0_curr, d2_p_c),
                    0.25f,
                    2.2f);
              }
              const float d_curr = m_curr * phat0_curr + m_prev * phat_p_c * j_0_to_p;
              const float d_prev = m_prev * phat_p_p + m_curr * phat_0_p * j_p_to_0;
              const float mis_c = (d_curr > 1e-12f) ? ((m_curr * phat0_curr) / d_curr) : 0.0f;
              const float mis_p = (d_prev > 1e-12f) ? ((m_prev * phat_p_p) / d_prev) : 0.0f;
              const float wc = mis_c * phat0_curr * r_curr.rad_w.w;
              const float wp = mis_p * phat_0_p * r_prev.rad_w.w * j_p_to_0;
              const float wsum_t = wc + wp;
              m0 = min(m_curr + m_prev, m_prev_cap);
              if (wsum_t > 1e-12f) {
                if (rgi_rand(rng) * wsum_t <= wp) {
                  r_temp = r_prev;
                  phat0_0 = phat_0_p;
                  wi0_0 = wi_p;
                  cos1_0_0 = cos1_0_p;
                  d2_0_0 = d2_0_p;
                  picked_prev = true;
                }
                w0 = min(wsum_t / max(phat0_0, 1e-8f), 4.0f);
              }
              else {
                w0 = 0.0f;
              }
            }
          }
        }
      }
    }
  }

  /* 收紧重投影失败区域的最大搜索半径至 3.0px，防止跨越几何边缘带入异相能量造成狂闪；
   * 降低采样数至 3，大幅缩减 Disocclusion 阶段的 GPU 耗时。 */
  /* ReSTIR PT Enhanced: 对称 Pairwise MIS + Duplication 去重抑制 + 两段式大半径单向稳态借光 */
  const float disocc_t = saturate(temp_age * 0.25f);
  const int K = dlss_rr_mode ? 8 : 3;
  const float base_radius = dlss_rr_mode ? 10.0f : mix(3.0f, 1.2f, disocc_t);
  const float c_curr_pair = dlss_rr_mode ? clamp(1.0f + aux.psr_throughput.w, 1.0f, 4.0f) : m0;
  const float rot0 = rgi_rand(rng) * 6.2831853f;
  RestirGIReservoir winner = r_temp;
  float phat_win = phat0_0;
  float w_sum = 0.0f;
  float m_sum = m0;
  float mis_canon = 0.0f;
  float3 gi_accum = float3(0.0f);
  uint seen_x1_h[8] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};

  for (int k = 0; k < 8; k++) {
    if (k >= K) {
      break;
    }
    const float ang = rot0 + (float(k) + rgi_rand(rng)) * (6.2831853f / float(K));
    float rad = 1.0f;
    if (dlss_rr_mode) {
      /* 兼顾 50% 低分辨率下的窄缝几何安全：局部 1.5..6px + 中距 6..14px，不再跨越 56px 抓错墙面 */
      rad = (k < 4) ? (mix(1.5f, 6.0f, (float(k) + rgi_rand(rng)) * 0.25f)) :
                      (mix(6.0f, 14.0f, (float(k - 4) + rgi_rand(rng)) * 0.25f));
    }
    else {
      rad = sqrt((float(k) + rgi_rand(rng)) / float(K)) * base_radius + 1.0f;
    }
    int2 qpx = px + int2(round(float2(cos(ang), sin(ang)) * rad));
    if (qpx.x < 0) {
      qpx.x = -qpx.x;
    }
    else if (qpx.x >= res.x) {
      qpx.x = 2 * res.x - 2 - qpx.x;
    }
    if (qpx.y < 0) {
      qpx.y = -qpx.y;
    }
    else if (qpx.y >= res.y) {
      qpx.y = 2 * res.y - 2 - qpx.y;
    }
    qpx = clamp(qpx, int2(0), res - 1);
    if (qpx.x == px.x && qpx.y == px.y) {
      mis_canon += 1.0f / float(K);
      continue;
    }
    const uint qidx = uint(qpx.y) * uint(res.x) + uint(qpx.x);
    const RestirGIReservoir rq = srt.in_restir_curr_buf[qidx];
    const float mq = uintBitsToFloat(rq.meta.z);
    if (mq <= 0.0f) {
      mis_canon += 1.0f / float(K);
      continue;
    }
    const float3 nq = rgi_unpack_norm(rq.meta.x);
    const float vzq = rq.x0_vz.w;
    const float ndot = dot(n0, nq);
    const float dz = abs(vz0 - vzq);
    const float ndot_min = dlss_rr_mode ? 0.85f : 0.70f;
    const float dz_max = dlss_rr_mode ? clamp(vz0 * 0.06f, 0.015f, 0.08f) : max(0.15f, vz0 * 0.10f);
    if (ndot < ndot_min || dz > dz_max) {
      mis_canon += 1.0f / float(K);
      continue;
    }
    const float compat = pow(saturate(ndot), 8.0f) * exp(-dz / max(0.05f * vz0, 0.02f));
    float mq_eff = mq * compat;
    if (dlss_rr_mode) {
      const float q_hist = srt.in_aux_buf[qidx].psr_throughput.w;
      const float c_donor = clamp(1.0f + q_hist * 0.75f, 1.0f, 4.0f) * compat;
      /* 在线 Duplication Suppression：若多个邻居命中同一 0.5m 空间块，降低其置信权重防泥巴复制 */
      const uint x1_h = rgi_hash(
          uint(int(floor(rq.x1_dist.x * 2.0f))) * 73856093u ^
          uint(int(floor(rq.x1_dist.y * 2.0f))) * 19349663u ^
          uint(int(floor(rq.x1_dist.z * 2.0f))) * 83492791u) | 1u;
      seen_x1_h[k] = x1_h;
      uint dup_cnt = 1u;
      for (int p = 0; p < k; p++) {
        if (seen_x1_h[p] == x1_h) {
          dup_cnt++;
        }
      }
      mq_eff = c_donor * inversesqrt(float(dup_cnt));
    }

    float phat_0_q = 0.0f;
    float cos1_0_q = 1.0f;
    float d2_0_q = 1.0f;
    float3 wi_0q = float3(0.0f);
    const bool ok_0q = rgi_eval_target(x0, n0, rq, phat_0_q, wi_0q, cos1_0_q, d2_0_q);

    float phat_q_q = 0.0f;
    float cos1_q_q = 1.0f;
    float d2_q_q = 1.0f;
    float3 wi_qq = float3(0.0f);
    const bool ok_qq = rgi_eval_target(rq.x0_vz.xyz, nq, rq, phat_q_q, wi_qq, cos1_q_q, d2_q_q);

    float j_q_to_0 = 0.0f;
    if (ok_0q && ok_qq) {
      j_q_to_0 = rgi_jacobian(rq.x1_dist.w, cos1_0_q, d2_q_q, cos1_q_q, d2_0_q);
    }
    if (!ok_0q || !ok_qq || j_q_to_0 < 0.50f || j_q_to_0 > 1.50f) {
      mis_canon += 1.0f / float(K);
      continue;
    }

    const float max_vs = (rq.x1_dist.w <= -1.5f) ? 1.0e20f :
                                                    max(sqrt(d2_0_q) - eps * 2.0f, 0.0f);
    rayQuery vq_s;
    rayQueryInitialize(
        vq_s, srt.scene_as, gpu_RayFlagsNone, 0xFFu, x0 + n0 * eps, 1e-4f, wi_0q, max_vs);
    while (rayQueryProceed(vq_s)) {
    }
    if (rayQueryGetIntersectionType(vq_s, true) != gpu_RayQueryCommittedIntersectionNone) {
      mis_canon += 1.0f / float(K);
      continue;
    }

    const float denom_q = mq_eff * phat_q_q + c_curr_pair * phat_0_q * j_q_to_0;
    const float mis_q = (denom_q > 1e-12f) ? ((mq_eff * phat_q_q) / denom_q) : 0.0f;
    const float cos_0_q = max(dot(n0, wi_0q), 0.0f);
    const float3 gi_q = rq.rad_w.rgb * (cos_0_q * 0.318309886f * rq.rad_w.w * j_q_to_0);
    if (!any(isnan(gi_q)) && !any(isinf(gi_q)) && !isnan(mis_q) && !isinf(mis_q)) {
      gi_accum += (mis_q / float(K)) * gi_q;
    }

    const float w_q = (mis_q / float(K)) * phat_0_q * rq.rad_w.w * j_q_to_0;
    w_sum += w_q;
    if (w_q > 0.0f && rgi_rand(rng) * w_sum <= w_q) {
      winner = rq;
      phat_win = phat_0_q;
    }

    float phat_q_0 = 0.0f;
    float cos1_q_0 = 1.0f;
    float d2_q_0 = 1.0f;
    float3 wi_q0 = float3(0.0f);
    float j_0_to_q = 0.0f;
    if (rgi_eval_target(rq.x0_vz.xyz, nq, r_temp, phat_q_0, wi_q0, cos1_q_0, d2_q_0)) {
      j_0_to_q = rgi_jacobian(r_temp.x1_dist.w, cos1_q_0, d2_0_0, cos1_0_0, d2_q_0);
      if (j_0_to_q < 0.50f || j_0_to_q > 1.50f) {
        phat_q_0 = 0.0f;
      }
      else {
        const float eps_q = max(2e-4f, vzq * 2e-5f);
        const float max_vc = (r_temp.x1_dist.w <= -1.5f) ? 1.0e20f :
                                                             max(sqrt(d2_q_0) - eps_q * 2.0f, 0.0f);
        rayQuery vq_c;
        rayQueryInitialize(vq_c,
                           srt.scene_as,
                           gpu_RayFlagsNone,
                           0xFFu,
                           rq.x0_vz.xyz + nq * eps_q,
                           1e-4f,
                           wi_q0,
                           max_vc);
        while (rayQueryProceed(vq_c)) {
        }
        if (rayQueryGetIntersectionType(vq_c, true) != gpu_RayQueryCommittedIntersectionNone) {
          phat_q_0 = 0.0f;
        }
      }
    }
    const float denom_0 = c_curr_pair * phat0_0 + mq_eff * phat_q_0 * j_0_to_q;
    mis_canon += (1.0f / float(K)) * ((denom_0 > 1e-12f) ? ((c_curr_pair * phat0_0) / denom_0) : 1.0f);
    m_sum += mq_eff;
  }

  const float cos_0_0 = max(dot(n0, wi0_0), 0.0f);
  const float3 gi_0 = (w0 > 0.0f && phat0_0 > 0.0f) ?
                          (r_temp.rad_w.rgb * (cos_0_0 * 0.318309886f * w0)) :
                          float3(0.0f);
  if (!dlss_rr_mode) {
    gi_accum += mis_canon * gi_0;
  }

  const float w_canon = mis_canon * phat0_0 * w0;
  w_sum += w_canon;
  if (w_canon > 0.0f && rgi_rand(rng) * w_sum <= w_canon) {
    winner = r_temp;
    phat_win = phat0_0;
  }

  /* 只将纯时间结果 r_temp 写回下一帧；DLSS-RR 模式下不走时间循环，无需写回 */
  if (!dlss_rr_mode) {
    const uint age_i = uint(clamp(temp_age, 0.0f, 8.0f));
    RestirGIReservoir out_r = r_temp;
    out_r.x0_vz = float4(x0, vz0);
    out_r.rad_w.w = min(w0, 4.0f);
    out_r.meta.x = (r_curr.meta.x & 0x3FFFFFFFu) | ((age_i & 3u) << 30u);
    out_r.meta.y = (r_temp.meta.y & 0x3FFFFFFFu) | (((age_i >> 2u) & 3u) << 30u);
    out_r.meta.z = floatBitsToUint(min(m0, 12.0f));
    out_r.meta.w = r_curr.meta.w;
    srt.out_restir_buf[idx] = out_r;
  }

  /* 仅当不在 Guide/Direct 调试视图时更新 out_diffuse_img */
  const float dbg_m = srt.pathtracing_data.pt_tuning_f.z;
  const bool is_dbg_guide = (dbg_m >= 8.5f) ||
                            (dlss_rr_mode &&
                             ((dbg_m >= 5.5f && dbg_m < 6.5f) || (dbg_m >= 7.5f && dbg_m < 8.5f)));
  if (is_dbg_guide) {
    return;
  }

  /* DLSS-RR 下用完整 6-SPP 成果 (aux.spec_factor.rgb) 承接 mis_canon，绝不浪费 5/6 射线 */
  float3 gi_in = gi_accum;
  const float3 vol_tr = rgi_unpack_unorm10x3(r_curr.meta.w);
  const float3 own_6spp = max(aux.spec_factor.rgb, float3(0.0f));
  const float3 new_indir_diff = dlss_rr_mode ?
                                    (mis_canon * own_6spp +
                                     max(diff.rgb, float3(0.0f)) * gi_in * vol_tr) :
                                    (max(diff.rgb, float3(0.0f)) * gi_in * vol_tr);

  const int2 nrd_px = int2(px.x, res.y - 1 - px.y);
  if ((srt.pathtracing_data.pad0 & (PT_DATA_FLAG_NPR_COMPONENTS | PT_DATA_FLAG_SHARED_LIGHTING)) ==
      PT_DATA_FLAG_NPR_COMPONENTS)
  {
    imageStore(srt.out_indirect_diffuse_img,
               px,
               float4(rgi_clamp_fp16(new_indir_diff + max(aux.emission.rgb, float3(0.0f))), 1.0f));
  }

  if (dlss_rr_mode) {
    /* 与 composite 曝光还原配套：DLSS-RR 输入端先乘曝光 */
    const float dlss_exp = max(srt.pathtracing_data.pt_tuning_f.w, 1e-4f);
    const float3 base_non_diff = aux.psr_throughput.rgb;
    const float auto_cap = clamp(
        rgi_luma(base_non_diff) * 8.0f, 4.0f / dlss_exp, 20.0f / dlss_exp);
    const float indir_cap = (srt.pathtracing_data.clamp_indirect > 0.0f) ?
                                srt.pathtracing_data.clamp_indirect :
                                auto_cap;
    const float3 indir_diff_c = rgi_clamp_luma(new_indir_diff, indir_cap);
    imageStore(srt.out_diffuse_img,
               nrd_px,
               float4(rgi_clamp_fp16((base_non_diff + indir_diff_c * srt.pathtracing_data.indirect_scale) *
                                    dlss_exp), 1.0f));
  }
  else {
    const float nrd_lim = (srt.pathtracing_data.clamp_indirect > 0.0f) ?
                              max(srt.pathtracing_data.clamp_indirect * 4.0f, 64.0f) :
                              256.0f;
    const float3 diff_factor = aux.diff_factor.rgb;
    const float3 diff_tot = new_indir_diff + max(aux.psr_throughput.rgb, float3(0.0f));
    const float3 diff_in = rgi_clamp_fp16(rgi_clamp_luma(diff_tot / diff_factor, nrd_lim));
    imageStore(srt.out_diffuse_img,
               nrd_px,
               float4(rgi_linear_to_ycocg(diff_in), aux.psr_throughput.w));
  }
}

PipelineCompute restir_gi(restir_gi_comp);

}  // namespace eevee::pathtracing
