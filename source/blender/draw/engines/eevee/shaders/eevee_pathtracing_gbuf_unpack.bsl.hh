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

/* Mirror eevee_pathtracing_ray_flags.h (BSL preprocessor does not track .h files). */
static constexpr uint PT_RAY_CAMERA_MASK = 0x04u;
static constexpr uint PT_INST_FLAG_HOLDOUT_MASK = (1u << 9u);

/* Reconstruct directly from reverse Z. Forming 1 - depth and then multiplying by
 * wininv loses enough precision to place distant receivers below their surface. */
float3 primary_view_position(const ViewMatrices &view, float2 uv, float depth)
{
  if (!view.is_perspective()) {
    return view.point_screen_to_view(float3(uv, reverse_z::read(depth)));
  }
  const float z = -view.winmat[3][2] / (view.winmat[2][2] + 1.0f - 2.0f * depth);
  const float2 xy = (view.screen_to_ndc(uv) + view.winmat[2].xy) * (-z) /
                    float2(view.winmat[0][0], view.winmat[1][1]);
  return float3(xy, z);
}

float primary_query_tolerance(const ViewMatrices &view, float ray_t)
{
  if (!view.is_perspective()) {
    return max(1e-4f, abs(view.far() - view.near()) * 1e-6f);
  }
  /* The vertex stage still rounds clip Z before the backend maps it to [0, 1].
   * An error of one float epsilon in depth maps to 2 * Z^2 * epsilon / |P32|.
   * Ray distance bounds |Z|. Keep the usual narrow window at ordinary clip ratios. */
  const float relative_error = 2.0f * FLT_EPSILON * ray_t / abs(view.winmat[3][2]);
  return max(0.015f, ray_t * max(0.005f, relative_error));
}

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
  [[push_constant]] const bool shutter_motion;
  [[push_constant]] const float2 velocity_scale;
  [[uniform(1)]] const PathTracingData &pathtracing_data;
  [[storage(0, read)]] const InstanceRecord (&instance_buf)[];
  [[acceleration_structure(0)]] const accelerationStructure scene_as;
  [[sampler(0)]] const sampler2D in_depth_tx;
  [[sampler(1)]] const sampler2D in_vector_tx;
  [[sampler(2)]] const sampler2D in_emission_tx;
  [[sampler(3)]] const sampler2D in_prev_motion_tx;
  [[sampler(4)]] const sampler2D in_prev_hist_age_tx;
  [[sampler(5)]] const sampler2D in_camera_background_tx;
  [[sampler(6)]] const usampler2D in_fallback_mask_tx;
  [[push_constant]] const bool use_alpha_peel;
  [[push_constant]] const bool use_fallback_mask;
  [[image(0, write, SFLOAT_32_32_32_32)]] image2D out_pos_t_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_norm_rough_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_diff_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D out_spec_img;
  [[image(4, write, SFLOAT_16_16_16_16)]] image2D out_emis_trans_img;
  [[image(5, write, SFLOAT_16_16_16_16)]] image2D out_motion_img;
  [[image(6, write, SFLOAT_16_16_16_16)]] image2D out_trans_img;
  [[image(7, write, SFLOAT_32)]] image2D out_hist_age_img;
  [[storage(1, write)]] PrimarySurfaceRecord (&out_primary_surface_buf)[];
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
  float2 uv_trace = (float2(px) + 0.5f) / float2(res);
  const bool is_scaled = (res.x != full_res.x || res.y != full_res.y);
  const bool is_refraction_layer = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_REFRACTION_LAYER) != 0u;
  const ViewMatrices view = views.get(0);
  int2 src_px = clamp(int2(floor(uv_trace * float2(full_res))), int2(0), full_res - 1);
  float raw_d = texelFetch(srt.in_depth_tx, src_px, 0).r;
  /* Sample the raster closure and the camera ray at the same point. At half resolution
   * an unshifted ray goes exactly between adjacent pixels and can miss a one-pixel pane
   * on every row. Alternate the horizontal stratum by row and the vertical one by column.
   * Keep each sample inside its own footprint, including at fractional scales. */
  bool sampled_glass = false;
  if (is_scaled) {
    const gbuffer::Header center = gbuf_reader.read_header(src_px);
    if (!center.is_empty() && !center.has_npr_payload()) {
      const int2 quadrant = int2(px.y & 1, px.x & 1);
      int2 cand = ((px * 4 + quadrant * 2 + 1) * full_res) / (res * 4);
      const int2 owner = ((cand * 2 + 1) * res) / (full_res * 2);
      cand.x = owner.x == px.x ? cand.x : src_px.x;
      cand.y = owner.y == px.y ? cand.y : src_px.y;
      const gbuffer::Header other = gbuf_reader.read_header(cand);
      /* Sample either side of an opaque/glass boundary. Dithered alpha and holes
       * in a secondary layer keep their own coverage rules. */
      const bool pair = center.has_transmission() && other.has_transmission();
      const bool boundary = !is_refraction_layer && !other.is_empty() &&
                            (center.has_transmission() != other.has_transmission()) &&
                            (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_HAS_DEFERRED_ALPHA) == 0u;
      if ((pair || boundary) && !other.has_npr_payload()) {
        src_px = cand;
        raw_d = texelFetch(srt.in_depth_tx, src_px, 0).r;
        uv_trace = (float2(src_px) + 0.5f) / float2(full_res);
        sampled_glass = true;
      }
    }
  }
  if (is_scaled && is_refraction_layer && !sampled_glass) {
    /* Depth also contains previous layers. Only the current G-buffer identifies refractors.
     * At a silhouette, keep the frontmost owned sample and align the snap ray to its center. */
    const int2 base = int2(floor(uv_trace * float2(full_res) - 0.5f));
    const int2 center = src_px;
    raw_d = 0.0f;
    float far_d = 1.0f;
    bool edge = false;
    for (int dy = 0; dy <= 1; dy++) {
      for (int dx = 0; dx <= 1; dx++) {
        const int2 cand = clamp(base + int2(dx, dy), int2(0), full_res - 1);
        const float2 cuv = (float2(cand) + 0.5f) / float2(full_res);
        if (any(notEqual(int2(cuv * float2(res)), px))) {
          continue;
        }
        if (gbuf_reader.read_header(cand).is_empty()) {
          edge = true;
          continue;
        }
        const float depth = texelFetch(srt.in_depth_tx, cand, 0).r;
        far_d = min(far_d, depth);
        if (depth > raw_d || (depth == raw_d && all(equal(cand, center)))) {
          raw_d = depth;
          src_px = cand;
        }
      }
    }
    if (raw_d > 0.0f && far_d < raw_d) {
      const float near_z = abs(primary_view_position(view, uv_trace, raw_d).z);
      const float far_z = abs(primary_view_position(view, uv_trace, far_d).z);
      edge = edge || abs(far_z - near_z) > 0.015f * max(near_z, 0.1f);
      if (!edge) {
        src_px = center;
        raw_d = texelFetch(srt.in_depth_tx, center, 0).r;
      }
    }
    if (edge || any(notEqual(src_px, center))) {
      uv_trace = (float2(src_px) + 0.5f) / float2(full_res);
    }
  }
  if (srt.use_fallback_mask && texelFetch(srt.in_fallback_mask_tx, src_px, 0).r == 0u) {
    imageStore(srt.out_pos_t_img, px, float4(0.0f));
    imageStore(srt.out_norm_rough_img, px, float4(0.0f));
    imageStore(srt.out_diff_img, px, float4(0.0f));
    imageStore(srt.out_spec_img, px, float4(0.0f));
    imageStore(srt.out_emis_trans_img, px, float4(0.0f));
    imageStore(srt.out_motion_img, px, float4(0.0f));
    imageStore(srt.out_trans_img, px, float4(0.0f));
    return;
  }
  const float3 ro = view.point_screen_to_world(float3(uv_trace, 0.0f));
  /* Avoid subtracting two nearly identical world positions at small near clips. */
  const float3 ray_view = view.point_homogeneous_to_view(
      float4(view.screen_to_ndc(uv_trace), 0.0f, 1.0f));
  const float3 ray_dir_trace_raw = view.is_perspective() ?
                                       view.normal_view_to_world(ray_view) :
                                       view.point_screen_to_world(float3(uv_trace, 0.999f)) - ro;
  const float3 ray_dir_trace = (dot(ray_dir_trace_raw, ray_dir_trace_raw) > 1e-12f) ?
                                   normalize(ray_dir_trace_raw) :
                                   float3(0.0f, 0.0f, -1.0f);

  bool has_pre_hit = false;
  float3 pre_wp = float3(0.0f);
  float pre_hit_t = 0.0f;
  uint pre_inst_id = 0xFFFFFFFFu;
  uint pre_prim_idx = 0xFFFFFFFFu;

  const bool deferred_alpha = !is_refraction_layer &&
                              (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_HAS_DEFERRED_ALPHA) != 0u;
  const bool peel_alpha = deferred_alpha && srt.use_alpha_peel;

  if (is_scaled && !is_refraction_layer && !sampled_glass) {
    /* Bound the primary query with the full-resolution footprint. */
    const int2 center_px = src_px;
    const float2 trace_center = uv_trace * float2(full_res) - 0.5f;
    const int2 b_px = clamp(int2(floor(trace_center)), int2(0), full_res - 1);
    const uint excluded = PT_DATA_FLAG_HAS_VOLUMES | PT_DATA_FLAG_REFRACTION_LAYER |
                          PT_DATA_FLAG_NPR_COMPONENTS | PT_DATA_FLAG_DENOISE_OFF |
                          PT_DATA_FLAG_RAW_ONLY | PT_DATA_FLAG_SHARED_LIGHTING;
    const bool use_coverage =
        (srt.pathtracing_data.pad0 & excluded) == 0u &&
        (srt.pathtracing_data.vol_pad2 &
         (PT_DATA_FLAG2_HAS_DEFERRED_ALPHA | PT_DATA_FLAG2_HAS_SHADOW_CATCHER)) == 0u;
    int2 covered_px = src_px;
    float covered_t = 0.0f;
    float covered_depth = 0.0f;
    float nearest_sq = 1.0e30f;
    bool any_geo = false;
    bool any_sky = false;
    float min_t = 1.0e30f;
    float max_t = 0.0f;
    for (int dy = 0; dy <= 1; dy++) {
      for (int dx = 0; dx <= 1; dx++) {
        const int2 cand = clamp(b_px + int2(dx, dy), int2(0), full_res - 1);
        const float cd = texelFetch(srt.in_depth_tx, cand, 0).r;
        if (cd > 0.0f) {
          any_geo = true;
          const float2 cuv = (float2(cand) + 0.5f) / float2(full_res);
          const float3 cand_ro = view.point_screen_to_world(float3(cuv, 0.0f));
          const float3 cand_wp = view.point_view_to_world(primary_view_position(view, cuv, cd));
          const float ct = length(cand_wp - cand_ro);
          if (use_coverage) {
            /* Prefer the original raster texel on exact ties at half resolution. */
            const float2 offset = float2(cand) - trace_center;
            const float dist_sq = dot(offset, offset);
            /* Fractional scales overlap 2x2 footprints. Assign a covered pixel to
             * one trace cell so that adjacent rays cannot dilate the silhouette. */
            const bool owned = all(equal(int2(cuv * float2(res)), px));
            if (owned && (raw_d > 0.0f ? all(equal(cand, src_px)) : dist_sq < nearest_sq)) {
              nearest_sq = dist_sq;
              covered_px = cand;
              covered_depth = cd;
              covered_t = ct;
            }
          }
          min_t = min(min_t, ct);
          max_t = max(max_t, ct);
        }
        else {
          any_sky = true;
        }
      }
    }
    if (any_geo) {
      /* A coarse ray can miss a thin opaque silhouette. Keep its replacement
       * ray, depth interval and G-buffer sample on the same raster texel. */
      bool covered_query = false;
      float3 query_ro = ro;
      float3 query_dir = ray_dir_trace;
      if (any_sky && use_coverage && covered_depth > 0.0f) {
        /* Keep a sky-centered ray at broad silhouettes. Borrow a covered texel only
         * when the adjacent rays on opposite sides can both miss the same strand. */
        bool thin = false;
        if (raw_d <= 0.0f) {
          for (int axis = 0; axis < 2; axis++) {
            const int2 d = (axis == 0) ? int2(1, 0) : int2(0, 1);
            thin = thin || (texelFetch(srt.in_depth_tx, max(covered_px - d, int2(0)), 0).r == 0.0f &&
                            texelFetch(srt.in_depth_tx, min(covered_px + d, full_res - 1), 0).r == 0.0f);
          }
        }
        const gbuffer::Header covered = gbuf_reader.read_header(covered_px);
        if ((raw_d > 0.0f || thin) && !covered.is_empty() && !covered.has_additional_data() &&
            !covered.has_npr_payload())
        {
          covered_query = true;
          min_t = covered_t;
          max_t = covered_t;
          const float2 cuv = (float2(covered_px) + 0.5f) / float2(full_res);
          query_ro = view.point_screen_to_world(float3(cuv, 0.0f));
          if (view.is_perspective()) {
            const float3 ray = view.point_homogeneous_to_view(
                float4(view.screen_to_ndc(cuv), 0.0f, 1.0f));
            query_dir = normalize(view.normal_view_to_world(ray));
          }
        }
      }
      const float tol_r = primary_query_tolerance(view, max_t);
      const float t_q_min = max(1e-4f, min_t - tol_r);
      const float t_q_max = max_t + tol_r;
      if (t_q_min < t_q_max) {
        rayQuery sq;
        rayQueryInitialize(
            sq, srt.scene_as, gpu_RayFlagsOpaque, PT_RAY_CAMERA_MASK, query_ro, t_q_min, query_dir, t_q_max);
        while (rayQueryProceed(sq)) {
        }
        if (rayQueryGetIntersectionType(sq, true) != gpu_RayQueryCommittedIntersectionNone) {
          has_pre_hit = true;
          const float qt = rayQueryGetIntersectionT(sq, true);
          pre_wp = query_ro + query_dir * qt;
          pre_hit_t = qt;
          pre_inst_id = rayQueryGetIntersectionInstanceCustomIndex(sq, true);
          pre_prim_idx = rayQueryGetIntersectionPrimitiveIndex(sq, true);

          const float pre_vz = view.point_world_to_view(pre_wp).z;
          /* Replacing a rejected sample with any accepted neighbor raises the
           * coverage of a dithered layer from a to 1 - (1 - a)^4. Keep the original
           * raster sample and only reuse a ray hit when it agrees with its depth. */
          const bool raster_alpha =
              deferred_alpha && !peel_alpha && pre_inst_id < srt.pathtracing_data.instance_count &&
              (srt.instance_buf[pre_inst_id].visibility_mask & PT_INST_FLAG_CAMERA_ALPHA) != 0u;
          if (covered_query) {
            src_px = covered_px;
            raw_d = covered_depth;
          }
          else if (raster_alpha) {
            has_pre_hit = raw_d > 0.0f &&
                          abs(primary_view_position(view, uv_trace, raw_d).z - pre_vz) <=
                              primary_query_tolerance(view, qt);
          }
          else {
            float best_err = 1.0e30f;
            for (int dy = 0; dy <= 1; dy++) {
              for (int dx = 0; dx <= 1; dx++) {
                const int2 cand = clamp(b_px + int2(dx, dy), int2(0), full_res - 1);
                const float cd = texelFetch(srt.in_depth_tx, cand, 0).r;
                if (cd > 0.0f) {
                  const float2 cuv = (float2(cand) + 0.5f) / float2(full_res);
                  const float err = abs(primary_view_position(view, cuv, cd).z - pre_vz);
                  if (err < best_err ||
                      (err == best_err && all(equal(cand, center_px)) &&
                       gbuf_reader.read_header(src_px).has_transmission()))
                  {
                    best_err = err;
                    src_px = cand;
                    raw_d = cd;
                  }
                }
              }
            }
          }
        }
        else if (any_sky) {
          raw_d = 0.0f;
        }
      }
      else if (any_sky) {
        raw_d = 0.0f;
      }
    }
    else {
      raw_d = 0.0f;
    }
  }

  const float2 uv_src = (float2(src_px) + 0.5f) / float2(full_res);
  const gbuffer::Layers gbuf = gbuf_reader.read_layers(src_px);
  const float3 sky_or_em = max(texelFetch(srt.in_emission_tx, src_px, 0).rgb, float3(0.0f));

  const bool raster_holdout = (raw_d > 0.0f) && gbuf.header.is_empty();
  const bool raster_sky = (raw_d <= 0.0f) || raster_holdout;
  if (raster_sky) {
    if (is_refraction_layer) {
      imageStore(srt.out_pos_t_img, px, float4(0.0f, 0.0f, 0.0f, -1.0f));
      imageStore(srt.out_motion_img, px, float4(0.0f, 0.0f, 0.0f, 1.0e10f));
      PrimarySurfaceRecord sky_ps;
      sky_ps.disocc_age_flags_pad = float4(0.0f);
      sky_ps.sss_params = float4(0.0f);
      sky_ps.npr_direct_inst = float4(0.0f, 0.0f, 0.0f, -1.0f);
      sky_ps.src_px_prim_pad = int4(src_px, -1, 0);
      srt.out_primary_surface_buf[uint(px.y) * uint(res.x) + uint(px.x)] = sky_ps;
      return;
    }
    /* Dithered alpha can leave the raster sample empty. Recover foreground
     * transparent geometry with the exact trace ray instead of falling back to sky.
     * Holdout pixels have valid depth and must never recover geometry or leak sky. */
    const bool recover_from_sky = peel_alpha && !raster_holdout;
    if (recover_from_sky) {
      rayQuery tq;
      rayQueryInitialize(
          tq, srt.scene_as, gpu_RayFlagsOpaque, 0x04u, ro, 1e-4f, ray_dir_trace, 1.0e20f);
      while (rayQueryProceed(tq)) {
      }
      if (rayQueryGetIntersectionType(tq, true) != gpu_RayQueryCommittedIntersectionNone) {
        const uint cand_inst = rayQueryGetIntersectionInstanceCustomIndex(tq, true);
        if (cand_inst < srt.pathtracing_data.instance_count &&
            (srt.instance_buf[cand_inst].visibility_mask & PT_INST_FLAG_CAMERA_ALPHA) != 0u &&
            (srt.instance_buf[cand_inst].visibility_mask & PT_INST_FLAG_HOLDOUT_MASK) == 0u)
        {
          has_pre_hit = true;
          const float qt_tr = rayQueryGetIntersectionT(tq, true);
          pre_wp = ro + ray_dir_trace * qt_tr;
          pre_hit_t = qt_tr;
          pre_inst_id = cand_inst;
          pre_prim_idx = rayQueryGetIntersectionPrimitiveIndex(tq, true);
        }
        else {
          has_pre_hit = false;
        }
      }
      else {
        has_pre_hit = false;
      }
    }
    if (!recover_from_sky || !has_pre_hit) {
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
    /* On a miss keep the varying part of the primary ray for volume integration. */
    imageStore(srt.out_pos_t_img, px, float4(view.is_perspective() ? sky_dir : ro, -1.0f));
    imageStore(srt.out_norm_rough_img, px, float4(0.0f, 0.0f, 1.0f, 1.0f));
    imageStore(srt.out_diff_img, px, float4(0.0f));
    imageStore(srt.out_spec_img, px, float4(0.0f));
    imageStore(srt.out_emis_trans_img, px, float4(raster_holdout ? float3(0.0f) : sky_or_em, 0.0f));
    imageStore(srt.out_motion_img, px, float4(sky_mv, 0.0f, 1.0e10f));
    imageStore(srt.out_trans_img, px, float4(0.0f));
    imageStore(srt.out_hist_age_img, px, float4(0.0f));
    PrimarySurfaceRecord sky_ps;
    sky_ps.disocc_age_flags_pad = float4(0.0f);
    sky_ps.sss_params = float4(0.0f);
    sky_ps.npr_direct_inst = float4(0.0f, 0.0f, 0.0f, -1.0f);
    sky_ps.src_px_prim_pad = int4(src_px, -1, 0);
    srt.out_primary_surface_buf[uint(px.y) * uint(res.x) + uint(px.x)] = sky_ps;
    return;
    }
  }

  const bool allow_rigid_mv = (srt.pathtracing_data.vol_pad2 & PT_DATA_FLAG2_RIGID_MV) != 0u ||
                              (srt.pathtracing_data.pad0 & PT_DATA_FLAG_USE_DEFORM_MV) != 0u;
  const bool allow_deform_mv = (srt.pathtracing_data.pad0 & PT_DATA_FLAG_USE_DEFORM_MV) != 0u;
  const float4 vp = texelFetch(srt.in_vector_tx, src_px, 0);
  /* 全分辨率也做精确光线对齐：消除深度缓冲 Z 量化导致的主表面偏移，并省掉 pt_trace_pixel 冗余求交 */
  const bool need_snap = true;

  const float3 wp_approx = raster_sky ?
                               pre_wp :
                               view.point_view_to_world(primary_view_position(view, uv_trace, raw_d));
  const float t_approx = length(wp_approx - ro);
  float3 wp = wp_approx;
  float hit_t = t_approx;
  uint snapped_inst_id = 0xFFFFFFFFu;
  uint snapped_prim_idx = 0xFFFFFFFFu;
  if (has_pre_hit) {
    /* 上方 2x2 深度匹配已拿到精确主交点，直接复用并跳过重复 snap_q */
    wp = pre_wp;
    hit_t = pre_hit_t;
    snapped_inst_id = pre_inst_id;
    snapped_prim_idx = pre_prim_idx;
  }
  else if (need_snap) {
    /* 沿 uv_trace 抓点，消除 50%/67%/75% 下 uv_src 恒定 +0.5 full-res px 偏心抖动 */
    const float3 ray_dir = ray_dir_trace;
    const float tol = primary_query_tolerance(view, t_approx);
    const float t_cur = max(0.0f, t_approx - tol);
    const float t_max_q = t_approx + tol;
    if (t_cur < t_max_q) {
      rayQuery snap_q;
      rayQueryInitialize(
          snap_q, srt.scene_as, gpu_RayFlagsOpaque, 0x04u, ro, t_cur, ray_dir, t_max_q);
      while (rayQueryProceed(snap_q)) {
      }
      if (rayQueryGetIntersectionType(snap_q, true) != gpu_RayQueryCommittedIntersectionNone) {
        const float qt = rayQueryGetIntersectionT(snap_q, true);
        wp = ro + ray_dir * qt;
        hit_t = qt;
        snapped_inst_id = rayQueryGetIntersectionInstanceCustomIndex(snap_q, true);
        snapped_prim_idx = rayQueryGetIntersectionPrimitiveIndex(snap_q, true);
      }
    }
  }
  /* The uncertainty of the depth sample must not hide a separate transparent layer. */
  const float snap_tol = view.is_perspective() ? max(0.015f, t_approx * 0.005f) :
                                                 max(1e-4f, abs(view.far() - view.near()) * 1e-6f);
  bool has_fg_trans_in_front = false;
  if (!raster_sky && peel_alpha && (t_approx - snap_tol) > 1e-4f) {
    rayQuery fg_q;
    rayQueryInitialize(fg_q,
                       srt.scene_as,
                       gpu_RayFlagsOpaque,
                       0x04u,
                       ro,
                       1e-4f,
                       ray_dir_trace,
                       t_approx - snap_tol);
    while (rayQueryProceed(fg_q)) {
    }
    if (rayQueryGetIntersectionType(fg_q, true) != gpu_RayQueryCommittedIntersectionNone) {
      const uint fg_inst = rayQueryGetIntersectionInstanceCustomIndex(fg_q, true);
      if (fg_inst < srt.pathtracing_data.instance_count &&
          (srt.instance_buf[fg_inst].visibility_mask & PT_INST_FLAG_CAMERA_ALPHA) != 0u &&
          (srt.instance_buf[fg_inst].visibility_mask & PT_INST_FLAG_HOLDOUT_MASK) == 0u)
      {
        has_fg_trans_in_front = true;
      }
    }
  }
  const bool recovered_trans = raster_sky;

  float3 diff_col = float3(0.0f);
  float3 sss_radius = float3(0.0f);
  float sss_energy = 0.0f;
  uint hair_params = 0u;
  float4 hair_axis = float4(0.0f);
  float3 spec_col = float3(0.0f);
  float3 trans_col = float3(0.0f);
  float3 n_out = recovered_trans ? -ray_dir_trace : float3(0.0f, 0.0f, 1.0f);
  float r_spec_sum = 0.0f;
  float w_spec_sum = 0.0f;
  float r_trans = 1.0f;
  bool has_spec = false;
  bool has_trans = false;
  bool has_refraction = false;
  bool is_thin_glass = false;
  float trans_out = 0.0f;
  float ior_out = 1.5f;
  float w_best = -1.0f;

  const uchar cnt = recovered_trans ? uchar(0) : gbuf.header.closure_len();
  const uint3 bins = gbuf.header.bin_index_per_layer();
  const bool has_npr_payload = gbuf.header.has_npr_payload();
  int active_closures = 0;
  bool all_npr_direct = has_npr_payload;
  bool any_diff_closure = false;
  bool any_spec_closure = false;
  float npr_diff_ind_w = 0.0f;
  float npr_spec_ind_w = 0.0f;
  float3 npr_direct_rad = float3(0.0f);
  for (int i = 0; i < 3; i++) {
    if (i < int(cnt)) {
      ClosureUndetermined cl = gbuf.layer[i];
      if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_NPR_COMPONENTS) != 0u &&
          !gbuf.header.has_npr_payload() && cl.type != CLOSURE_NONE_ID)
      {
        cl.color = gbuf_reader.read_npr_radiance(src_px, GBUF_NPR_COLOR_LAYER + bins[i]);
      }
      if (cl.type != CLOSURE_NONE_ID) {
        active_closures++;
        all_npr_direct = all_npr_direct && cl.npr.enabled;
        if (cl.npr.enabled) {
          npr_direct_rad += cl.npr.additive + cl.color * cl.npr.multiplier;
        }
        if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
            cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
        {
          any_diff_closure = true;
          npr_diff_ind_w = max(npr_diff_ind_w, cl.npr.indirect_weight);
        }
        else {
          any_spec_closure = true;
          npr_spec_ind_w = max(npr_spec_ind_w, cl.npr.indirect_weight);
        }
      }
      const float w = max(cl.color.x, max(cl.color.y, cl.color.z));
      if (w > w_best) {
        w_best = w;
        n_out = cl.N;
      }
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID) {
        diff_col += cl.color;
        if (cl.type == CLOSURE_BSDF_DIFFUSE_ID && cl.data.w > 0.0f) {
          /* Reuse the existing primary record. Keep the IOR in half precision and
           * the two bounded parameters in the low bytes. */
          const uint extra = uint(cl.data.w) - 1u;
          const float angle = float(extra >> 7u) / 128.0f;
          const float roughness = max(float(extra & 127u) / 127.0f, 0.001f);
          const float2 axis = closure_tangent_angle_unpack(cl.N, angle);
          hair_axis = float4(closure_tangent_unpack(axis), -roughness);
          const float ior = 1.0f / max(cl.data.y, 1.0f / 63.0f);
          hair_params = packHalf2x16(float2(0.0f, ior)) |
                        uint(round(cl.data.x * 255.0f)) | (uint(round(cl.data.z * 255.0f)) << 8u);
        }
        if (cl.type == CLOSURE_BSSRDF_BURLEY_ID) {
          sss_radius = cl.data.rgb;
          sss_energy += reduce_add(cl.color);
        }
      }
      else if (cl.type == CLOSURE_BSDF_TRANSLUCENT_ID) {
        /* 半透材质（窗帘、树叶、纸张）是漫反射透射，绝不能标为 thin_glass 去做折射 */
        trans_col += cl.color;
        trans_out = max(trans_out, max(w, 0.02f));
        has_trans = true;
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
        has_refraction = true;
        if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) {
          ior_out = max(cl.data.y, 1.0f);
        }
        else {
          is_thin_glass = true;
        }
      }
    }
  }
  /* Reject mismatched snap proxies so a raster surface never inherits another object's
   * geometry, material flags, or motion (shadow shells and mesh<->hair cross-snaps). */
  if (snapped_inst_id < srt.pathtracing_data.instance_count) {
    const uint snap_mask = srt.instance_buf[snapped_inst_id].visibility_mask;
    const bool is_shell = (snap_mask & PT_INST_FLAG_SHADOW_SHELL) != 0u;
    const bool is_curve = (snap_mask & PT_INST_FLAG_CURVES) != 0u;
    if (is_shell || (hair_params != 0u && !is_curve) || (hair_params == 0u && is_curve)) {
      wp = wp_approx;
      hit_t = t_approx;
      snapped_inst_id = 0xFFFFFFFFu;
      snapped_prim_idx = 0xFFFFFFFFu;
    }
  }
  const float vz = (srt.pathtracing_data.curr_world_to_view * float4(wp, 1.0f)).z;
  const bool npr_skip_direct =
      ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_NPR_COMPONENTS) != 0u) &&
      ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_SHADOW_PASS) == 0u) &&
      (active_closures > 0) && all_npr_direct;
  if (npr_skip_direct) {
    npr_direct_rad += gbuf_reader.read_npr_rim(gbuf.header, src_px);
  }
  uint npr_pixel_flags = 0u;
  if (npr_skip_direct) {
    npr_pixel_flags |= 1u;
  }
  if (has_npr_payload) {
    npr_pixel_flags |= 2u;
    if (any_diff_closure && npr_diff_ind_w <= 1e-6f) {
      npr_pixel_flags |= 4u;
    }
    if (any_spec_closure && npr_spec_ind_w <= 1e-6f) {
      npr_pixel_flags |= 8u;
    }
  }
  if (recovered_trans) {
    npr_pixel_flags |= 16u;
  }
  if (has_fg_trans_in_front) {
    npr_pixel_flags |= 32u;
  }
  if (peel_alpha) {
    npr_pixel_flags |= 64u;
  }
  const float r_spec = has_spec ? (r_spec_sum / max(w_spec_sum, 1e-5f)) : 1.0f;
  const float r_out = has_trans ? (has_spec ? min(r_spec, r_trans) : r_trans) : r_spec;
  /* 玻璃材质没有漫反射底色，把透射染色借存�? out_diff_img.rgb 中供 Slang 读取 */
  /* 保留半透混合材质的漫反射+透射能量；纯玻璃材质由 trans_col 主导 */

  /* 屏幕运动矢量 + 动态物体上一帧世界位�? (用于准确 mv_z) */
  float2 mv_px = float2(0.0f);
  float3 prev_wp = wp;
  bool use_raster = !srt.shutter_motion || hair_params != 0u ||
                    snapped_inst_id >= srt.pathtracing_data.instance_count;
  if (allow_rigid_mv && snapped_inst_id < srt.pathtracing_data.instance_count) {
    const InstanceRecord inst = srt.instance_buf[snapped_inst_id];
    use_raster = use_raster || (inst.visibility_mask & PT_INST_FLAG_DEFORMING) != 0u;
    /* Static instances have identical current/previous transforms: skip per-pixel inverse(mat4). */
    const bool inst_moved =
        any(notEqual(inst.object_to_world[3], inst.prev_object_to_world[3])) ||
        any(notEqual(inst.object_to_world[0], inst.prev_object_to_world[0])) ||
        any(notEqual(inst.object_to_world[1], inst.prev_object_to_world[1])) ||
        any(notEqual(inst.object_to_world[2], inst.prev_object_to_world[2]));
    if (inst_moved) {
      prev_wp = (inst.prev_object_to_world *
                 (inverse(inst.object_to_world) * float4(wp, 1.0f)))
                    .xyz;
    }
  }
  /* Rigid transforms give exact reprojection across a shutter. For vertex motion use a
   * linear extrapolation of the raster vector, falling back to the other shutter endpoint. */
  const bool prev_valid = srt.velocity_scale.x != 0.0f && vp.x != VELOCITY_INVALID &&
                          !any(isnan(vp.xy)) && !any(isinf(vp.xy));
  const bool next_valid = srt.velocity_scale.y != 0.0f && vp.z != VELOCITY_INVALID &&
                          !any(isnan(vp.zw)) && !any(isinf(vp.zw));
  bool used_raster_deform_mv = false;
  if (allow_deform_mv && !recovered_trans && use_raster && (prev_valid || next_valid)) {
    const float2 velocity = prev_valid ? vp.xy * srt.velocity_scale.x :
                                        vp.zw * srt.velocity_scale.y;
    mv_px = velocity * 100.0f * float2(float(res.x), -float(res.y));
    if (srt.shutter_motion) {
      mv_px = clamp(mv_px, -float2(res), float2(res));
    }
    used_raster_deform_mv = true;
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
    else {
      /* A point behind the previous camera has no valid screen history. Keep the
       * sentinel finite in FP16 and outside the viewport for both denoisers. */
      mv_px = float2(-float(res.x), 0.0f);
    }
  }
  const float2 trace_jitter_delta =
      (srt.pathtracing_data.prev_jitter - srt.pathtracing_data.curr_jitter) *
      (float2(res) / float2(full_res));
  const float prev_vz = (srt.pathtracing_data.prev_world_to_view * float4(prev_wp, 1.0f)).z;
  float mv_z = abs(prev_vz) - abs(vz);
  if (used_raster_deform_mv && (srt.pathtracing_data.pad0 & PT_DATA_FLAG_PREV_MOTION_VALID) != 0u) {
    const float2 prev_px_deform = float2(px) + trace_jitter_delta + float2(mv_px.x, -mv_px.y);
    if (prev_px_deform.x >= 0.0f && prev_px_deform.y >= 0.0f &&
        prev_px_deform.x < float(res.x) && prev_px_deform.y < float(res.y))
    {
      const int2 deform_np = clamp(int2(round(prev_px_deform)), int2(0), res - 1);
      const float4 prev_m = texelFetch(srt.in_prev_motion_tx, deform_np, 0);
      if (abs(prev_m.w) < 1.0e9f && abs(abs(prev_m.w) - abs(vz)) < 0.25f * max(abs(vz), 1.0f)) {
        mv_z = abs(prev_m.w) - abs(vz);
      }
    }
  }

  imageStore(srt.out_pos_t_img, px, float4(wp, hit_t));
  imageStore(srt.out_norm_rough_img, px, float4(n_out, r_out));
  imageStore(srt.out_diff_img, px, float4(diff_col, w_best));
  imageStore(srt.out_spec_img, px, float4(spec_col, ior_out));
  imageStore(srt.out_emis_trans_img, px, float4(recovered_trans ? float3(0.0f) : sky_or_em, trans_out));
  imageStore(srt.out_motion_img, px, float4(mv_px, mv_z, vz));
  /* Negative tags diffuse transmission. Roughness and IOR do not identify the closure. */
  const float transmission_kind = has_trans && !has_refraction ? -1.0f :
                                  is_thin_glass ? 1.0f : 0.0f;
  imageStore(srt.out_trans_img, px, float4(trans_col, transmission_kind));
  const bool valid_ids = (snapped_inst_id < (1u << 24u)) && (snapped_prim_idx < (1u << 24u));
  /* 跨帧 viewZ 重投影：抓柱子/家具后方 3~30px 的遮挡解除带（屏幕边缘检测漏掉的中间新露出区）。
   * in_prev_motion_tx 存的是上一帧 out_motion = float4(mv_px, mv_z, vz)，.z 为上帧该像素 viewZ。
   * 当前像素沿 mv_px 回到上帧坐标，读上帧该处 viewZ，与当前点在上帧的 viewZ (prev_vz) 对比。 */
  float prev_disoccluded = 0.0f;
  float hist_age = 0.0f;
  if ((srt.pathtracing_data.pad0 & PT_DATA_FLAG_PREV_MOTION_VALID) != 0u) {
    const float2 prev_px_f = float2(px) + trace_jitter_delta + float2(mv_px.x, -mv_px.y);
    if (prev_px_f.x < 0.0f || prev_px_f.y < 0.0f ||
        prev_px_f.x >= float(res.x) || prev_px_f.y >= float(res.y))
    {
      prev_disoccluded = 1.0f;
      hist_age = 0.0f;
    }
    else {
      const int2 base_p = clamp(int2(floor(prev_px_f)), int2(0), res - 1);
      float best_gap = 1.0e30f;
      float best_age = 0.0f;
      const float vz_scale = max(abs(prev_vz), 0.5f);
      const float max_gap = vz_scale * 0.08f + 0.04f;
      for (int dy = 0; dy <= 1; dy++) {
        for (int dx = 0; dx <= 1; dx++) {
          const int2 np = clamp(base_p + int2(dx, dy), int2(0), res - 1);
          const float np_vz = texelFetch(srt.in_prev_motion_tx, np, 0).w;
          const float gap = abs(abs(np_vz) - abs(prev_vz));
          if (gap < best_gap) {
            best_gap = gap;
            best_age = texelFetch(srt.in_prev_hist_age_tx, np, 0).r;
          }
        }
      }
      if (best_gap > max_gap) {
        prev_disoccluded = 1.0f;
        hist_age = 0.0f;
      }
      else {
        hist_age = min(best_age + 1.0f, 32.0f);
      }
    }
  }
  imageStore(srt.out_hist_age_img, px, float4(hist_age, 0.0f, 0.0f, 0.0f));
  PrimarySurfaceRecord hit_ps;
  hit_ps.disocc_age_flags_pad = float4(
      prev_disoccluded, hist_age, float(npr_pixel_flags), uintBitsToFloat(hair_params));
  /* EEVEE expresses Random Walk radii in Burley units. Undo the 4*pi scale before
   * sampling path lengths. The trace stage consumes this immutable record without overwriting it. */
  /* The strand and subsurface closures share the diffuse reservoir. */
  hit_ps.sss_params = hair_params != 0u ?
                          hair_axis :
                          float4(sss_radius * (0.25f / M_PI),
                                 sss_energy / max(reduce_add(diff_col), 1e-8f));
  /* NPR direct and camera peeling are mutually exclusive. Rejected sky samples already
   * contain the camera world, only a covered alpha candidate needs the saved background. */
  float3 radiance = npr_skip_direct ? npr_direct_rad : float3(0.0f);
  if (peel_alpha) {
    bool may_peel = has_fg_trans_in_front || !valid_ids;
    if (snapped_inst_id < srt.pathtracing_data.instance_count) {
      may_peel = may_peel || (srt.instance_buf[snapped_inst_id].visibility_mask &
                               PT_INST_FLAG_CAMERA_ALPHA) != 0u;
    }
    /* At reduced resolution a ray can miss a thin foreground while src_px still
     * holds that surface. Only an unscaled sky sample guarantees a clean background. */
    if (recovered_trans && !is_scaled) {
      radiance = sky_or_em;
    }
    else if (recovered_trans || may_peel) {
      radiance = texelFetch(srt.in_camera_background_tx, src_px, 0).rgb;
    }
  }
  hit_ps.npr_direct_inst = float4(radiance, valid_ids ? float(snapped_inst_id) : -1.0f);
  hit_ps.src_px_prim_pad = int4(src_px, valid_ids ? int(snapped_prim_idx) : -1, has_refraction ? 2 : 1);
  srt.out_primary_surface_buf[uint(px.y) * uint(res.x) + uint(px.x)] = hit_ps;
}

PipelineCompute gbuf_unpack(unpack_comp);
/* NOTE: BSL shader name = <namespace with underscores>_<Pipeline variable name>.
 * namespace eevee::pathtracing + `gbuf_unpack` => "eevee_pathtracing_gbuf_unpack",
 * which matches the StaticShader lookup in eevee_pathtracing.hh. Renaming this
 * variable requires updating that lookup string too. */

}  // namespace eevee::pathtracing
