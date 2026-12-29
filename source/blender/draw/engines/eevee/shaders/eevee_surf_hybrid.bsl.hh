/* SPDX-FileCopyrightText: 2022-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Deferred lighting evaluation: Lighting is evaluated in a separate pass.
 *
 * Outputs shading parameter per pixel using a randomized set of BSDFs.
 * Some render-pass are written during this pass.
 */

#pragma once

#include "eevee_cryptomatte.bsl.hh"

#include "eevee_forward_lib.bsl.hh"
#include "eevee_gbuffer_write.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_transparency.bsl.hh"

float4 closure_to_rgba_hybrid(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  [[resource_table]] const eevee::PipelineConstants &pipe = kg.pipe;
  if (!kg.pipe.is_occupancy_pipe) [[static_branch]] {
    draw::ID id{sd.resource_id_raw};
    const uint resource_id = id.resource_id<1>();
    const float2 frag_co = sd.frag_co.xy;

    float3 radiance, transmittance;
    float3 nodetree_P = sd.P;
    sd.P = sd.forward_lighting_P;
    eevee::forward_lighting_eval(
        kg, sd, kg.view.get(0), resource_id, sd.thickness, frag_co, radiance, transmittance);

    /* Reset for the next closure tree. */
    float noise = kg.util_tx.fetch(frag_co, UTIL_BLUE_NOISE_LAYER).r;
    float closure_rand = fract(noise + kg.sampling.rng_1D_get(SAMPLING_CLOSURE));
    closure_weights_reset(kg, sd, closure_rand);

    if (pipe.use_forward_lighting && pipe.use_transparency) [[static_branch]] {
      [[resource_table]] eevee::LightprobeRenderData &lightprobes = kg.lightprobes;
      [[resource_table]] eevee::LightprobeSphereRenderData &lp_spheres = lightprobes.spheres;
      [[resource_table]] eevee::PreviousLayerHiZ &prev_hiz = kg.previous_layer_hiz;
      [[resource_table]] eevee::PreviousLayerRadiance &prev_radiance = kg.previous_layer_radiance;
      float3 V = -kg.view.get(0).world_incident_vector(sd.P);
      eevee::LightProbeSample samp = lightprobes.load(frag_co, sd.P, sd.N, V);
      float3 radiance_behind = lp_spheres.spherical_sample_normalized_with_parallax(
          samp, sd.P, V, 0.0);

      int2 texel = int2(frag_co);
      if (texelFetchExtend(prev_hiz.hiz_prev_tx, texel, 0).x != 1.0f) {
        radiance_behind = texelFetch(prev_radiance.previous_layer_radiance_tx, texel, 0).xyz;
      }

      radiance += radiance_behind * saturate(transmittance);
    }

    sd.P = nodetree_P;
    return float4(radiance, saturate(1.0f - average(transmittance)));
  }
  return float4(0);
}

namespace eevee {

struct SurfaceHybrid {
  [[compilation_constant]] int decal_response_mask;
  /* Everything is stored inside a two layered target, one for each format. This is to fit
   * resource_table limitation of the number of images we can bind on a single shader. */
  [[image(GBUF_CLOSURE_SLOT, write, UNORM_10_10_10_2)]] image2DArray gbuf_closure_img;
  [[image(GBUF_NORMAL_SLOT, write, UNORM_16_16)]] image2DArray gbuf_normal_img;
  /* Storage for additional infos that are shared across closures. */
  [[image(GBUF_HEADER_SLOT, write, UINT_32)]] uimage2DArray gbuf_header_img;

  void write_closure_data(int2 texel, int layer, float4 data)
  {
    /* NOTE: The image view start at layer GBUF_CLOSURE_FB_LAYER_COUNT so all destination layer is
     * `layer - GBUF_CLOSURE_FB_LAYER_COUNT`. */
    imageStoreFast(gbuf_closure_img, int3(texel, layer - GBUF_CLOSURE_FB_LAYER_COUNT), data);
  }

