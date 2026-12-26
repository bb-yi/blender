/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_pathtracing_light_lib.bsl.hh"
#include "eevee_pathtracing_shared.hh"

namespace eevee::pathtracing {

struct NEEATResolveResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read_write)]] NEEATTileSlot (&neeat_tile_buf)[];
  [[storage(1, read)]] const LightRecord (&light_buf)[];
  [[storage(2, read)]] const LightBVHNode (&light_bvh_buf)[];
  [[storage(3, read)]] const uint (&light_bvh_indices_buf)[];
  [[storage(4, read)]] const float4 (&regir_onion_buf)[];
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

float regir_luma(float3 c)
{
  return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

/* 严格移植自 NVIDIA RTXDI-Library ReGIRSampling.hlsli + MathFunctions.hlsli (适配 BSL sin/cos) */
float3 regir_spherical_to_cartesian(float r, float azimuth, float elevation)
{
  float sinAz = sin(azimuth);
  float cosAz = cos(azimuth);
  float sinEl = sin(elevation);
  float cosEl = cos(elevation);
  return float3(r * cosAz * cosEl, r * sinEl, r * sinAz * cosEl);
}

float4 regir_onion_cell_to_world(const NEEATResolveResources &srt, int cellIndex)
{
  const float3 onionCenter = srt.pathtracing_data.regir_center_cell.xyz;
  const int numLayerGroups = int(srt.pathtracing_data.regir_onion_factors.x + 0.5f);
  float3 cellCenter = float3(0.0f);
  float cellRadius = 0.0f;
  if (cellIndex < 0 || numLayerGroups <= 0) {
    return float4(0.0f, 0.0f, 0.0f, -1.0f);
  }
  const float4 g0_first = srt.regir_onion_buf[0];
  if (cellIndex == 0) {
    cellCenter = onionCenter;
    cellRadius = g0_first.x;
    return float4(cellCenter, cellRadius);
  }

  cellIndex -= 1;
  float4 g0 = float4(0.0f);
  float4 g1 = float4(0.0f);
  float4 g2 = float4(0.0f);
  int layerGroupIndex = 0;
  for (; layerGroupIndex < numLayerGroups; layerGroupIndex++) {
    g0 = srt.regir_onion_buf[layerGroupIndex * 3 + 0];
    g1 = srt.regir_onion_buf[layerGroupIndex * 3 + 1];
    g2 = srt.regir_onion_buf[layerGroupIndex * 3 + 2];
    int cellsPerGroup = int(g1.y + 0.5f) * int(g0.w + 0.5f);
    if (cellIndex < cellsPerGroup) {
      break;
    }
    cellIndex -= cellsPerGroup;
  }
  if (layerGroupIndex >= numLayerGroups) {
    return float4(0.0f, 0.0f, 0.0f, -1.0f);
  }

  int cellsPerLayer = int(g1.y + 0.5f);
  int ringOffset = int(g1.z + 0.5f);
  int ringCount = int(g1.w + 0.5f);
  int layerIndex = cellIndex / max(cellsPerLayer, 1);
  cellIndex -= layerIndex * cellsPerLayer;

  float4 ring = float4(0.0f);
  int ringIndex = 0;
  for (; ringIndex < ringCount; ringIndex++) {
    ring = srt.regir_onion_buf[24 + ringOffset + ringIndex];
    int rc_off = int(ring.z + 0.5f);
    int rc_cnt = int(ring.w + 0.5f);
    if (cellIndex < rc_off + rc_cnt * ((ringIndex > 0) ? 2 : 1)) {
      break;
    }
  }
  if (ringIndex >= ringCount) {
    return float4(0.0f, 0.0f, 0.0f, -1.0f);
  }

  cellIndex -= int(ring.z + 0.5f);
  float elevation = float(ringIndex) * g2.x;
  int r_cnt = int(ring.w + 0.5f);
  if (cellIndex >= r_cnt) {
    elevation = -elevation;
    cellIndex -= r_cnt;
  }
  float azimuth = (float(cellIndex) + 0.5f) * ring.x;
  if ((layerIndex & 1) != 0) {
    azimuth += ring.x * 0.5f;
  }
  azimuth -= 3.1415926535f;

  float layerInnerRadius = g0.x * pow(g2.y, float(layerIndex));
  float layerOuterRadius = layerInnerRadius * g2.y;
  float r = (layerInnerRadius + layerOuterRadius) * 0.5f;

  cellCenter = regir_spherical_to_cartesian(r, azimuth, elevation);
  azimuth += ring.x * 0.5f;
  elevation = (elevation == 0.0f) ?
                  (g2.x * 0.5f) :
                  ((abs(elevation) - g2.x * 0.5f) * sign(elevation));
  float3 cellCorner = regir_spherical_to_cartesian(layerOuterRadius, azimuth, elevation);
  cellRadius = length(cellCorner - cellCenter);
  cellCenter += onionCenter;
  return float4(cellCenter, cellRadius);
}

[[compute, local_size(64, 1, 1)]] void neeat_resolve_comp(
    [[global_invocation_id]] const uint3 gid, [[resource_table]] NEEATResolveResources &srt)
{
  const uint idx = gid.x;
  const uint onion_cnt = srt.pathtracing_data.neeat_params.z;
  const uint regir_root = srt.pathtracing_data.light_bvh_roots.w;

  if (idx >= onion_cnt) {
    return;
  }

  NEEATTileSlot cell = {};
  cell.cand_lights0 = uint4(0xFFFFFFFFu);
  cell.cand_lights1 = uint4(0xFFFFFFFFu);
  cell.cand_probs0 = float4(0.0f);
  cell.cand_probs1 = float4(0.0f);
  cell.cand_bvh_pdf0 = float4(0.0f);
  cell.cand_bvh_pdf1 = float4(0.0f);

  const float4 cell_cwr = regir_onion_cell_to_world(srt, int(idx));
  if (cell_cwr.w < 0.0f ||
      regir_root == PT_BVH_ROOT_INVALID ||
      regir_root >= srt.pathtracing_data.light_bvh_node_count ||
      srt.pathtracing_data.light_count == 0u)
  {
    srt.neeat_tile_buf[idx] = cell;
    return;
  }

  const float3 cpos = cell_cwr.xyz;
  const float crad = cell_cwr.w;
  const uint frame = srt.pathtracing_data.neeat_params.w;
  uint rng = regir_hash(idx * 1973u ^ (frame * 2654435761u) ^ 0x4F4E494Fu);

  uint ids[8] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  float bvh_pdfs[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  float slot_weights[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  const uint M = 4u;

  /* Invalid slots retain the sentinel and receive zero proposal probability. */
  for (uint s_idx = 0u; s_idx < 8u; s_idx++) {
    uint win_lid = 0xFFFFFFFFu;
    float win_bvh_pdf = 0.0f;
    float w_sum = 0.0f;

    for (uint m = 0u; m < M; m++) {
      float u = regir_rand(rng);
      uint node_idx = regir_root;
      float c_pdf = 1.0f;
      uint cid = 0xFFFFFFFFu;
      bool found = false;

      for (int depth = 0; depth < PT_LIGHT_BVH_MAX_DEPTH; depth++) {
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
        const LightBVHNode left = srt.light_bvh_buf[node.left_or_first];
        const LightBVHNode right = srt.light_bvh_buf[node.right_or_count];
        const float il = pt_bvh_importance_ex(cpos, left.bbox_min, left.bbox_max, left.cone_axis, crad);
        const float ir = pt_bvh_importance_ex(cpos, right.bbox_min, right.bbox_max, right.cone_axis, crad);
        if (il + ir <= 0.0f) {
          break;
        }
        const float pl = pt_bvh_left_probability(il, ir);
        if (u < pl) {
          u = u / pl;
          c_pdf *= pl;
          node_idx = node.left_or_first;
        }
        else {
          u = (u - pl) / (1.0f - pl);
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
      /* RTXDI ReGIR 球体上界距离：在 3D 格子内不做死板法线剔除，允许照亮格子内任意朝向的表面 */
      const float d_eff = max(d_raw - crad, crad * 0.25f);
      const float d2_eff = d_eff * d_eff;
      float target = 0.0f;

      if (lt == 5u) {
        const float cos_e = abs(dot(wi, l.area_right.xyz));
        if (cos_e > 0.0f) {
          target = regir_luma(l.color_radius.rgb) *
                   (max(l.color_radius.a, 1e-6f) * cos_e / d2_eff);
        }
      }
      else if (lt == 4u) {
        const float cos_l = saturate(dot(-wi, l.direction_power.xyz));
        const float cust = pt_distance_attenuation(
            d_eff, l.area_up.w, l.fade_inverse_range, l.falloff_exponent, l.falloff_smooth);
        if (cos_l > 0.0f && cust > 0.0f) {
          target = regir_luma(l.color_radius.rgb) * l.direction_power.w * cos_l * cust /
                   max(3.14159265f * d2_eff, 1e-3f);
        }
      }
      else {
        const float cust = pt_distance_attenuation(
            d_eff, l.area_up.w, l.fade_inverse_range, l.falloff_exponent, l.falloff_smooth);
        if (cust > 0.0f) {
          const float r2 = l.color_radius.a * l.color_radius.a;
          const float falloff = 2.0f / max(d2_eff + r2 + d_eff * sqrt(d2_eff + r2), 1e-4f);
          target = regir_luma(l.color_radius.rgb) * l.direction_power.w * cust * falloff /
                   12.5663706f;
          if (lt == 2u) {
            const float ca = dot(-wi, l.direction_power.xyz);
            const float sin_r = min(crad / d_raw, 1.0f);
            const float out_a = min(l.spot_flags.x * 0.5f + asin(sin_r), 3.14159f);
            const float in_a = out_a * (1.0f - l.spot_flags.y);
            target *= (ca < cos(out_a)) ?
                          0.0f :
                          smoothstep(0.0f, 1.0f, (ca - cos(out_a)) / max(cos(in_a) - cos(out_a), 1e-5f));
          }
        }
      }

      if (target <= 1e-8f) {
        continue;
      }

      const float cw = target / max(c_pdf, 1e-7f);
      w_sum += cw;
      if (regir_rand(rng) * w_sum <= cw) {
        win_lid = cid;
        win_bvh_pdf = c_pdf;
      }
    }

    ids[s_idx] = win_lid;
    bvh_pdfs[s_idx] = (win_lid != 0xFFFFFFFFu) ? win_bvh_pdf : 0.0f;
    slot_weights[s_idx] = (win_lid != 0xFFFFFFFFu && w_sum > 0.0f) ? (w_sum / float(M)) : 0.0f;
  }

  uint valid_cnt = 0u;
  float total_w = 0.0f;
  for (uint k = 0u; k < 8u; k++) {
    if (ids[k] != 0xFFFFFFFFu && slot_weights[k] > 0.0f) {
      valid_cnt++;
      total_w += slot_weights[k];
    }
  }
  float probs[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  if (valid_cnt > 0u && total_w > 1e-12f) {
    float p_sum = 0.0f;
    const float u_share = 0.15f / float(valid_cnt);
    for (uint k = 0u; k < 8u; k++) {
      if (ids[k] != 0xFFFFFFFFu && slot_weights[k] > 0.0f) {
        probs[k] = 0.85f * (slot_weights[k] / total_w) + u_share;
        p_sum += probs[k];
      }
    }
    if (p_sum > 0.0f) {
      const float inv_p = 1.0f / p_sum;
      for (uint k = 0u; k < 8u; k++) {
        probs[k] *= inv_p;
      }
    }
  }

  cell.cand_lights0 = uint4(ids[0], ids[1], ids[2], ids[3]);
  cell.cand_lights1 = uint4(ids[4], ids[5], ids[6], ids[7]);
  cell.cand_probs0 = float4(probs[0], probs[1], probs[2], probs[3]);
  cell.cand_probs1 = float4(probs[4], probs[5], probs[6], probs[7]);
  cell.cand_bvh_pdf0 = float4(bvh_pdfs[0], bvh_pdfs[1], bvh_pdfs[2], bvh_pdfs[3]);
  cell.cand_bvh_pdf1 = float4(bvh_pdfs[4], bvh_pdfs[5], bvh_pdfs[6], bvh_pdfs[7]);
  srt.neeat_tile_buf[idx] = cell;
  if (gid.x == 0u && srt.pathtracing_data.neeat_params.z == 0xFFFFFFFFu) {
    imageStore(srt.sync_img, int2(0, 0), float4(0.0f));
  }
}

PipelineCompute neeat_resolve(neeat_resolve_comp);

}  // namespace eevee::pathtracing
