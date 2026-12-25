/* SPDX-FileCopyrightText: 2017-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Depth shader that can stochastically discard transparent pixel.
 */
#pragma once

#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_outline_shell_lib.bsl.hh"
#include "eevee_transparency.bsl.hh"
#include "eevee_utility_tx.bsl.hh"
#include "eevee_velocity.bsl.hh"

float4 closure_to_rgba_depth(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  float4 out_color;
  out_color.rgb = sd.emission;
  out_color.a = saturate(1.0f - average(sd.transmittance));

  /* Reset for the next closure tree. */
  closure_weights_reset(kg, sd, 0.0f);

  return out_color;
}

namespace eevee {

bool planar_shadow_quad_is_clipped(KernelGlobals &kg, float clip_distance, float inv_w)
{
#ifdef MAT_PLANAR_EARLY_SHADOW_CLIP
  if (kg.pipe.use_material_shadow_query) [[static_branch]] {
    /* The smooth varying divided by clip W is affine in window coordinates. Keep a
     * quad-width margin on both sides of a derivative pair: visible lanes must keep
     * their helper lanes for implicit texture LOD and bump derivatives. */
    float distance = clip_distance * inv_w;
    float margin = 2.0f * gpu_fwidth(distance) + 1.0e-7f;
    return kg.material_shadow.material_shadow_phase != 0 && kg.material_shadow.is_enabled() &&
           distance > margin;
  }
#endif
  return false;
}

struct StencilWriterSurfaceData {
  [[push_constant]] int stencil_writer_reference;
};

struct HardwareShadowReceiverData {
  [[push_constant]] bool hwrt_cast_shadow_overlap;
  [[push_constant]] bool hwrt_shadow_receiver;
};

/* WORKAROUND(fclem): This is not supposed to be needed.
 * But Metal still writes to the velocity buffer if the frag output is defined. And conditions are
 * not yet supported on in/out. */
template<bool with_velocity> struct SurfaceDepthFragOut {};

template<> struct SurfaceDepthFragOut<false> {
  [[frag_color(PREPASS_FRAG_OUT_NORMAL)]] float4 normal;
  [[frag_color(PREPASS_FRAG_OUT_OB_ID)]] uint object_id;
  [[frag_color(PREPASS_FRAG_OUT_HWRT_RECEIVER_ID)]] uint2 hwrt_receiver_id;
};

template<> struct SurfaceDepthFragOut<true> {
  [[frag_color(PREPASS_FRAG_OUT_NORMAL)]] float4 normal;
  [[frag_color(PREPASS_FRAG_OUT_OB_ID)]] uint object_id;
  [[frag_color(PREPASS_FRAG_OUT_VELOCITY)]] float4 velocity;
  [[frag_color(PREPASS_FRAG_OUT_HWRT_RECEIVER_ID)]] uint2 hwrt_receiver_id;
};


template<bool with_velocity>
[[fragment]]
void surf_depth([[resource_table]] KernelGlobals &kg,
                [[resource_table]] PipelineConstants &pipe,
                [[resource_table]] const HardwareShadowReceiverData &hwrt_receiver,
                [[resource_table]] const Uniform &uni,
                [[resource_table]] const Sampling &sampling,
                [[resource_table]] const UtilityTexture &util_tx,
                [[resource_table]] const draw::View &views,
                [[resource_table, condition(is_stencil_writer_surface)]]
                const StencilWriterSurfaceData &stencil_writer,
                [[resource_table]] [[condition(use_velocity)]] const GeometryVelocity &geo_vel,
                [[frag_coord]] const float4 frag_co,
                [[in]] const VertOutCommon &interp,
                [[in]] [[condition(is_curves)]] const VertOutCurves &curves_interp,
                [[in]] [[condition(is_pointcloud)]] const VertOutPointcloud &ptcloud_interp,
                [[in]] [[condition(is_gsplat)]] const VertOutGSplat &gsplat_interp,
                [[in]] [[condition(use_velocity)]] const VertOutVelocity &motion,
                [[in]] [[condition(use_clip_plane)]] const VertOutClipPlane &clip_interp,
                [[out]] SurfaceDepthFragOut<with_velocity> &frag_out,
                [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
                [[front_facing]] const bool front_face)
{
#ifdef MAT_OUTLINE_SHELL_SELF_OCCLUSION
  if (outline_shell_self_occluded(interp.resource_id_raw, frag_co)) {
    gpu_discard_fragment();
    return;
  }
#endif
  float out_depth = frag_co.z;
  if (pipe.use_clip_plane) [[static_branch]] {
    if (planar_shadow_quad_is_clipped(kg, clip_interp.clip_distance, frag_co.w)) {
      gpu_discard_fragment();
      return;
    }
  }
  material_surface_cull_discard(front_face);
    const ViewMatrices view = views.get(0);

    float3 barycentric_co = float3(0.0f);
    if (pipe.use_barycentric) [[static_branch]] {
      barycentric_co = bary_co;
    }

    ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
    if (pipe.is_mesh) [[static_branch]] {
      init_globals_mesh(interp, sd, barycentric_co);
    }
    else if (pipe.is_curves) [[static_branch]] {
      init_globals_curves(interp, curves_interp, sd, view);
    }
    else if (pipe.is_pointcloud) [[static_branch]] {
      init_globals_pointcloud(ptcloud_interp, sd);
    }

  bool covered = true;
#ifdef MAT_GBUFFER_OUTPUT
  covered = material_gbuffer_prepare(kg, sd, out_depth);
#endif
  if (!covered) {
    gpu_discard_fragment();
    return;
  }

  if (pipe.use_transparency) [[static_branch]] {
    nodetree_surface(kg, sd, 0.0f);

    if (pipe.is_gsplat) [[static_branch]] {
      sd.transmittance = gsplat_amend_transmittance(gsplat_interp, sd.transmittance);
    }

    float threshold;
#if defined(MAT_OUTLINE_OCCLUSION)
    /* Outline resolve needs a binary front-most surface mask. Treat any visible transparent
     * coverage as an occluder, but keep fully transparent regions from writing depth. */
    threshold = 1.0f - 1e-5f;
#else
    float noise_offset = sampling.rng_1D_get(SAMPLING_TRANSPARENCY);
    threshold = hashed_transparency::alpha_threshold(
        uni.pipeline_buf.alpha_hash_scale, noise_offset, sd.P);
#endif

    float transparency = average(sd.transmittance);
    bool discard_surface = transparency > threshold;
#ifdef MAT_OUTLINE_SHELL
    discard_surface = discard_surface || transparency >= 1.0f;
#endif
    if (discard_surface) {
      gpu_discard_fragment();
      return;
    }
  }

  if (pipe.use_clip_plane) [[static_branch]] {
    /* Do not use hardware clip planes as they modify the rasterization (some GPUs add vertices).
     * This would in turn create a discrepancy between the pre-pass depth and the G-buffer depth
     * which exhibits missing pixels data. */
    if (clip_interp.clip_distance > 0.0f) {
      gpu_discard_fragment();
      return;
    }
  }

  float depth_offset = 0.0f;
#ifdef MAT_DEPTH_OFFSET
  depth_offset = nodetree_depth_offset(kg, sd);
#endif

  if constexpr (with_velocity) {
    if (pipe.use_velocity) [[static_branch]] {
      const ViewMatrices view = views.get(0);
      float3 P_prv = interp.P + motion.prev;
      float3 P = interp.P;
      float3 P_nxt = interp.P + motion.next;
#  ifdef MAT_DEPTH_OFFSET
      P_prv = geo_vel.camera.depth_offset_position(geo_vel.camera.camera_prev.viewmat,
                                                  geo_vel.camera.camera_prev.viewinv,
                                                  P_prv, depth_offset);
      P = geo_vel.camera.depth_offset_position(geo_vel.camera.camera_curr.viewmat,
                                              geo_vel.camera.camera_curr.viewinv,
                                              P, depth_offset);
      P_nxt = geo_vel.camera.depth_offset_position(geo_vel.camera.camera_next.viewmat,
                                                  geo_vel.camera.camera_next.viewinv,
                                                  P_nxt, depth_offset);
#  endif
      frag_out.velocity = velocity::pack(geo_vel.camera.surface_velocity_local(view, P_prv, P, P_nxt));
    }
  }

#ifdef MAT_DEPTH_OFFSET
  material_depth_offset_write(kg, sd, depth_offset, out_depth);
#endif

  /* Always written, but may be optimized out by frame-buffer/subpass setup. */
#ifdef MAT_GBUFFER_NORMAL
  frag_out.normal = float4(sd.N * 0.5f + 0.5f, 0.0f);
#else
  frag_out.normal = float4(normalize(interp.N) * 0.5f + 0.5f, 0.0f);
#endif
#ifdef MAT_NODE_SHADOW_CACHE_RECEIVER
  frag_out.normal.a = 1.0f;
#else
  if (hwrt_receiver.hwrt_shadow_receiver) {
    frag_out.normal.a = 2.0f / 3.0f;
  }
#endif
  frag_out.hwrt_receiver_id = uint2((interp.resource_id_raw & 0x7FFFFFFFu) |
                                    (hwrt_receiver.hwrt_cast_shadow_overlap ? 0x80000000u : 0u), 0u);
  frag_out.object_id = interp.resource_id_raw & 0xFFFFu;
  if (pipe.is_stencil_writer_surface) [[static_branch]] {
    frag_out.object_id = uint(stencil_writer.stencil_writer_reference) & 15u;
  }
}
template<bool with_velocity>
[[fragment]]
void surf_depth_offset([[resource_table]] KernelGlobals &kg,
                [[resource_table]] PipelineConstants &pipe,
                [[resource_table]] const HardwareShadowReceiverData &hwrt_receiver,
                [[resource_table]] const Uniform &uni,
                [[resource_table]] const Sampling &sampling,
                [[resource_table]] const UtilityTexture &util_tx,
                [[resource_table]] const draw::View &views,
                [[resource_table, condition(is_stencil_writer_surface)]]
                const StencilWriterSurfaceData &stencil_writer,
                [[resource_table]] [[condition(use_velocity)]] const GeometryVelocity &geo_vel,
                [[frag_coord]] const float4 frag_co,
                [[in]] const VertOutCommon &interp,
                [[in]] [[condition(is_curves)]] const VertOutCurves &curves_interp,
                [[in]] [[condition(is_pointcloud)]] const VertOutPointcloud &ptcloud_interp,
                [[in]] [[condition(is_gsplat)]] const VertOutGSplat &gsplat_interp,
                [[in]] [[condition(use_velocity)]] const VertOutVelocity &motion,
                [[in]] [[condition(use_clip_plane)]] const VertOutClipPlane &clip_interp,
                [[out]] SurfaceDepthFragOut<with_velocity> &frag_out,
                [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
                [[front_facing]] const bool front_face,
                [[frag_depth(any)]] float &out_depth)
{
  out_depth = frag_co.z;
  if (pipe.use_clip_plane) [[static_branch]] {
    if (planar_shadow_quad_is_clipped(kg, clip_interp.clip_distance, frag_co.w)) {
      gpu_discard_fragment();
      return;
    }
  }
  material_surface_cull_discard(front_face);
    const ViewMatrices view = views.get(0);

    float3 barycentric_co = float3(0.0f);
    if (pipe.use_barycentric) [[static_branch]] {
      barycentric_co = bary_co;
    }

    ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
    if (pipe.is_mesh) [[static_branch]] {
      init_globals_mesh(interp, sd, barycentric_co);
    }
    else if (pipe.is_curves) [[static_branch]] {
      init_globals_curves(interp, curves_interp, sd, view);
    }
    else if (pipe.is_pointcloud) [[static_branch]] {
      init_globals_pointcloud(ptcloud_interp, sd);
    }

  bool covered = true;
#ifdef MAT_GBUFFER_OUTPUT
  covered = material_gbuffer_prepare(kg, sd, out_depth);
#endif
  if (!covered) {
    gpu_discard_fragment();
    return;
  }

#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH) && defined(MAT_MATERIAL_HW_SHADOW) && !defined(MAT_HWRT_RECEIVER_SURFACE_DEPTH)
  if (kg.pipe.use_material_shadow_query) [[static_branch]] {
    if (kg.material_shadow.is_enabled()) {
      ShadingData geometry = sd;
      const float receiver_offset = nodetree_depth_offset(kg, geometry);
      if (!material_depth_offset_is_zero(kg, sd, receiver_offset)) {
        sd.forward_lighting_P = material_depth_offset_world_position(kg, sd, receiver_offset);
      }
    }
  }
#endif
  if (pipe.use_transparency) [[static_branch]] {
    nodetree_surface(kg, sd, 0.0f);

    if (pipe.is_gsplat) [[static_branch]] {
      sd.transmittance = gsplat_amend_transmittance(gsplat_interp, sd.transmittance);
    }

    float threshold;
#if defined(MAT_OUTLINE_OCCLUSION)
    /* Outline resolve needs a binary front-most surface mask. Treat any visible transparent
     * coverage as an occluder, but keep fully transparent regions from writing depth. */
    threshold = 1.0f - 1e-5f;
#else
    float noise_offset = sampling.rng_1D_get(SAMPLING_TRANSPARENCY);
    threshold = hashed_transparency::alpha_threshold(
        uni.pipeline_buf.alpha_hash_scale, noise_offset, sd.P);
#endif

    float transparency = average(sd.transmittance);
    bool discard_surface = transparency > threshold;
#ifdef MAT_OUTLINE_SHELL
    discard_surface = discard_surface || transparency >= 1.0f;
#endif
    if (discard_surface) {
      gpu_discard_fragment();
      return;
    }
  }

  if (pipe.use_clip_plane) [[static_branch]] {
    /* Do not use hardware clip planes as they modify the rasterization (some GPUs add vertices).
     * This would in turn create a discrepancy between the pre-pass depth and the G-buffer depth
     * which exhibits missing pixels data. */
    if (clip_interp.clip_distance > 0.0f) {
      gpu_discard_fragment();
      return;
    }
  }

  float depth_offset = 0.0f;
#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH)
  depth_offset = nodetree_depth_offset(kg, sd);
#endif

  if constexpr (with_velocity) {
#ifdef MAT_GBUFFER_DEPTH
    /* Screen-space source data provides no local object motion. */
    frag_out.velocity = float4(VELOCITY_INVALID);
#else
    if (pipe.use_velocity) [[static_branch]] {
      const ViewMatrices view = views.get(0);
      float3 P_prv = interp.P + motion.prev;
      float3 P = interp.P;
      float3 P_nxt = interp.P + motion.next;
#  ifdef MAT_DEPTH_OFFSET
      P_prv = geo_vel.camera.depth_offset_position(geo_vel.camera.camera_prev.viewmat,
                                                  geo_vel.camera.camera_prev.viewinv,
                                                  P_prv, depth_offset);
      P = geo_vel.camera.depth_offset_position(geo_vel.camera.camera_curr.viewmat,
                                              geo_vel.camera.camera_curr.viewinv,
                                              P, depth_offset);
      P_nxt = geo_vel.camera.depth_offset_position(geo_vel.camera.camera_next.viewmat,
                                                  geo_vel.camera.camera_next.viewinv,
                                                  P_nxt, depth_offset);
#  endif
      frag_out.velocity = velocity::pack(geo_vel.camera.surface_velocity_local(view, P_prv, P, P_nxt));
    }
#endif
  }

#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH)
  material_depth_offset_write(kg, sd, depth_offset, out_depth);
#endif

  /* Always written, but may be optimized out by frame-buffer/subpass setup. */
#if defined(MAT_GBUFFER_WORLD_SURFACE)
  frag_out.normal = float4(sd.N * 0.5f + 0.5f, 1.0f / 3.0f);
  frag_out.hwrt_receiver_id = uint2(0xFFFFFFFFu, 0u);
  frag_out.object_id = 0u;
#else
#  ifdef MAT_GBUFFER_NORMAL
  frag_out.normal = float4(sd.N * 0.5f + 0.5f, 0.0f);
#  else
  frag_out.normal = float4(normalize(interp.N) * 0.5f + 0.5f, 0.0f);
#  endif
#ifdef MAT_NODE_SHADOW_CACHE_RECEIVER
  frag_out.normal.a = 1.0f;
#else
  if (hwrt_receiver.hwrt_shadow_receiver) {
    frag_out.normal.a = 2.0f / 3.0f;
  }
#endif
  frag_out.hwrt_receiver_id = uint2(interp.resource_id_raw & 0x7FFFFFFFu, 0u);
#ifdef MAT_HWRT_RECEIVER_SURFACE_DEPTH
  frag_out.hwrt_receiver_id.y = floatBitsToUint(frag_co.z);
#endif
  frag_out.object_id = interp.resource_id_raw & 0xFFFFu;
  if (pipe.is_stencil_writer_surface) [[static_branch]] {
    frag_out.object_id = uint(stencil_writer.stencil_writer_reference) & 15u;
  }
#endif
}


template void surf_depth<true>(KernelGlobals &,
                               PipelineConstants &,
                               const HardwareShadowReceiverData &,
                               const Uniform &,
                               const Sampling &,
                               const UtilityTexture &,
                               const draw::View &,
                               const StencilWriterSurfaceData &,
                               const GeometryVelocity &,
                               const float4,
                               const VertOutCommon &,
                               const VertOutCurves &,
                               const VertOutPointcloud &,
                               const VertOutGSplat &,
                               const VertOutVelocity &,
                               const VertOutClipPlane &,
                               SurfaceDepthFragOut<true> &,
                               const float3,
                               const bool);
template void surf_depth<false>(KernelGlobals &,
                                PipelineConstants &,
                                const HardwareShadowReceiverData &,
                                const Uniform &,
                                const Sampling &,
                                const UtilityTexture &,
                                const draw::View &,
                                const StencilWriterSurfaceData &,
                                const GeometryVelocity &,
                                const float4,
                                const VertOutCommon &,
                                const VertOutCurves &,
                                const VertOutPointcloud &,
                                const VertOutGSplat &,
                                const VertOutVelocity &,
                                const VertOutClipPlane &,
                                SurfaceDepthFragOut<false> &,
                                const float3,
                                const bool);

template void surf_depth_offset<true>(KernelGlobals &,
                               PipelineConstants &,
                               const HardwareShadowReceiverData &,
                               const Uniform &,
                               const Sampling &,
                               const UtilityTexture &,
                               const draw::View &,
                               const StencilWriterSurfaceData &,
                               const GeometryVelocity &,
                               const float4,
                               const VertOutCommon &,
                               const VertOutCurves &,
                               const VertOutPointcloud &,
                               const VertOutGSplat &,
                               const VertOutVelocity &,
                               const VertOutClipPlane &,
                               SurfaceDepthFragOut<true> &,
                               const float3,
                               const bool, float &);
template void surf_depth_offset<false>(KernelGlobals &,
                                PipelineConstants &,
                                const HardwareShadowReceiverData &,
                                const Uniform &,
                                const Sampling &,
                                const UtilityTexture &,
                                const draw::View &,
                                const StencilWriterSurfaceData &,
                                const GeometryVelocity &,
                                const float4,
                                const VertOutCommon &,
                                const VertOutCurves &,
                                const VertOutPointcloud &,
                                const VertOutGSplat &,
                                const VertOutVelocity &,
                                const VertOutClipPlane &,
                                SurfaceDepthFragOut<false> &,
                                const float3,
                                const bool, float &);

}  // namespace eevee