  void write_normal_data(int2 texel, int layer, float2 data)
  {
    /* NOTE: The image view start at layer GBUF_NORMAL_FB_LAYER_COUNT so all destination layer is
     * `layer - GBUF_NORMAL_FB_LAYER_COUNT`. */
    imageStoreFast(gbuf_normal_img, int3(texel, layer - GBUF_NORMAL_FB_LAYER_COUNT), data.xyyy);
  }

  void write_header_data(int2 texel, int layer, uint data)
  {
    /* NOTE: The image view start at layer GBUF_HEADER_FB_LAYER_COUNT so all destination layer is
     * `layer - GBUF_HEADER_FB_LAYER_COUNT`. */
    imageStoreFast(gbuf_header_img, int3(texel, layer - GBUF_HEADER_FB_LAYER_COUNT), uint4(data));
  }
};

struct HybridFragOut {
  /* Direct output. (Emissive, Holdout) */
  [[frag_color(0)]] float4 radiance;

  [[frag_color(1), raster_order_group(DEFERRED_GBUFFER_ROG_ID)]] uint gbuf_header;
  [[frag_color(2)]] float2 gbuf_normal;
  [[frag_color(3)]] float4 gbuf_closure1;
  [[frag_color(4)]] float4 gbuf_closure2;
};

void surf_hybrid_impl([[resource_table]] KernelGlobals &kg,
                      [[resource_table]] PipelineConstants &pipe,
                      [[resource_table]] SurfaceHybrid &srt,
                      [[resource_table]] gbuffer::PackParameters &gbuf_params,
                      [[resource_table]] LightEvalIterator &lights,
                      [[resource_table]] LightprobeRenderData &lightprobes,
                      [[resource_table]] LightprobePlaneRenderData &lightprobe_planes,
                      [[resource_table]] CryptomatteOutput &cryptomatte,
                      [[resource_table]] RenderPassOutput &render_passes,
                      [[resource_table]] const draw::View &views,
                      [[resource_table]] const draw::Infos &infos,
                      [[resource_table]] const Uniform &uni,
                      [[resource_table]] const Sampling &sampling,
                      [[resource_table]] const UtilityTexture &util_tx,
                      const VertOutCommon &interp,
                      const float4 frag_co,
                      HybridFragOut &frag_out,
                      float &out_depth,
                      ShadingData &sd)
{
  material_shadow_receiver_bounds(kg, frag_co.xy);
  draw::ID id{interp.resource_id_raw};
  const uint resource_id = id.resource_id<1>();

  float noise = util_tx.fetch(frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));

#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH)
  float depth_offset = nodetree_depth_offset(kg, sd);
  if (!material_depth_offset_fragment_matches_prepass(kg, sd, depth_offset)) {
    gpu_discard_fragment();
    return;
  }
#endif

  bool use_surface_depth = false;
  float surface_depth = 0.0f;
#ifdef MAT_DEPTH_OFFSET_NO_LIGHTING
  use_surface_depth = !material_depth_offset_is_zero(kg, sd, depth_offset);
  surface_depth = use_surface_depth ? reverse_z::read(frag_co.z) : 0.0f;
#endif

#ifdef MAT_GBUFFER_OUTPUT
  if (!material_gbuffer_prepare(kg, sd, out_depth)) {
    gpu_discard_fragment();
    return;
  }
#endif

#if defined(MAT_DEPTH_OFFSET) && !defined(MAT_GBUFFER_DEPTH)
  if (!material_depth_offset_is_zero(kg, sd, depth_offset)) {
    float3 depth_offset_P = material_depth_offset_apply_nodetree_position(kg, sd, depth_offset);
#  ifndef MAT_DEPTH_OFFSET_NO_LIGHTING
    sd.forward_lighting_P = depth_offset_P;
#  endif
  }
  material_depth_offset_write(kg, sd, depth_offset, out_depth);
#endif

  sd.thickness = Thickness::from(nodetree_thickness(kg, sd),
                                 ThicknessMode(kg.nt.node_tree.thickness_mode));

#if !defined(MAT_GBUFFER_COLOR) && !defined(MAT_GBUFFER_NORMAL)
  fragment_displacement(kg, sd);
#endif

