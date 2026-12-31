/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Forward photon tracing pass for refractive caustics.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_bxdf_types.bsl.hh"
#include "eevee_pathtracing_light_lib.bsl.hh"
#include "eevee_pathtracing_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee::pathtracing {

struct CausticResources {
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read)]] const InstanceRecord (&instance_buf)[];
  [[storage(1, read)]] const PrimitiveRecord (&primitive_buf)[];
  [[storage(2, read)]] const MaterialRecord (&material_buf)[];
  [[storage(3, read)]] const LightRecord (&light_buf)[];
  [[storage(4, read_write)]] uint4 (&out_caustic_buf)[];
  [[sampler(0)]] const sampler2D in_depth_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_as;
};

/* Curve offsets index segments, and shadow shells have no mesh records. Validate
 * each offset before adding the local index, including for secondary visibility rays. */
bool c_mesh_hit(CausticResources &srt,
                uint iid,
                uint pid,
                InstanceRecord &inst,
                PrimitiveRecord &prim,
                MaterialRecord &mat)
{
  if (iid >= srt.pathtracing_data.instance_count) {
    return false;
  }
  inst = srt.instance_buf[iid];
  if ((inst.visibility_mask & (PT_INST_FLAG_CURVES | PT_INST_FLAG_SHADOW_SHELL)) != 0u ||
      pid >= inst.primitive_count || inst.primitive_offset >= srt.pathtracing_data.primitive_count ||
      pid >= srt.pathtracing_data.primitive_count - inst.primitive_offset)
  {
    return false;
  }
  prim = srt.primitive_buf[inst.primitive_offset + pid];
  if (inst.material_offset >= srt.pathtracing_data.material_count ||
      prim.material_id >= srt.pathtracing_data.material_count - inst.material_offset)
  {
    return false;
  }
  mat = srt.material_buf[inst.material_offset + prim.material_id];
  return true;
}

float3 c_safe_norm(float3 v, float3 fb)
{
  float l = dot(v, v);
  return (l > 1e-12f) ? (v * inversesqrt(l)) : fb;
}

