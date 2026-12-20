/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_pathtracing_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_velocity_shared.hh"

namespace eevee::pathtracing {

uint unpack_regir_hash(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

struct UnpackResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read)]] const InstanceRecord (&instance_buf)[];
  [[acceleration_structure(0)]] const accelerationStructure scene_as;
  [[sampler(0)]] const sampler2D in_depth_tx;
  [[sampler(1)]] const sampler2D in_vector_tx;
  [[sampler(2)]] const sampler2D in_emission_tx;
  [[image(0, write, SFLOAT_32_32_32_32)]] image2D out_pos_t_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_norm_rough_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_diff_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D out_spec_img;
  [[image(4, write, SFLOAT_16_16_16_16)]] image2D out_emis_trans_img;
  [[image(5, write, SFLOAT_16_16_16_16)]] image2D out_motion_img;
  [[image(6, write, SFLOAT_16_16_16_16)]] image2D out_trans_img;
  [[storage(1, write)]] PathTracingAux (&out_aux_buf)[];
  [[storage(2, read_write)]] NEEATTileSlot (&out_regir_buf)[];
};

[[compute, local_size(8, 8, 1)]] void unpack_comp(
    [[global_invocation_id]] const uint3 gid,
    [[resource_table]] UnpackResources &srt,
    [[resource_table]] const draw::View &views,
    [[resource_table]] const gbuffer::Reader &gbuf_reader)
{
  const int2 px = int2(gid.xy);
  const int2 res = int2(srt.pathtracing_data.resolution);
  if (px.x >= res.x || px.y >= res.y) {
    return;
  }

  const int2 full_res = int2(
      (srt.pathtracing_data.pt_pad1 > 0u) ? srt.pathtracing_data.pt_pad1 : uint(res.x),
      (srt.pathtracing_data.pt_pad2 > 0u) ? srt.pathtracing_data.pt_pad2 : uint(res.y));
  const float2 uv_trace = (float2(px) + 0.5f) / float2(res);
  const int2 src_px = clamp(int2(floor(uv_trace * float2(full_res))), int2(0), full_res - 1);
  const float2 uv_src = (float2(src_px) + 0.5f) / float2(full_res);
  const ViewMatrices view = views.get(0);
  const float3 ro = view.point_screen_to_world(float3(uv_trace, 0.0f));
  const float raw_d = texelFetch(srt.in_depth_tx, src_px, 0).r;
  const gbuffer::Layers gbuf = gbuf_reader.read_layers(src_px);
  const float3 sky_or_em = max(texelFetch(srt.in_emission_tx, src_px, 0).rgb, float3(0.0f));

  if (raw_d <= 0.0f || gbuf.header.is_empty()) {
    const float3 far_wp = view.point_screen_to_world(float3(uv_trace, 1.0f));
    const float3 sky_dir = (length(far_wp - ro) > 1e-6f) ? normalize(far_wp - ro) :
                                                           float3(0.0f, 0.0f, -1.0f);
    const float4 sky_wp = float4(ro + sky_dir * 1.0e4f, 1.0f);
    const float4 prev_c = srt.pathtracing_data.prev_view_to_clip *
                          (srt.pathtracing_data.prev_world_to_view * sky_wp);
    const float4 curr_c = srt.pathtracing_data.curr_view_to_clip *
                          (srt.pathtracing_data.curr_world_to_view * sky_wp);
    float2 sky_mv = float2(0.0f);
    if (prev_c.w > 1e-6f && curr_c.w > 1e-6f) {
      const float2 puv = prev_c.xy / prev_c.w * 0.5f + 0.5f;
      const float2 cuv = curr_c.xy / curr_c.w * 0.5f + 0.5f;
      sky_mv = float2((puv.x - cuv.x) * float(res.x), -(puv.y - cuv.y) * float(res.y));
    }
    imageStore(srt.out_pos_t_img, px, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStore(srt.out_norm_rough_img, px, float4(0.0f, 0.0f, 1.0f, 1.0f));
    imageStore(srt.out_diff_img, px, float4(0.0f));
    imageStore(srt.out_spec_img, px, float4(0.0f));
    imageStore(srt.out_emis_trans_img, px, float4(sky_or_em, 0.0f));
    imageStore(srt.out_motion_img, px, float4(sky_mv, 0.0f, 1.0e10f));
    imageStore(srt.out_trans_img, px, float4(0.0f));
    PathTracingAux sky_aux;
    sky_aux.diff_factor = float4(0.0f);
    sky_aux.spec_factor = float4(0.0f);
    sky_aux.emission = float4(0.0f, 0.0f, 0.0f, -1.0f);
    sky_aux.psr_throughput = float4(0.0f, 0.0f, 0.0f, -1.0f);
    srt.out_aux_buf[uint(px.y) * uint(res.x) + uint(px.x)] = sky_aux;
    return;
  }

  const float4 vp = texelFetch(srt.in_vector_tx, src_px, 0);
  const bool has_vel = (vp.x != VELOCITY_INVALID) && (abs(vp.x) > 1e-6f || abs(vp.y) > 1e-6f);
  /* 全分辨率也做精确光线对齐：消除深度缓冲 Z 量化导致的主表面偏移，并省掉 pt_trace_pixel 冗余求交 */
  const bool need_snap = true;

  const float3 ro_snap = view.point_screen_to_world(float3(uv_src, 0.0f));
  const float3 wp_approx = view.point_screen_to_world(float3(uv_src, reverse_z::read(raw_d)));
  const float t_approx = length(wp_approx - ro_snap);
  float3 wp = wp_approx;
  float hit_t = t_approx;
  uint snapped_inst_id = 0xFFFFFFFFu;
  uint snapped_prim_idx = 0xFFFFFFFFu;
  if (need_snap) {
    /* 必须沿 uv_src 而不是 uv_trace 抓点，防止 75%/67%/50% 下越过墙角/门框缝隙打到墙背面造成漏光细线 */
    const float3 p_mid = view.point_screen_to_world(float3(uv_src, 0.999f));
    const float3 ray_dir_raw = p_mid - ro_snap;
    const float3 ray_dir = (dot(ray_dir_raw, ray_dir_raw) > 1e-12f) ?
                               normalize(ray_dir_raw) :
                               float3(0.0f, 0.0f, -1.0f);
    /* 容差再收紧：减少误吸附前景透明树叶 */
    const float tol = max(0.015f, t_approx * 0.005f);
    const float t_cur = max(0.0f, t_approx - tol);
    const float t_max_q = t_approx + tol;
    if (t_cur < t_max_q) {
      rayQuery snap_q;
      rayQueryInitialize(
          snap_q, srt.scene_as, gpu_RayFlagsNone, 0xFFu, ro_snap, t_cur, ray_dir, t_max_q);
      while (rayQueryProceed(snap_q)) {
      }
      if (rayQueryGetIntersectionType(snap_q, true) != gpu_RayQueryCommittedIntersectionNone) {
        const float qt = rayQueryGetIntersectionT(snap_q, true);
        wp = ro_snap + ray_dir * qt;
        hit_t = qt;
        snapped_inst_id = rayQueryGetIntersectionInstanceCustomIndex(snap_q, true);
        snapped_prim_idx = rayQueryGetIntersectionPrimitiveIndex(snap_q, true);
      }
    }
  }
  const float vz = view.point_world_to_view(wp).z;

  float3 diff_col = float3(0.0f);
  float3 spec_col = float3(0.0f);
  float3 trans_col = float3(0.0f);
  float3 n_out = float3(0.0f, 0.0f, 1.0f);
  float r_spec_sum = 0.0f;
  float w_spec_sum = 0.0f;
  float r_trans = 1.0f;
  bool has_spec = false;
  bool has_trans = false;
  bool is_thin_glass = false;
  float trans_out = 0.0f;
  float ior_out = 1.5f;
  float w_best = -1.0f;

  const uchar cnt = gbuf.header.closure_len();
  const uint3 bins = gbuf.header.bin_index_per_layer();
  for (int i = 0; i < 3; i++) {
    if (i < int(cnt)) {
      ClosureUndetermined cl = gbuf.layer[i];
      if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_NPR_COMPONENTS) != 0u &&
          !gbuf.header.has_npr_payload() && cl.type != CLOSURE_NONE_ID)
      {
        cl.color = gbuf_reader.read_npr_radiance(src_px, GBUF_NPR_COLOR_LAYER + bins[i]);
      }
      const float w = max(cl.color.x, max(cl.color.y, cl.color.z));
      if (w > w_best) {
        w_best = w;
        n_out = cl.N;
      }
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID) {
        diff_col += cl.color;
      }
      else if (cl.type == CLOSURE_BSDF_TRANSLUCENT_ID) {
        /* 半透材质（窗帘、树叶、纸张）是漫反射透射，绝不能标为 thin_glass 去做折射 */
        trans_col += cl.color;
        trans_out = max(trans_out, max(w, 0.02f));
        has_trans = true;
        is_thin_glass = false;
      }
      else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
        spec_col += cl.color;
        /* 按反射能量加权平均粗糙度，防止微弱清漆(coat=0.04)把底层粗糙塑料/车漆压成 0.03 镜面 */
        const float rc = clamp(cl.data.x, 0.0f, 1.0f);
        const float rw = max(w, 1e-4f);
        r_spec_sum += rc * rw;
        w_spec_sum += rw;
        has_spec = true;
      }
      else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID ||
               cl.type == CLOSURE_BSDF_THIN_GLASS_TRANSMISSION_ID)
      {
        trans_col += cl.color;
        has_trans = true;
        trans_out = max(trans_out, max(w, 0.02f));
        r_trans = min(r_trans, clamp(cl.data.x, 0.0f, 1.0f));
        if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) {
          ior_out = max(cl.data.y, 1.0f);
        }
        else {
          is_thin_glass = true;
        }
      }
    }
  }
  const float r_spec = has_spec ? (r_spec_sum / max(w_spec_sum, 1e-5f)) : 1.0f;
  const float r_out = has_trans ? (has_spec ? min(r_spec, r_trans) : r_trans) : r_spec;
  /* 玻璃材质没有漫反射底色，把透射染色借存�? out_diff_img.rgb 中供 Slang 读取 */
  /* 保留半透混合材质的漫反射+透射能量；纯玻璃材质由 trans_col 主导 */

  /* 屏幕运动矢量 + 动态物体上一帧世界位�? (用于准确 mv_z) */
  float2 mv_px = float2(0.0f);
  float3 prev_wp = wp;
  if (has_vel) {
    mv_px = float2(vp.x * 100.0f * float(res.x), -vp.y * 100.0f * float(res.y));
    if (snapped_inst_id < srt.pathtracing_data.instance_count) {
      const InstanceRecord inst = srt.instance_buf[snapped_inst_id];
      prev_wp = (inst.prev_object_to_world *
                 (inverse(inst.object_to_world) * float4(wp, 1.0f)))
                    .xyz;
    }
  }
  else {
    const float4 prev_c = srt.pathtracing_data.prev_view_to_clip *
                          (srt.pathtracing_data.prev_world_to_view * float4(prev_wp, 1.0f));
    const float4 curr_c = srt.pathtracing_data.curr_view_to_clip *
                          (srt.pathtracing_data.curr_world_to_view * float4(wp, 1.0f));
    if (prev_c.w > 1e-6f && curr_c.w > 1e-6f) {
      const float2 puv = prev_c.xy / prev_c.w * 0.5f + 0.5f;
      const float2 cuv = curr_c.xy / curr_c.w * 0.5f + 0.5f;
      mv_px = float2((puv.x - cuv.x) * float(res.x), -(puv.y - cuv.y) * float(res.y));
    }
  }
  const float prev_vz = (srt.pathtracing_data.prev_world_to_view * float4(prev_wp, 1.0f)).z;
  const float mv_z = abs(prev_vz) - abs(vz);

  imageStore(srt.out_pos_t_img, px, float4(wp, hit_t));
  imageStore(srt.out_norm_rough_img, px, float4(n_out, r_out));
  imageStore(srt.out_diff_img, px, float4(diff_col, w_best));
  imageStore(srt.out_spec_img, px, float4(spec_col, ior_out));
  imageStore(srt.out_emis_trans_img, px, float4(sky_or_em, trans_out));
  imageStore(srt.out_motion_img, px, float4(mv_px, mv_z, vz));
  imageStore(srt.out_trans_img, px, float4(trans_col, is_thin_glass ? 1.0f : 0.0f));
  const bool valid_ids = (snapped_inst_id < (1u << 24u)) && (snapped_prim_idx < (1u << 24u));
  PathTracingAux hit_aux;
  hit_aux.diff_factor = float4(0.0f);
  hit_aux.spec_factor = float4(0.0f);
  hit_aux.emission = float4(0.0f, 0.0f, 0.0f, valid_ids ? float(snapped_inst_id) : -1.0f);
  hit_aux.psr_throughput = float4(0.0f, 0.0f, 0.0f, valid_ids ? float(snapped_prim_idx) : -1.0f);
  srt.out_aux_buf[uint(px.y) * uint(res.x) + uint(px.x)] = hit_aux;

  /* 每 2x2 块抽 1 个像素登记活跃 3D 单元（每帧轮换相位，原子竞争降为 1/4 且 100% 覆盖主表面） */
  const uint regir_cap = srt.pathtracing_data.neeat_params.z;
  const uint sub_phase = srt.pathtracing_data.sample_index & 3u;
  const uint sub_id = (uint(px.x) & 1u) | ((uint(px.y) & 1u) << 1u);
  if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_USE_REGIR) != 0u &&
      (srt.pathtracing_data.pad0 & PT_DATA_FLAG_RESET_NEEAT) == 0u &&
      regir_cap > 1u && sub_id == sub_phase)
  {
    const float3 cam_p = view.position();
    const float dist = max(length(wp - cam_p), 0.5f);
    const int lvl = clamp(int(floor(log2(dist))), 0, 12);
    const float cell_sz = 0.25f * max(srt.pathtracing_data.pt_tuning_f.x, 0.25f) * exp2(float(lvl));
    const int3 ip = int3(floor(wp / cell_sz));
    const float3 nn = (dot(n_out, n_out) > 1e-12f) ? normalize(n_out) : float3(0.0f, 0.0f, 1.0f);
    const int3 inorm = clamp(int3(round(nn)) + int3(1), int3(0), int3(2));
    const uint n_code = uint(inorm.x + inorm.y * 3 + inorm.z * 9);
    uint klo = unpack_regir_hash(uint(ip.x) * 73856093u ^ uint(ip.y) * 19349663u ^
                                 uint(ip.z) * 83492791u ^ uint(lvl) * 2654435761u);
    if (klo == 0u) {
      klo = 1u;
    }
    uint khi = unpack_regir_hash(uint(ip.x + 17) * 2971215073u ^ uint(ip.y - 31) * 480752697u ^
                                 uint(ip.z + 13) * 1000000007u) ^
               (n_code << 16u) ^ (uint(lvl) << 24u);
    khi |= 0x80000000u;

    const uint mask = regir_cap - 1u;
    uint slot_i = unpack_regir_hash(klo ^ khi) & mask;
    for (uint probe = 0u; probe < 8u; probe++) {
      const uint prev_lo = atomicCompSwap(srt.out_regir_buf[slot_i].key_lo, 0u, klo);
      if (prev_lo == 0u) {
        atomicExchange(srt.out_regir_buf[slot_i].key_hi, khi);
        srt.out_regir_buf[slot_i].cell_pos_r = float4(wp + nn * 0.03f, cell_sz * 0.5f);
        srt.out_regir_buf[slot_i].cell_norm_pad = float4(nn, 0.0f);
        srt.out_regir_buf[slot_i].age = 0u;
        srt.out_regir_buf[slot_i].cand_lights0 = uint4(0xFFFFFFFFu);
        srt.out_regir_buf[slot_i].cand_lights1 = uint4(0xFFFFFFFFu);
        srt.out_regir_buf[slot_i].cand_weights0 = float4(0.0f);
        srt.out_regir_buf[slot_i].cand_weights1 = float4(0.0f);
        atomicOr(srt.out_regir_buf[slot_i].flags, 1u);
        break;
      }
      if (prev_lo == klo) {
        const uint cur_hi = atomicCompSwap(srt.out_regir_buf[slot_i].key_hi, 0u, khi);
        if (cur_hi == 0u || cur_hi == khi) {
          atomicOr(srt.out_regir_buf[slot_i].flags, 1u);
          break;
        }
      }
      slot_i = (slot_i + 1u) & mask;
    }
  }
}

PipelineCompute gbuf_unpack(unpack_comp);
/* NOTE: BSL shader name = <namespace with underscores>_<Pipeline variable name>.
 * namespace eevee::pathtracing + `gbuf_unpack` => "eevee_pathtracing_gbuf_unpack",
 * which matches the StaticShader lookup in eevee_pathtracing.hh. Renaming this
 * variable requires updating that lookup string too. */

}  // namespace eevee::pathtracing