  nodetree_surface(kg, sd, closure_rand);

#ifdef MAT_OUTLINE_SHELL
  if (hashed_transparency::should_discard(average(sd.transmittance),
                                          uni.pipeline_buf.alpha_hash_scale,
                                          sampling.rng_1D_get(SAMPLING_TRANSPARENCY),
                                          sd.P))
  {
    gpu_discard_fragment();
    return;
  }
#endif

  sd.holdout = saturate(sd.holdout);

  /** Transparency weight is already applied through dithering, remove it from other closures. */
  float alpha = 1.0f - average(sd.transmittance);
  float alpha_rcp = safe_rcp(alpha);

  ObjectInfos object_infos = kg.object_infos_get(sd);

  /* Object holdout. */
  eObjectInfoFlag ob_flag = object_infos.flag;
  if (flag_test(ob_flag, OBJECT_HOLDOUT)) {
    /* alpha is set from rejected pixels / dithering. */
    sd.holdout = 1.0f;

    /* Set alpha to 0.0 so that lighting is not computed. */
    alpha_rcp = 0.0f;
  }

  sd.emission *= alpha_rcp;

  int2 out_texel = int2(frag_co.xy);

  bool use_light_linking = receiver_light_set_get(object_infos) != 0 ||
                           world_environment_disabled_get(object_infos);
  bool use_terminator_offset = object_infos.shadow_terminator_normal_offset > 0.0;

  /* ----- Render Passes output ----- */

  /* Some render pass can be written during the gbuffer pass. Light passes are written later. */
#ifndef MAT_GBUFFER_WORLD_SURFACE
  cryptomatte.store(out_texel, kg.nt.node_tree.crypto_hash, resource_id);
#endif
#ifdef MAT_GBUFFER_COLOR
  /* Overwrite emission from any earlier layer at the pixels won by Final Color. */
  render_passes.store_color(out_texel, uni.uniform_buf.render_pass.emission_id, float4(0.0f));
#else
  render_passes.store_color(
      out_texel, uni.uniform_buf.render_pass.emission_id, float4(sd.emission, 1.0f));
#endif