float3 c_unpack_oct_normal(uint packed_normal)
{
  const float2 p = unpackSnorm2x16(packed_normal);
  float3 n = float3(p.x, p.y, 1.0f - abs(p.x) - abs(p.y));
  if (n.z < 0.0f) {
    n.xy = (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
  }
  return c_safe_norm(n, float3(0.0f, 0.0f, 1.0f));
}

uint c_hash(uint x)
{
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

struct CRng {
  uint s;
  float next()
  {
    s = s * 747796405u + 2891336453u;
    uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return float((w >> 22u) ^ w) * (1.0f / 4294967295.0f);
  }
};

float eval_cauchy_ior(float ior_d, float inv_abbe, float lambda_um)
{
  if (inv_abbe <= 1e-6f) {
    return ior_d;
  }
  const float inv_ld2 = 1.0f / (0.5876f * 0.5876f);
  const float inv_lfc2 = 1.0f / (0.4861f * 0.4861f) - 1.0f / (0.6563f * 0.6563f);
  const float B = (ior_d - 1.0f) * inv_abbe / inv_lfc2;
  return max(1.0001f, ior_d + B * (1.0f / (lambda_um * lambda_um) - inv_ld2));
}

float c_luma(float3 c)
{
  return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float3 c_sample_ggx_n(float u1, float u2, float3 n, float roughness)
{
  if (roughness < 0.015f) {
    return n;
  }
  const float a = roughness * roughness;
  const float a2 = a * a;
  const float3 up = abs(n.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
  const float3 t = c_safe_norm(cross(up, n), float3(1.0f, 0.0f, 0.0f));
  const float3 b = cross(n, t);
  const float cos_t = sqrt(max((1.0f - u1) / (1.0f + (a2 - 1.0f) * u1), 0.0f));
  const float sin_t = sqrt(max(0.0f, 1.0f - cos_t * cos_t));
  const float phi = 2.0f * 3.14159265f * u2;
  return c_safe_norm(t * (sin_t * cos(phi)) + b * (sin_t * sin(phi)) + n * cos_t, n);
}

float c_eval_light_weight(const LightRecord l, float3 bcenter, float bradius, float box_area_approx)
{
  if (l.influence_shadow.z < 0.5f) {
    return 0.0f;
  }
  const uint lt = uint(l.position_type.w);
  if (lt == 6u) {
    return 0.0f;
  }
  const float lp = c_luma(l.color_radius.rgb) * l.direction_power.w;
  if (lp <= 1e-6f) {
    return 0.0f;
  }
  if (lt == 1u) {
    return lp * box_area_approx;
  }
  if (lt == 5u) {
    const float3 to_c = bcenter - l.position_type.xyz;
    const float d = max(length(to_c), 1e-3f);
    const float sin_r = min(bradius / d, 1.0f);
    const float cos_m = (d > bradius) ? sqrt(max(0.0f, 1.0f - sin_r * sin_r)) : -1.0f;
    return c_luma(l.color_radius.rgb) * max(l.color_radius.a, 1e-6f) * 0.5f * (1.0f - cos_m);
  }
  const float3 to_c = bcenter - l.position_type.xyz;
  const float d = max(length(to_c), 1e-3f);
  const float sin_r = min(bradius / d, 1.0f);
  const float cos_m = (d > bradius) ? sqrt(max(0.0f, 1.0f - sin_r * sin_r)) : -1.0f;
  const float attenuation = pt_distance_attenuation(
      d, l.area_up.w, l.fade_inverse_range, l.falloff_exponent, l.falloff_smooth);
  float w = lp * 0.5f * (1.0f - cos_m) * attenuation;
  if (lt == 2u) {
    const float half_cone = l.spot_flags.x * 0.5f;
    const float cos_c = dot(to_c / d, l.direction_power.xyz);
    if (cos_c < cos(min(half_cone + asin(sin_r), 3.14159f))) {
      return 0.0f;
    }
  }
  return w;
}

[[compute, local_size(8, 8, 1)]] void caustic_comp([[global_invocation_id]] const uint3 gid,
                                                   [[resource_table]] CausticResources &srt,
                                                   [[resource_table]] const draw::View &views)
{
  const uint2 px = gid.xy;
  const uint grid_sz = clamp(srt.pathtracing_data.pt_tuning.z, 64u, 512u);
  if (px.x >= grid_sz || px.y >= grid_sz) {
    return;
  }
  const uint n_ana = min(srt.pathtracing_data.analytical_light_count, 64u);
  const uint n_tot = srt.pathtracing_data.light_count;
  const uint n_emis = (n_tot > srt.pathtracing_data.analytical_light_count) ?
                          (n_tot - srt.pathtracing_data.analytical_light_count) :
                          0u;
  const bool has_world_spot = srt.pathtracing_data.world_caustic_dir.w > 0.5f;
  if (srt.pathtracing_data.caustic_bounds_min.w < 0.5f ||
      (n_ana == 0u && n_emis == 0u && !has_world_spot))
  {
    return;
  }

  CRng rng;
  rng.s = c_hash((px.x * 1973u + px.y * 9277u) ^
                 (srt.pathtracing_data.sample_index * 2654435761u));

  const float3 bmin = srt.pathtracing_data.caustic_bounds_min.xyz;
  const float3 bmax = srt.pathtracing_data.caustic_bounds_max.xyz;
  const float3 bcenter = 0.5f * (bmin + bmax);
  const float bradius = max(0.5f * length(bmax - bmin), 1e-3f);
  const float box_area_approx = 3.14159265f * bradius * bradius;

  /* 仅用 O(analytical<=64) + 最多 2 个发光面 + 1 个 World HDRI 热点做加权蓄水池抽样，彻底去掉 512 次循环 */
  float w_sum = 0.0f;
  int win_id = -1; /* >=0: light_buf 下标, -2: World HDRI 方向热点 */
  float win_w = 0.0f;

  for (uint i = 0u; i < n_ana; i++) {
    const float w = c_eval_light_weight(srt.light_buf[i], bcenter, bradius, box_area_approx);
    if (w > 0.0f) {
      w_sum += w;
      if (rng.next() * w_sum <= w) {
        win_id = int(i);
        win_w = w;
      }
    }
  }

  if (n_emis > 0u) {
    const uint emis_draws = min(n_emis, 2u);
    const float emis_scale = float(n_emis) / float(emis_draws);
    for (uint e = 0u; e < emis_draws; e++) {
      const uint eid = srt.pathtracing_data.analytical_light_count +
                       min(uint(rng.next() * float(n_emis)), n_emis - 1u);
      const float w = c_eval_light_weight(srt.light_buf[eid], bcenter, bradius, box_area_approx) *
                      emis_scale;
      if (w > 0.0f) {
        w_sum += w;
        if (rng.next() * w_sum <= w) {
          win_id = int(eid);
          win_w = w;
        }
      }
    }
  }

  if (has_world_spot) {
    const float w = c_luma(srt.pathtracing_data.world_caustic_flux.rgb) * box_area_approx;
    if (w > 0.0f) {
      w_sum += w;
      if (rng.next() * w_sum <= w) {
        win_id = -2;
        win_w = w;
      }
    }
  }

  if (win_id == -1 || w_sum <= 1e-8f || win_w <= 1e-8f) {
    return;
  }
  const float pick_prob = win_w / w_sum;

  float3 p_origin;
  float3 p_dir;
  float3 p_flux;
  const float N_photons = float(grid_sz) * float(grid_sz);
  bool is_directional_light = false;

  if (win_id == -2) {
    is_directional_light = true;
    const float3 ldir = c_safe_norm(-srt.pathtracing_data.world_caustic_dir.xyz,
                                    float3(0.0f, 0.0f, -1.0f));
    const float3 up = abs(ldir.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) :
                                             float3(1.0f, 0.0f, 0.0f);
    const float3 ax = c_safe_norm(cross(up, ldir), float3(1.0f, 0.0f, 0.0f));
    const float3 ay = cross(ldir, ax);
    float2 uv_min = float2(1e30f), uv_max = float2(-1e30f);
    float w_min = 1e30f;
    for (int c = 0; c < 8; c++) {
      const float3 corner = float3((c & 1) != 0 ? bmax.x : bmin.x,
                                   (c & 2) != 0 ? bmax.y : bmin.y,
                                   (c & 4) != 0 ? bmax.z : bmin.z);
      uv_min = min(uv_min, float2(dot(corner, ax), dot(corner, ay)));
      uv_max = max(uv_max, float2(dot(corner, ax), dot(corner, ay)));
      w_min = min(w_min, dot(corner, ldir));
    }
    const float2 uv = mix(
        uv_min, uv_max, (float2(px) + float2(rng.next(), rng.next())) / float(grid_sz));
    const float tan_r = 0.025f;
    const float r = sqrt(rng.next()) * tan_r;
    const float phi = 2.0f * 3.14159265f * rng.next();
    p_dir = c_safe_norm(ldir + ax * (r * cos(phi)) + ay * (r * sin(phi)), ldir);
    p_origin = ax * uv.x + ay * uv.y + ldir * (w_min - 0.15f);
    const float proj_area = max((uv_max.x - uv_min.x) * (uv_max.y - uv_min.y), 1e-5f);
    p_flux = srt.pathtracing_data.world_caustic_flux.rgb *
             (proj_area / (N_photons * pick_prob));
  }
  else {
    const LightRecord light = srt.light_buf[uint(win_id)];
    const uint ltype = uint(light.position_type.w);

    if (ltype == 1u) {
      is_directional_light = true;
      const float3 ldir = c_safe_norm(light.direction_power.xyz, float3(0.0f, 0.0f, -1.0f));
      const float3 up = abs(ldir.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) :
                                               float3(1.0f, 0.0f, 0.0f);
      const float3 ax = c_safe_norm(cross(up, ldir), float3(1.0f, 0.0f, 0.0f));
      const float3 ay = cross(ldir, ax);
      float2 uv_min = float2(1e30f), uv_max = float2(-1e30f);
      float w_min = 1e30f;
      for (int c = 0; c < 8; c++) {
        const float3 corner = float3((c & 1) != 0 ? bmax.x : bmin.x,
                                     (c & 2) != 0 ? bmax.y : bmin.y,
                                     (c & 4) != 0 ? bmax.z : bmin.z);
        uv_min = min(uv_min, float2(dot(corner, ax), dot(corner, ay)));
        uv_max = max(uv_max, float2(dot(corner, ax), dot(corner, ay)));
        w_min = min(w_min, dot(corner, ldir));
      }
      const float2 uv = mix(
          uv_min, uv_max, (float2(px) + float2(rng.next(), rng.next())) / float(grid_sz));
      const float tan_r = light.spot_flags.z;
      const float r = sqrt(rng.next()) * tan_r;
      const float phi = 2.0f * 3.14159265f * rng.next();
      p_dir = c_safe_norm(ldir + ax * (r * cos(phi)) + ay * (r * sin(phi)), ldir);
      p_origin = ax * uv.x + ay * uv.y + ldir * (w_min - 0.15f);
      const float proj_area = max((uv_max.x - uv_min.x) * (uv_max.y - uv_min.y), 1e-5f);
      p_flux = light.color_radius.rgb * light.direction_power.w *
               (proj_area / (N_photons * pick_prob));
    }
    else if (ltype == 5u) {
      float su = sqrt(rng.next());
      float sv = rng.next();
      p_origin = light.position_type.xyz + light.direction_power.xyz * (1.0f - su) +
                 light.spot_flags.xyz * (su * sv);
      const float3 to_c = bcenter - p_origin;
      const float dist_c = max(length(to_c), 1e-4f);
      const float3 c_dir = to_c / dist_c;
      const float cos_max = (dist_c > bradius) ?
                                sqrt(max(0.0f, 1.0f - (bradius * bradius) / (dist_c * dist_c))) :
                                -1.0f;
      const float cos_t = mix(cos_max, 1.0f, rng.next());
      const float sin_t = sqrt(max(0.0f, 1.0f - cos_t * cos_t));
      const float phi = 2.0f * 3.14159265f * rng.next();
      const float3 up = abs(c_dir.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) :
                                                float3(1.0f, 0.0f, 0.0f);
      const float3 ax = c_safe_norm(cross(up, c_dir), float3(1.0f, 0.0f, 0.0f));
      const float3 ay = cross(c_dir, ax);
      p_dir = c_safe_norm(
          ax * (sin_t * cos(phi)) + ay * (sin_t * sin(phi)) + c_dir * cos_t, c_dir);
      const float cos_e = max(dot(p_dir, light.area_right.xyz), 0.0f);
      if (cos_e <= 0.0f) {
        return;
      }
      const float omega = 2.0f * 3.14159265f * (1.0f - cos_max);
      p_flux = light.color_radius.rgb *
               (max(light.color_radius.a, 1e-6f) * cos_e * omega / (N_photons * pick_prob));
    }
    else {
      p_origin = light.position_type.xyz;
      if (ltype == 4u) {
        const uint area_shape = uint(light.area_right.w);
        const float2 hs = float2(light.spot_flags.z, light.spot_flags.w) * 0.5f;
        const float2 suv = float2(rng.next(), rng.next());
        float2 loc;
        if (area_shape == 4u) {
          const float rad = sqrt(suv.x) * hs.x;
          const float ang = 2.0f * 3.14159265f * suv.y;
          loc = float2(cos(ang), sin(ang)) * rad;
        }
        else if (area_shape == 5u) {
          const float rad = sqrt(suv.x);
          const float ang = 2.0f * 3.14159265f * suv.y;
          loc = float2(cos(ang) * hs.x, sin(ang) * hs.y) * rad;
        }
        else {
          loc = (suv * 2.0f - 1.0f) * hs;
        }
        p_origin += light.area_right.xyz * loc.x + light.area_up.xyz * loc.y;
      }

      const float3 to_c = bcenter - p_origin;
      const float dist_c = max(length(to_c), 1e-4f);
      const float3 c_dir = to_c / dist_c;
      const float cos_max = (dist_c > bradius) ?
                                sqrt(max(0.0f, 1.0f - (bradius * bradius) / (dist_c * dist_c))) :
                                -1.0f;
      const float cos_t = mix(cos_max, 1.0f, rng.next());
      const float sin_t = sqrt(max(0.0f, 1.0f - cos_t * cos_t));
      const float phi = 2.0f * 3.14159265f * rng.next();
      const float3 up = abs(c_dir.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) :
                                                float3(1.0f, 0.0f, 0.0f);
      const float3 ax = c_safe_norm(cross(up, c_dir), float3(1.0f, 0.0f, 0.0f));
      const float3 ay = cross(c_dir, ax);
      p_dir = c_safe_norm(
          ax * (sin_t * cos(phi)) + ay * (sin_t * sin(phi)) + c_dir * cos_t, c_dir);
      const float omega = 2.0f * 3.14159265f * (1.0f - cos_max);

      float att = pt_distance_attenuation(dist_c,
                                         light.area_up.w,
                                         light.fade_inverse_range,
                                         light.falloff_exponent,
                                         light.falloff_smooth);
      if (ltype == 2u) {
        const float cos_a = dot(p_dir, light.direction_power.xyz);
        const float outer_a = light.spot_flags.x * 0.5f;
        const float inner_a = outer_a * (1.0f - light.spot_flags.y);
        const float cos_out = cos(outer_a);
        const float cos_in = cos(inner_a);
        if (cos_a < cos_out) {
          return;
        }
        att *= smoothstep(0.0f, 1.0f, (cos_a - cos_out) / max(cos_in - cos_out, 1e-5f));
        p_flux = light.color_radius.rgb * light.direction_power.w * att *
                 (omega / (4.0f * 3.14159265f * N_photons * pick_prob));
      }
      else if (ltype == 4u) {
        const float cos_l = max(dot(p_dir, light.direction_power.xyz), 0.0f);
        if (cos_l <= 0.0f) {
          return;
        }
        float spread_att = 1.0f;
        if (light.spot_flags.y > 0.0f) {
          const float sin_l = sqrt(max(0.0f, 1.0f - cos_l * cos_l));
          const float tan_l = sin_l / max(cos_l, 1e-5f);
          spread_att = max(1.0f - tan_l / light.spot_flags.y, 0.0f) * light.spot_flags.x;
          if (spread_att <= 0.0f) {
            return;
          }
        }
        p_flux = light.color_radius.rgb * light.direction_power.w * cos_l * att * spread_att *
                 (omega / (3.14159265f * N_photons * pick_prob));
      }
      else {
        p_flux = light.color_radius.rgb * light.direction_power.w * att *
                 (omega / (4.0f * 3.14159265f * N_photons * pick_prob));
      }
    }
  }

  /* 同时检测不透明遮挡物 (0x01u) 与透射物体 (0x02u)，仅穿透薄壁窗片 / Alpha 面，绝不穿墙 */
  float t_enter = 1e-4f;
  bool found_solid_glass = false;
  MaterialRecord mat0 = {};
  float3 glass_entry_p = p_origin;
  for (int skip = 0; skip < 4; skip++) {
    rayQuery q0;
    rayQueryInitialize(
        q0, srt.scene_as, gpu_RayFlagsNone, 0xFFu, p_origin, t_enter, p_dir, 1.0e30f);
    while (rayQueryProceed(q0)) {
    }
    if (rayQueryGetIntersectionType(q0, true) == gpu_RayQueryCommittedIntersectionNone) {
      break;
    }
    const float ht0 = rayQueryGetIntersectionT(q0, true);
    const uint i0 = rayQueryGetIntersectionInstanceCustomIndex(q0, true);
    const uint p0 = rayQueryGetIntersectionPrimitiveIndex(q0, true);
    InstanceRecord inst0 = {};
    PrimitiveRecord prim0 = {};
    if (!c_mesh_hit(srt, i0, p0, inst0, prim0, mat0)) {
      return;
    }
    if ((mat0.flags & PT_MAT_FLAG_HAS_TRANSMISSION) != 0u &&
        (mat0.flags & PT_MAT_FLAG_THIN_WALLED) == 0u && mat0.params.w > 1.001f)
    {
      found_solid_glass = true;
      glass_entry_p = p_origin + p_dir * ht0;
      break;
    }
    if ((mat0.flags & (PT_MAT_FLAG_HAS_ALPHA | PT_MAT_FLAG_THIN_WALLED |
                       PT_MAT_FLAG_TRANSPARENT_SHADOW)) == 0u)
    {
      break;
    }
    t_enter = ht0 + max(5e-4f, ht0 * 5e-5f);
  }
  if (!found_solid_glass) {
    return;
  }

  // 太阳 / World 热点反向遮挡测试：使用 0xFFu 并检查不透明材质，防止 0x02u 网格墙壁被跳过导致室内假焦散
  if (is_directional_light) {
    rayQuery oq;
    rayQueryInitialize(oq,
                       srt.scene_as,
                       gpu_RayFlagsNone,
                       0xFFu,
                       glass_entry_p,
                       1e-3f,
                       -p_dir,
                       1.0e20f);
    while (rayQueryProceed(oq)) {
    }
    if (rayQueryGetIntersectionType(oq, true) != gpu_RayQueryCommittedIntersectionNone) {
      const uint oi = rayQueryGetIntersectionInstanceCustomIndex(oq, true);
      const uint op = rayQueryGetIntersectionPrimitiveIndex(oq, true);
      InstanceRecord oinst = {};
      PrimitiveRecord oprim = {};
      MaterialRecord omat = {};
      if (!c_mesh_hit(srt, oi, op, oinst, oprim, omat)) {
        return;
      }
      if ((omat.flags & (PT_MAT_FLAG_HAS_ALPHA | PT_MAT_FLAG_THIN_WALLED |
                         PT_MAT_FLAG_TRANSPARENT_SHADOW)) == 0u)
      {
        return;
      }
    }
  }

  /* 每线程 1 颗连续主波长光子（3x 提速 + 精确白平衡连续彩虹光谱） */
  const bool do_disp = mat0.dispersion_inv_abbe > 1e-6f;
  const float u_wl = do_disp ? fract(float(px.x) * 0.754877666f + float(px.y) * 0.569840291f +
                                     rng.next() * 0.33333333f) :
                               0.5f;
  const float lambda_um = mix(0.43f, 0.66f, u_wl);
  const float t_w = u_wl * 3.0f;
  const float3 ch_mask = do_disp ? (float3(saturate(t_w - 1.5f),
                                           saturate(1.0f - abs(t_w - 1.5f)),
                                           saturate(1.5f - t_w)) *
                                    3.0f) :
                                   float3(1.0f);

  const ViewMatrices view = views.get(0);
  const float2 res = float2(srt.pathtracing_data.resolution);
  const float photon_clamp = (srt.pathtracing_data.clamp_indirect > 0.0f) ?
                                 (srt.pathtracing_data.clamp_indirect * 4.0f) :
                                 40.0f;

  float3 cur_orig = p_origin;
  float3 cur_dir = p_dir;
  float3 throughput = p_flux * ch_mask;
  bool hit_opaque = false;
  bool did_refract = false;
  float3 x_caustic = float3(0.0f);
  float3 n_caustic = float3(0.0f, 0.0f, 1.0f);

  for (int step = 0; step < 10; step++) {
    rayQuery q;
    rayQueryInitialize(
        q, srt.scene_as, gpu_RayFlagsNone, 0xFFu, cur_orig, 1e-4f, cur_dir, 1.0e30f);
    while (rayQueryProceed(q)) {
    }
    if (rayQueryGetIntersectionType(q, true) == gpu_RayQueryCommittedIntersectionNone) {
      break;
    }
    const float ht = rayQueryGetIntersectionT(q, true);
    const uint iid = rayQueryGetIntersectionInstanceCustomIndex(q, true);
    const uint pid = rayQueryGetIntersectionPrimitiveIndex(q, true);
    InstanceRecord inst = {};
    PrimitiveRecord prim = {};
    MaterialRecord mat = {};
    if (!c_mesh_hit(srt, iid, pid, inst, prim, mat)) {
      break;
    }
    const float3x3 om = float3x3(
        inst.object_to_world[0].xyz, inst.object_to_world[1].xyz, inst.object_to_world[2].xyz);
    const float3x3 nm = transpose(inverse(om));
    const float3 gn = c_safe_norm(nm * c_unpack_oct_normal(prim.normal_packed),
                                  float3(0.0f, 0.0f, 1.0f));
    const bool front = dot(gn, cur_dir) < 0.0f;
    const float3 off_n = front ? gn : -gn;
    const float2 bary = rayQueryGetIntersectionBarycentrics(q, true);
    const float3 b3 = float3(1.0f - bary.x - bary.y, bary.x, bary.y);
    float3 sn = c_safe_norm((nm * c_unpack_oct_normal(prim.normal0_packed)) * b3.x +
                                (nm * c_unpack_oct_normal(prim.normal1_packed)) * b3.y +
                                (nm * c_unpack_oct_normal(prim.normal2_packed)) * b3.z,
                            gn);
    if (dot(sn, gn) < 0.0f) {
      sn = -sn;
    }
    const float3 n = front ? sn : -sn;
    const float3 hit_p = cur_orig + cur_dir * ht;
    const float eps = max(2e-4f, ht * 2e-5f);

    if ((mat.flags & PT_MAT_FLAG_HAS_ALPHA) != 0u ||
        (mat.flags & PT_MAT_FLAG_THIN_WALLED) != 0u)
    {
      cur_orig = hit_p + cur_dir * max(eps * 2.0f, 5e-4f);
      continue;
    }

    if ((mat.flags & PT_MAT_FLAG_HAS_TRANSMISSION) == 0u) {
      /* 仅当光子真正发生过折射穿过玻璃且打在有漫反射的表面时才投放焦散 */
      if (step > 0 && did_refract && mat.params.y < 0.99f) {
        hit_opaque = true;
        x_caustic = hit_p;
        n_caustic = n;
      }
      break;
    }

    if (!front && mat.volume_params.w > 1e-5f && mat.volume_params.w < 1.0e5f) {
      const float3 sig_t = -log(clamp(mat.volume_params.rgb, float3(1e-4f), float3(1.0f))) /
                           mat.volume_params.w;
      throughput *= exp(-sig_t * ht);
    }
    const float3 hn = c_sample_ggx_n(
        rng.next(), rng.next(), n, clamp(mat.params.x, 0.0f, 1.0f));
    const float ior_l = eval_cauchy_ior(
        max(mat.params.w, 1.01f), mat.dispersion_inv_abbe, lambda_um);
    const float eta_r = front ? (1.0f / ior_l) : ior_l;
    const float eta_f = front ? ior_l : (1.0f / ior_l);
    const float fr = F_eta(eta_f, saturate(dot(-cur_dir, hn)));
    float3 next_d = refract(cur_dir, hn, eta_r);
    if (dot(next_d, next_d) < 1e-4f || rng.next() < fr) {
      cur_dir = reflect(cur_dir, hn);
      cur_orig = hit_p + off_n * eps;
    }
    else {
      did_refract = true;
      cur_dir = c_safe_norm(next_d, cur_dir);
      cur_orig = hit_p - off_n * eps;
      throughput *= mat.base_color.rgb;
    }
  }

  if (!hit_opaque) {
    return;
  }

  const float3 to_cam = view.world_incident_vector(x_caustic);
  const float cam_dist = view.is_perspective() ? length(view.position() - x_caustic) :
                                                 view.near() + view.z_distance(x_caustic);
  rayQuery vq;
  rayQueryInitialize(vq,
                     srt.scene_as,
                     gpu_RayFlagsNone,
                     0xFFu,
                     x_caustic + n_caustic * 5e-4f,
                     0.0f,
                     to_cam,
                     max(cam_dist - 1e-3f, 0.0f));
  while (rayQueryProceed(vq)) {
  }
  if (rayQueryGetIntersectionType(vq, true) != gpu_RayQueryCommittedIntersectionNone) {
    const uint vi = rayQueryGetIntersectionInstanceCustomIndex(vq, true);
    const uint vp_i = rayQueryGetIntersectionPrimitiveIndex(vq, true);
    InstanceRecord vinst = {};
    PrimitiveRecord vprim = {};
    MaterialRecord vmat = {};
    if (!c_mesh_hit(srt, vi, vp_i, vinst, vprim, vmat)) {
      /* Shadow-only shells do not occlude camera visibility. */
      if ((vinst.visibility_mask & PT_INST_FLAG_SHADOW_SHELL) == 0u) {
        return;
      }
    }
    else if ((vmat.flags & (PT_MAT_FLAG_HAS_ALPHA | PT_MAT_FLAG_THIN_WALLED |
                            PT_MAT_FLAG_TRANSPARENT_SHADOW)) == 0u)
    {
      return;
    }
  }

  const float4 vp = srt.pathtracing_data.curr_world_to_view * float4(x_caustic, 1.0f);
  const float4 cp = srt.pathtracing_data.curr_view_to_clip * vp;
  if (cp.w <= 1e-5f) {
    return;
  }
  const float2 uv = cp.xy / cp.w * 0.5f + 0.5f;
  if (uv.x < 0.0f || uv.x >= 1.0f || uv.y < 0.0f || uv.y >= 1.0f) {
    return;
  }

  const float z_proj = abs(cp.w);
  const float z_view = abs(vp.z);
  const float pw = (2.0f * z_proj) / max(res.x * srt.pathtracing_data.curr_view_to_clip[0][0], 1e-5f);
  const float ph = (2.0f * z_proj) / max(res.y * srt.pathtracing_data.curr_view_to_clip[1][1], 1e-5f);
  const float surf_area = (pw * ph) / max(abs(dot(n_caustic, to_cam)), 0.25f);
  float3 irrad = throughput / max(surf_area, 1e-6f);
  const float ilum = c_luma(irrad);
  if (ilum > photon_clamp) {
    irrad *= (photon_clamp / ilum);
  }

  const int2 depth_res = textureSize(srt.in_depth_tx, 0);
  const float2 trace_jitter =
      srt.pathtracing_data.curr_jitter * (res / max(float2(depth_res), float2(1.0f)));
  const float2 fpix = uv * res + trace_jitter;
  const int2 center_p = int2(floor(fpix));
  const float k_w[5] = {0.1f, 0.2f, 0.4f, 0.2f, 0.1f};
  for (int dy = -2; dy <= 2; dy++) {
    for (int dx = -2; dx <= 2; dx++) {
      const int2 tp = center_p + int2(dx, dy);
      if (tp.x < 0 || tp.y < 0 || tp.x >= int(res.x) || tp.y >= int(res.y)) {
        continue;
      }
      const int2 dpx = clamp(
          int2((float2(tp) + 0.5f) / res * float2(depth_res)), int2(0), depth_res - 1);
      const float raw_d = reverse_z::read(texelFetch(srt.in_depth_tx, dpx, 0).r);
      if (raw_d >= 1.0f) {
        continue;
      }
      const float2 duv = (float2(dpx) + 0.5f) / float2(depth_res);
      const float3 d_wp = view.point_screen_to_world(float3(duv, raw_d));
      const float recv_z = abs((srt.pathtracing_data.curr_world_to_view * float4(d_wp, 1.0f)).z);
      if (abs(recv_z - z_view) > 0.08f * max(z_view, 0.1f)) {
        continue;
      }
      const float w = k_w[dx + 2] * k_w[dy + 2];
      const uint idx = uint(tp.y) * srt.pathtracing_data.resolution.x + uint(tp.x);
      atomicAdd(srt.out_caustic_buf[idx].x, uint(clamp(irrad.x * w * 65536.0f, 0.0f, 1.0e8f)));
      atomicAdd(srt.out_caustic_buf[idx].y, uint(clamp(irrad.y * w * 65536.0f, 0.0f, 1.0e8f)));
      atomicAdd(srt.out_caustic_buf[idx].z, uint(clamp(irrad.z * w * 65536.0f, 0.0f, 1.0e8f)));
    }
  }
}

PipelineCompute caustics(caustic_comp);

}  // namespace eevee::pathtracing