  bool has_light_passes = false;
  if (pipe.use_lighting_nodes) [[static_branch]] {
    float light_sample_rcp = safe_rcp(float(sd.light_accum.light_accumulation_count));
    sd.light_accum.diffuse_color *= light_sample_rcp;
    sd.light_accum.diffuse_light *= alpha_rcp;
    sd.light_accum.glossy_color *= light_sample_rcp;
    sd.light_accum.glossy_light *= alpha_rcp;
    sd.light_accum.transmission_color *= light_sample_rcp;
    sd.light_accum.transmission_light *= alpha_rcp;

    /* The deferred combine pass normally adds the stored light passes back to Combined.
     * PT skips that pass for camera rays and reads this output directly. Keep writing the
     * requested passes, but carry each light contribution exactly once in the camera result.
     * The actual emission pass was stored above, before any custom lighting was added. */
    constexpr uint pt_cam_mask = DRAW_CONTEXT_PATH_TRACING | DRAW_CONTEXT_RENDER_TEXTURE_CAPTURE |
                                 DRAW_CONTEXT_SPHERE_PROBE_CAPTURE |
                                 DRAW_CONTEXT_PLANAR_PROBE_CAPTURE;
    const bool pt_combined = ((uni.pipeline_buf.draw_context & pt_cam_mask) ==
                              DRAW_CONTEXT_PATH_TRACING) &&
                             (uni.pipeline_buf.ray_type == RAY_TYPE_CAMERA);
    const bool store_diffuse = uni.uniform_buf.render_pass.diffuse_light_id >= 0 &&
                               uni.uniform_buf.render_pass.diffuse_color_id >= 0;
    if (store_diffuse) {
      has_light_passes = true;
      render_passes.store_color(out_texel,
                                uni.uniform_buf.render_pass.diffuse_light_id,
                                float4(sd.light_accum.diffuse_light, 1.0f));
      render_passes.store_color(out_texel,
                                uni.uniform_buf.render_pass.diffuse_color_id,
                                float4(sd.light_accum.diffuse_color, 1.0f));
    }
    if (!store_diffuse || pt_combined) {
      sd.emission += sd.light_accum.diffuse_light;
    }

    const bool store_specular = uni.uniform_buf.render_pass.specular_light_id >= 0 &&
                                uni.uniform_buf.render_pass.specular_color_id >= 0;
    if (store_specular) {
      has_light_passes = true;
      render_passes.store_color(
          out_texel,
          uni.uniform_buf.render_pass.specular_light_id,
          float4(sd.light_accum.glossy_light + sd.light_accum.transmission_light, 1.0f));
      /* TODO(fclem): Adding color passes together is wrong. Split the passes. */
      render_passes.store_color(
          out_texel,
          uni.uniform_buf.render_pass.specular_color_id,
          float4(sd.light_accum.glossy_color + sd.light_accum.transmission_color, 1.0f));
    }
    if (!store_specular || pt_combined) {
      sd.emission += sd.light_accum.glossy_light;
      sd.emission += sd.light_accum.transmission_light;
    }

#if 0 /* TODO Transmission pass */
    if (uni.uniform_buf.render_pass.transmission_light_id >= 0 &&
        uni.uniform_buf.render_pass.transmission_color_id >= 0)
    {
      render_passes.store_color(out_texel,
                                uni.uniform_buf.render_pass.transmission_light_id,
                                float4(sd.light_accum.transmission_light, 1.0f));
      render_passes.store_color(out_texel,
                                uni.uniform_buf.render_pass.transmission_color_id,
                                float4(sd.light_accum.transmission_color, 1.0f));
    }
    else {
      sd.emission += sd.light_accum.transmission_light;
    }
#endif
  }

  /* ----- GBuffer output ----- */

  gbuffer::InputClosures gbuf_data;
  /* Make sure we do not read uninitialized data (see #159161). */
  if (pipe.closure_bin_count == 0) [[static_branch]] {
    gbuf_data.closure[0] = ClosureUndetermined{};
  }
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (pipe.closure_bin_count > i) [[static_branch]] {
      gbuf_data.closure[i] = sd.closure_get_resolved(kg.pipe, i, alpha_rcp);
    }
  }
  const bool allow_final_color_decal = ((srt.decal_response_mask & 32) != 0) &&
                                       !flag_test(ob_flag, OBJECT_HIDE_DECALS) &&
                                       sd.holdout == 0.0f;
  bool use_object_id = pipe.use_sss || use_light_linking || use_terminator_offset ||
                       pt_component_view(uni.pipeline_buf.draw_context);
  if (srt.decal_response_mask != 0) [[static_branch]] {
    use_object_id = use_object_id || allow_final_color_decal;
  }
#ifdef MAT_PRINCIPLED_NPR_V2
  use_object_id = true;
#endif
#ifdef MAT_GBUFFER_WORLD_SURFACE
  use_object_id = false;
#endif

  float3 gbuffer_dither = sampling.rng_3D_get(SAMPLING_GBUFFER_U);
  gbuffer::Packed gbuf = gbuffer::pack(gbuf_params,
                                       gbuf_data,
                                       sd.Ng,
                                       sd.N,
                                       sd.thickness,
                                       use_object_id,
                                       use_surface_depth,
                                       surface_depth);

#ifdef MAT_PRINCIPLED_NPR_V2
  /* Keep HDR compensation for every selected candidate, including ordinary BSDFs sharing a
   * reservoir with NPR. The compact UNORM closure color cannot hold this compensation. */
  gbuffer::Header npr_header = gbuffer::Header::from_data(gbuf.header);
  npr_header.npr_payload_set(true);
#  ifdef MAT_NPR_SURFACE_DIFFUSION
  npr_header.surface_diffusion_set(true);
#  endif
  float3 npr_indirect_weights = float3(1.0f);
  float3 npr_shadow_strengths = float3(1.0f);
  float3 npr_direct_gains = float3(1.0f);
  for (uint i = 0u; i < 3u; i++) [[unroll]] {
    if (pipe.closure_bin_count > i) [[static_branch]] {
      ClosureUndetermined cl = gbuf_data.closure[i];
#  ifdef MAT_NPR_SURFACE_DIFFUSION
      srt.write_header_data(
          out_texel, GBUF_DIFFUSION_RADIUS_LAYER + int(i), rgb9e5_encode(cl.npr.diffusion.xyz));
      srt.write_header_data(
          out_texel, GBUF_DIFFUSION_STRENGTH_LAYER + int(i), floatBitsToUint(cl.npr.diffusion.w));
#  endif
      npr_indirect_weights[i] = cl.npr.indirect_weight;
      npr_shadow_strengths[i] = cl.npr.light_policy.strength;
      npr_direct_gains[i] = cl.npr.light_policy.direct_gain;
      srt.write_header_data(
          out_texel, GBUF_NPR_LIGHT_POLICY_LAYER + int(i), cl.npr.light_policy.code);
      npr_header.npr_direct_set(i, cl.npr.enabled && !gbuffer::closure_is_empty(cl));
      srt.write_header_data(out_texel, GBUF_NPR_COLOR_LAYER + int(i), rgb9e5_encode(cl.color));
      srt.write_header_data(
          out_texel, GBUF_NPR_MULTIPLIER_LAYER + int(i), rgb9e5_encode(cl.npr.multiplier));
      srt.write_header_data(
          out_texel, GBUF_NPR_ADDITIVE_LAYER + int(i), rgb9e5_encode(cl.npr.additive));
    }
  }
  srt.write_header_data(out_texel, GBUF_NPR_RIM_LAYER, rgb9e5_encode(sd.npr_rim * alpha_rcp));
  srt.write_header_data(
      out_texel, GBUF_NPR_INDIRECT_WEIGHT_LAYER, rgb9e5_encode(npr_indirect_weights));
  srt.write_header_data(
      out_texel, GBUF_NPR_SHADOW_STRENGTH_LAYER, rgb9e5_encode(npr_shadow_strengths));
  srt.write_header_data(out_texel, GBUF_NPR_DIRECT_GAIN_LAYER, rgb9e5_encode(npr_direct_gains));
  gbuf.header = npr_header.raw();
#else
  /* Preserve sub-UNORM closure weights for the camera's NPR Input. Probe and capture
   * targets use their own header layout. */
  if (pt_component_view(uni.pipeline_buf.draw_context)) {
    for (uint i = 0u; i < 3u; i++) [[unroll]] {
      if (pipe.closure_bin_count > i) [[static_branch]] {
        srt.write_header_data(
            out_texel, GBUF_NPR_COLOR_LAYER + int(i), rgb9e5_encode(gbuf_data.closure[i].color));
      }
    }
  }
#endif

  if (has_light_passes) {
    gbuffer::Header header = gbuffer::Header::from_data(gbuf.header);
    header.mark_hybrid_light_passes();
    gbuf.header = header.raw();
  }

  /* Output header and first closure using frame-buffer attachment. */
  frag_out.gbuf_header = gbuf.header;
  frag_out.gbuf_closure1 = gbuffer::closure_data_layer_dither_round_to_nearest(
      gbuf.closure[0], frag_co.xy, 0u, gbuffer_dither);
  frag_out.gbuf_closure2 = gbuffer::closure_data_layer_dither_round_to_nearest(
      gbuf.closure[1], frag_co.xy, 1u, gbuffer_dither);
  frag_out.gbuf_normal = gbuf.normal[0];

  /* Output remaining closures using image store. */
  if (gbuf_params.gbuffer_layer_max >= 2) [[static_branch]] {
    if (!gbuf_params.gbuffer_simple_layout) [[static_branch]] {
      if (flag_test(gbuf.used_layers, CLOSURE_DATA_2)) {
        srt.write_closure_data(out_texel,
                               2,
                               gbuffer::closure_data_layer_dither_flush_to_zero(
                                   gbuf.closure[2], frag_co.xy, 2u, gbuffer_dither));
      }
      if (flag_test(gbuf.used_layers, CLOSURE_DATA_3)) {
        srt.write_closure_data(out_texel,
                               3,
                               gbuffer::closure_data_layer_dither_flush_to_zero(
                                   gbuf.closure[3], frag_co.xy, 3u, gbuffer_dither));
      }
    }
    if (flag_test(gbuf.used_layers, NORMAL_DATA_1)) {
      srt.write_normal_data(out_texel, 1, gbuf.normal[1]);
    }
  }
  if (gbuf_params.gbuffer_layer_max >= 3) [[static_branch]] {
    if (flag_test(gbuf.used_layers, CLOSURE_DATA_4)) {
      srt.write_closure_data(out_texel,
                             4,
                             gbuffer::closure_data_layer_dither_flush_to_zero(
                                 gbuf.closure[4], frag_co.xy, 4u, gbuffer_dither));
    }
    if (flag_test(gbuf.used_layers, CLOSURE_DATA_5)) {
      srt.write_closure_data(out_texel,
                             5,
                             gbuffer::closure_data_layer_dither_flush_to_zero(
                                 gbuf.closure[5], frag_co.xy, 5u, gbuffer_dither));
    }
    if (flag_test(gbuf.used_layers, NORMAL_DATA_2)) {
      srt.write_normal_data(out_texel, 2, gbuf.normal[2]);
    }
  }

  if (pipe.use_additional_data) [[static_branch]] {
    if (flag_test(gbuf.used_layers, ADDITIONAL_DATA)) {
      srt.write_normal_data(
          out_texel, uni.pipeline_buf.gbuffer_additional_data_layer_id, gbuf.additional_info);
    }
  }

  if (flag_test(gbuf.used_layers, OBJECT_ID)) {
    uint id_word = resource_id;
    if (srt.decal_response_mask != 0) [[static_branch]] {
      if (allow_final_color_decal) {
        id_word |= GBUF_OBJECT_ID_FINAL_COLOR_DECAL_BIT;
      }
    }
    srt.write_header_data(out_texel, 1, id_word);
  }

  /* ----- Radiance output ----- */

  /* Only output emission during the gbuffer pass. */
  frag_out.radiance = float4(sd.emission, 0.0f);
  frag_out.radiance.rgb *= 1.0f - sd.holdout;
  frag_out.radiance.a = sd.holdout;
#ifdef MAT_OUTLINE_SHELL_AOV
  /* Shader to RGB in an AOV selects Hybrid even when the shell color is unlit. */
  nodetree_outline_shell_aov(kg, sd, closure_rand);
#endif

  return;
}

/* NOTE: This removes the possibility of using gl_FragDepth. Depth Offset materials use the
 * sibling entry-point below so they can keep late depth tests and write gl_FragDepth. */
[[fragment]] [[early_fragment_tests]]
void surf_hybrid([[resource_table]] KernelGlobals &kg,
                 [[resource_table]] PipelineConstants &pipe,
                 [[resource_table]] SurfaceHybrid &srt,
                 [[resource_table]] gbuffer::PackParameters &gbuf_params,
                 [[resource_table]] LightEvalIterator &lights,
                 [[resource_table]] LightprobeRenderData &lightprobes,
                 [[resource_table]] LightprobePlaneRenderData &lightprobe_planes,
                 [[resource_table]] CryptomatteOutput &cryptomatte,
                 [[resource_table]] RenderPassOutput &render_passes,
                 [[resource_table]] const draw::View &views,
                 [[resource_table]] const draw::Infos &infos,
                 [[resource_table]] const Uniform &uni,
                 [[resource_table]] const Sampling &sampling,
                 [[resource_table]] const UtilityTexture &util_tx,
                 [[in]] const VertOutCommon &interp,
                 [[in]] [[condition(is_curves)]] const VertOutCurves &curves_interp,
                 [[in]] [[condition(is_pointcloud)]] const VertOutPointcloud &ptcloud_interp,
                 [[frag_coord]] const float4 frag_co,
                 [[out]] HybridFragOut &frag_out,
                 [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
                 [[front_facing]] const bool front_face)
{
  float out_depth = frag_co.z;
  material_surface_cull_discard(front_face);
  const ViewMatrices view = views.get(0);
  float3 barycentric_co = float3(0.0f);
  if (pipe.use_barycentric) [[static_branch]] {
    barycentric_co = bary_co;
  }

  ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
  sd.forward_lighting_P = sd.P;
  if (pipe.is_mesh) [[static_branch]] {
    init_globals_mesh(interp, sd, barycentric_co);
  }
  else if (pipe.is_curves) [[static_branch]] {
    init_globals_curves(interp, curves_interp, sd, view);
  }
  else if (pipe.is_pointcloud) [[static_branch]] {
    init_globals_pointcloud(ptcloud_interp, sd);
  }

  surf_hybrid_impl(kg,
                   pipe,
                   srt,
                   gbuf_params,
                   lights,
                   lightprobes,
                   lightprobe_planes,
                   cryptomatte,
                   render_passes,
                   views,
                   infos,
                   uni,
                   sampling,
                   util_tx,
                   interp,
                   frag_co,
                   frag_out,
                   out_depth,
                   sd);
}

[[fragment]]
void surf_hybrid_depth_offset(
    [[resource_table]] KernelGlobals &kg,
    [[resource_table]] PipelineConstants &pipe,
    [[resource_table]] SurfaceHybrid &srt,
    [[resource_table]] gbuffer::PackParameters &gbuf_params,
    [[resource_table]] LightEvalIterator &lights,
    [[resource_table]] LightprobeRenderData &lightprobes,
    [[resource_table]] LightprobePlaneRenderData &lightprobe_planes,
    [[resource_table]] CryptomatteOutput &cryptomatte,
    [[resource_table]] RenderPassOutput &render_passes,
    [[resource_table]] const draw::View &views,
    [[resource_table]] const draw::Infos &infos,
    [[resource_table]] const Uniform &uni,
    [[resource_table]] const Sampling &sampling,
    [[resource_table]] const UtilityTexture &util_tx,
    [[in]] const VertOutCommon &interp,
    [[in]] [[condition(is_curves)]] const VertOutCurves &curves_interp,
    [[in]] [[condition(is_pointcloud)]] const VertOutPointcloud &ptcloud_interp,
    [[frag_coord]] const float4 frag_co,
    [[out]] HybridFragOut &frag_out,
    [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
    [[front_facing]] const bool front_face,
    [[frag_depth(any)]] float &out_depth)
{
  out_depth = frag_co.z;
  material_surface_cull_discard(front_face);
  const ViewMatrices view = views.get(0);
  float3 barycentric_co = float3(0.0f);
  if (pipe.use_barycentric) [[static_branch]] {
    barycentric_co = bary_co;
  }

  ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
  sd.forward_lighting_P = sd.P;
  if (pipe.is_mesh) [[static_branch]] {
    init_globals_mesh(interp, sd, barycentric_co);
  }
  else if (pipe.is_curves) [[static_branch]] {
    init_globals_curves(interp, curves_interp, sd, view);
  }
  else if (pipe.is_pointcloud) [[static_branch]] {
    init_globals_pointcloud(ptcloud_interp, sd);
  }

  surf_hybrid_impl(kg,
                   pipe,
                   srt,
                   gbuf_params,
                   lights,
                   lightprobes,
                   lightprobe_planes,
                   cryptomatte,
                   render_passes,
                   views,
                   infos,
                   uni,
                   sampling,
                   util_tx,
                   interp,
                   frag_co,
                   frag_out,
                   out_depth,
                   sd);
}

}  // namespace eevee
