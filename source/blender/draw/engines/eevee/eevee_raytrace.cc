/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * The ray-tracing module class handles ray generation, scheduling, tracing and denoising.
 */

#include "GPU_debug.hh"
#include "CLG_log.h"
#include <cstdlib>

#include "eevee_instance.hh"
#include "eevee_sequence_render.hh"

#include "eevee_raytrace.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name Raytracing
 *
 * \{ */

/**
 * From Fabian Giesen's article:
 * https://fgiesen.wordpress.com/2009/12/13/decoding-morton-codes/
 */
static uint compact_bits(uint x)
{
  x &= 0x55555555;
  x = (x ^ (x >> 1)) & 0x33333333;
  x = (x ^ (x >> 2)) & 0x0f0f0f0f;
  x = (x ^ (x >> 4)) & 0x00ff00ff;
  x = (x ^ (x >> 8)) & 0x0000ffff;
  return x;
}

static uint2 morton2d_to_coordinate(uint code)
{
  return uint2(compact_bits(code >> 0), compact_bits(code >> 1));
}

/* Return a collision-free tile permutation for 2x2 and 4x4 downscaled tracing,
 * falling back to Morton hash order for larger tile sizes. */
static uint2 random_in_tile(uint sample_id, uint tile_size, bool ordered_perm)
{
  if (tile_size <= 1) {
    return uint2(0);
  }
  if (ordered_perm && tile_size == 2) {
    static constexpr uint2 perm2[4] = {
        {0u, 0u},
        {1u, 1u},
        {1u, 0u},
        {0u, 1u},
    };
    return perm2[sample_id & 3u];
  }
  if (ordered_perm && tile_size == 4) {
    /* Ordered 4x4 Bayer permutation covers all 16 subpixels with zero collisions. */
    static constexpr uint2 perm4[16] = {
        {0u, 0u}, {2u, 2u}, {2u, 0u}, {0u, 2u},
        {1u, 1u}, {3u, 3u}, {3u, 1u}, {1u, 3u},
        {1u, 0u}, {3u, 2u}, {3u, 0u}, {1u, 2u},
        {0u, 1u}, {2u, 3u}, {2u, 1u}, {0u, 3u},
    };
    return perm4[sample_id & 15u];
  }

  uint hash = sample_id;
  hash = hash ^ (hash >> 16);
  hash *= 0x85ebca6b;
  hash = hash ^ (hash >> 13);
  hash *= 0xc2b2ae35;
  hash = hash ^ (hash >> 16);

  return morton2d_to_coordinate(hash % square(tile_size));
}

void RayTraceModule::init()
{
  const SceneEEVEE &sce_eevee = inst_.scene->eevee;

  ray_tracing_options_ = sce_eevee.ray_tracing_options;
  if ((sce_eevee.flag & SCE_EEVEE_FAST_GI_ENABLED) == 0) {
    ray_tracing_options_.trace_max_roughness = 1.0f;
  }
  /* Always initialize thickness, for the ray-cast node. */
  data_.thickness = ray_tracing_options_.screen_trace_thickness;

  tracing_method_ = RaytraceEEVEE_Method(sce_eevee.ray_tracing_method);
  const bool pt = inst_.path_tracing.enabled();
  const bool realtime_shadows = ELEM(tracing_method_,
                                     RAYTRACE_EEVEE_METHOD_SCREEN,
                                     RAYTRACE_EEVEE_METHOD_PROBE) &&
                                (ray_tracing_options_.flag & RAYTRACE_EEVEE_SCREEN_HARDWARE_SHADOWS);
  if (tracing_method_ == RAYTRACE_EEVEE_METHOD_PATH_TRACING && !pt && inst_.is_viewport()) {
    tracing_method_ = RAYTRACE_EEVEE_METHOD_SCREEN;
  }
  hardware_shadows_requested_ = (sce_eevee.flag & SCE_EEVEE_SSR_ENABLED) &&
                                (sce_eevee.flag & SCE_EEVEE_SHADOW_ENABLED) &&
                                (pt || realtime_shadows) &&
                                !inst_.is_baking() && !inst_.is_color_bake;
  hardware_shadow_error_.clear();
  fast_gi_ray_count_ = sce_eevee.fast_gi_ray_count;
  fast_gi_step_count_ = sce_eevee.fast_gi_step_count;
  fast_gi_ao_only_ = (sce_eevee.fast_gi_method == FAST_GI_AO_ONLY);

  use_raytracing_ = (sce_eevee.flag & SCE_EEVEE_SSR_ENABLED) != 0;
  /* TODO: Support raytracing for panoramic camera. */
  if (use_raytracing_ && inst_.camera.is_panoramic()) {
    use_raytracing_ = false;
    inst_.info_append_i18n("Raytracing is not supported with panoramic camera yet");
  }
  hardware_shadow_ready_ = false;
  if (!use_hardware_shadows()) {
    hardware_shadow_visibility_tx_.free();
    hardware_shadow_overlap_tx_.free();
    forward_receiver_peak_ = 0;
  }
  if (!hardware_shadow_overlap_tx_.is_valid()) {
    const float zero = 0.0f;
    hardware_shadow_overlap_tx_.ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ, &zero);
  }
  if (!hardware_shadow_visibility_tx_.is_valid()) {
    const float visibility[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    hardware_shadow_visibility_tx_.ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1,
        GPU_TEXTURE_USAGE_SHADER_READ, visibility);
  }

  float4 data(0.0f);
  radiance_dummy_black_tx_.ensure_2d(
      gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, int2(1), GPU_TEXTURE_USAGE_SHADER_READ, data);
  history_depth_dummy_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_DEPTH_UINT_8,
                                    int2(1),
                                    GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT);
  history_depth_tx_ = history_depth_dummy_tx_;
}

bool RayTraceModule::material_hardware_shadows_supported() const
{
  if (inst_.is_baking() || inst_.is_color_bake) {
    return false;
  }
  if (use_hardware_shadows()) {
    return true;
  }
  return inst_.scene != nullptr &&
         (inst_.path_tracing.enabled() || inst_.path_tracing.pipeline_pending()) &&
         !inst_.camera.is_panoramic() &&
         (inst_.scene->eevee.flag & SCE_EEVEE_SHADOW_ENABLED) != 0 &&
         GPU_viewport_hardware_raytracing_support();
}

void RayTraceModule::sync()
{
  /* A second sync after shader compilation replaces fallback draws with real materials.
   * Re-evaluate PT visibility demand from the new draws, including on the first F12. */
  if (inst_.path_tracing.enabled() && !inst_.is_baking() && !inst_.is_color_bake) {
    hardware_shadows_requested_ = (inst_.scene->eevee.flag & SCE_EEVEE_SHADOW_ENABLED) != 0;
  }
  hardware_material_passes_.clear();
  forward_receivers_ps_.init();
  forward_receiver_shaders_.clear();
  shell_geometry_ps_.init();
  material_shadow_shaders_.clear();
  hardware_raycast_attribute_names_.clear();
  has_hardware_raycast_ = false;
  has_forward_hardware_shadows_ = false;
  forward_material_replay_ = false;
  Texture &depth_tx = inst_.render_buffers.depth_tx;

  if (!use_raytracing_ || inst_.path_tracing.enabled() || inst_.path_tracing.pipeline_pending()) {
    /* Do not request raytracing shaders if not needed. */
    return;
  }

#define PASS_VARIATION(_pass_name, _index, _suffix) \
  ((_index == 0) ? _pass_name##reflect##_suffix : \
   (_index == 1) ? _pass_name##refract##_suffix : \
                   _pass_name##diffuse##_suffix)

  /* Setup. */
  {
    PassSimple &pass = tile_classify_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(RAY_TILE_CLASSIFY));
    pass.bind_image("tile_raytrace_denoise_img", &tile_raytrace_denoise_tx_);
    pass.bind_image("tile_raytrace_tracing_img", &tile_raytrace_tracing_tx_);
    pass.bind_image("tile_fast_gi_denoise_img", &tile_fast_gi_denoise_tx_);
    pass.bind_image("tile_fast_gi_tracing_img", &tile_fast_gi_tracing_tx_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(&tile_classify_dispatch_size_);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_SHADER_STORAGE);
  }
  {
    PassSimple &pass = tile_compact_ps_;
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_TILE_COMPACT);
    pass.init();
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.specialize_constant(sh, "resolution_scale", &data_.trace_pixel_scale);
    pass.shader_set(sh);
    pass.bind_image("tile_raytrace_denoise_img", &tile_raytrace_denoise_tx_);
    pass.bind_image("tile_raytrace_tracing_img", &tile_raytrace_tracing_tx_);
    pass.bind_ssbo("raytrace_tracing_dispatch_buf", &raytrace_tracing_dispatch_buf_);
    pass.bind_ssbo("raytrace_denoise_dispatch_buf", &raytrace_denoise_dispatch_buf_);
    pass.bind_ssbo("raytrace_tracing_tiles_buf", &raytrace_tracing_tiles_buf_);
    pass.bind_ssbo("raytrace_denoise_tiles_buf", &raytrace_denoise_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.dispatch(&tile_compact_dispatch_size_);
    pass.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  {
    PassSimple &pass = generate_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_GENERATE);
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.shader_set(sh);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_image("out_ray_data_img", &ray_data_tx_);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_tracing_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(raytrace_tracing_dispatch_buf_);
    pass.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_TEXTURE_FETCH |
                 GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  /* Tracing. */
  {
    PassSimple &pass = trace_planar_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_TRACE_PLANAR);
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.shader_set(sh);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_tracing_tiles_buf_);
    pass.bind_image("ray_data_img", &ray_data_tx_);
    pass.bind_image("ray_time_img", &ray_time_tx_);
    pass.bind_image("ray_radiance_img", &ray_radiance_tx_);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.planar_probes);
    pass.bind_resources(inst_.volume_probes);
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_resources(inst_.gbuffer);
    /* TODO(@fclem): Use another dispatch with only tiles that touches planar captures. */
    pass.dispatch(raytrace_tracing_dispatch_buf_);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  {
    PassSimple &pass = trace_screen_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_TRACE_SCREEN);
    pass.specialize_constant(
        sh, "trace_refraction", reinterpret_cast<bool *>(&data_.trace_refraction));
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.shader_set(sh);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_tracing_tiles_buf_);
    pass.bind_image("ray_data_img", &ray_data_tx_);
    pass.bind_image("ray_time_img", &ray_time_tx_);
    pass.bind_texture("radiance_front_tx", &screen_radiance_front_tx_);
    pass.bind_texture("radiance_back_tx", &screen_radiance_back_tx_);
    pass.bind_texture("hiz_front_tx", &inst_.hiz_buffer.front.ref_tx_);
    pass.bind_texture("hiz_back_tx", &inst_.hiz_buffer.back.ref_tx_);
    /* Still bind front to hiz_tx for validation layers. */
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_image("ray_radiance_img", &ray_radiance_tx_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.volume_probes);
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(raytrace_tracing_dispatch_buf_);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  {
    PassSimple &pass = trace_fallback_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_TRACE_FALLBACK);
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.shader_set(sh);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_tracing_tiles_buf_);
    pass.bind_image("ray_data_img", &ray_data_tx_);
    pass.bind_image("ray_time_img", &ray_time_tx_);
    pass.bind_image("ray_radiance_img", &ray_radiance_tx_);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.volume_probes);
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(raytrace_tracing_dispatch_buf_);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  /* Denoise. */
  {
    PassSimple &pass = denoise_spatial_ps_;
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_DENOISE_SPATIAL);
    pass.init();
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.specialize_constant(sh, "raytrace_resolution_scale", &data_.trace_pixel_scale);
    pass.specialize_constant(sh, "skip_denoise", reinterpret_cast<bool *>(&data_.skip_denoise));
    pass.shader_set(sh);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_denoise_tiles_buf_);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_image("ray_data_img", &ray_data_tx_);
    pass.bind_image("ray_time_img", &ray_time_tx_);
    pass.bind_image("ray_radiance_img", &ray_radiance_tx_);
    pass.bind_image("out_radiance_img", &denoised_spatial_tx_);
    pass.bind_image("out_variance_img", &hit_variance_tx_);
    pass.bind_image("out_hit_depth_img", &hit_depth_tx_);
    pass.bind_image("tile_mask_img", &tile_raytrace_denoise_tx_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(raytrace_denoise_dispatch_buf_);
    /* Can either be loaded by next denoise pass as image or by combined pass as texture if this is
     * the lass stage. */
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple &pass = denoise_temporal_ps_;
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_DENOISE_TEMPORAL);
    pass.init();
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.specialize_constant(sh, "use_npr_history", &use_npr_history_);
    pass.specialize_constant(sh, "use_sequence_reproj", &use_sequence_reproj_);
    pass.shader_set(sh);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.velocity);
    pass.bind_texture("radiance_history_tx", &radiance_history_tx_);
    pass.bind_texture("variance_history_tx", &variance_history_tx_);
    pass.bind_texture("signature_history_tx", &signature_history_tx_);
    pass.bind_texture("tilemask_history_tx", &tilemask_history_tx_);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_texture("vector_tx", &inst_.render_buffers.vector_tx);
    pass.bind_texture("history_depth_tx", &history_depth_tx_);
    pass.bind_image("hit_depth_img", &hit_depth_tx_);
    pass.bind_image("in_radiance_img", &denoised_spatial_tx_);
    pass.bind_image("out_radiance_img", &denoised_temporal_tx_);
    pass.bind_image("in_variance_img", &hit_variance_tx_);
    pass.bind_image("out_variance_img", &denoise_variance_tx_);
    pass.bind_image("out_signature_img", &denoised_signature_tx_);
    pass.bind_image("tile_mask_img", &tile_raytrace_denoise_tx_);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_denoise_tiles_buf_);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(raytrace_denoise_dispatch_buf_);
    /* Can either be loaded by next denoise pass as image or by combined pass as texture if this is
     * the lass stage. */
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple &pass = denoise_bilateral_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_DENOISE_BILATERAL);
    pass.specialize_constant(sh, "closure_index", &data_.closure_index);
    pass.shader_set(sh);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_image("in_radiance_img", &denoised_temporal_tx_);
    pass.bind_image("out_radiance_img", &denoised_bilateral_tx_);
    pass.bind_image("in_variance_img", &denoise_variance_tx_);
    pass.bind_image("tile_mask_img", &tile_raytrace_denoise_tx_);
    pass.bind_ssbo("tiles_coord_buf", &raytrace_denoise_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(raytrace_denoise_dispatch_buf_);
    /* Can either be loaded and written by horizon scan as image or by combined pass as texture. */
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple &pass = fast_gi_schedule_ps_;
    /* Reuse tile compaction shader but feed it with horizon scan specific buffers. */
    gpu::Shader *sh = inst_.shaders.static_shader_get(RAY_TILE_COMPACT);
    pass.init();
    pass.specialize_constant(sh, "closure_index", 0);
    pass.specialize_constant(sh, "resolution_scale", &data_.fast_gi_resolution_scale);
    pass.shader_set(sh);
    pass.bind_image("tile_raytrace_denoise_img", &tile_fast_gi_denoise_tx_);
    pass.bind_image("tile_raytrace_tracing_img", &tile_fast_gi_tracing_tx_);
    pass.bind_ssbo("raytrace_tracing_dispatch_buf", &fast_gi_tracing_dispatch_buf_);
    pass.bind_ssbo("raytrace_denoise_dispatch_buf", &fast_gi_denoise_dispatch_buf_);
    pass.bind_ssbo("raytrace_tracing_tiles_buf", &fast_gi_tracing_tiles_buf_);
    pass.bind_ssbo("raytrace_denoise_tiles_buf", &fast_gi_denoise_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.dispatch(&fast_gi_schedule_dispatch_size_);
    pass.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  {
    PassSimple &pass = fast_gi_setup_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(FAST_GI_SETUP));
    pass.bind_resources(inst_.uniform_data);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_texture(
        "in_radiance_tx", &screen_radiance_front_tx_, GPUSamplerState::default_sampler());
    pass.bind_image("out_radiance_mip0", &downsampled_in_radiance_tx_ptr_[0]);
    pass.bind_image("out_radiance_mip1", &downsampled_in_radiance_tx_ptr_[1]);
    pass.bind_image("out_radiance_mip2", &downsampled_in_radiance_tx_ptr_[2]);
    pass.bind_image("out_radiance_mip3", &downsampled_in_radiance_tx_ptr_[3]);
    pass.bind_image("out_normal_mip0", &downsampled_in_normal_tx_ptr_[0]);
    pass.bind_image("out_normal_mip1", &downsampled_in_normal_tx_ptr_[1]);
    pass.bind_image("out_normal_mip2", &downsampled_in_normal_tx_ptr_[2]);
    pass.bind_image("out_normal_mip3", &downsampled_in_normal_tx_ptr_[3]);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(&fast_gi_tracing_dispatch_size_);
    /* Result loaded by the next stage using samplers. */
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    const GPUSamplerState mipmap_linear = {GPU_SAMPLER_FILTERING_MIPMAP |
                                           GPU_SAMPLER_FILTERING_LINEAR};
    PassSimple &pass = fast_gi_scan_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(FAST_GI_SCAN);
    pass.specialize_constant(sh, "slice_count", fast_gi_ray_count_);
    pass.specialize_constant(sh, "step_count", fast_gi_step_count_);
    pass.specialize_constant(sh, "ao_only", fast_gi_ao_only_);
    pass.shader_set(sh);
    pass.bind_texture("screen_radiance_tx", &downsampled_in_radiance_tx_, mipmap_linear);
    pass.bind_texture("screen_normal_tx", &downsampled_in_normal_tx_, mipmap_linear);
    pass.bind_image("sh_0_img", &fast_gi_radiance_tx_[0]);
    pass.bind_image("sh_1_img", &fast_gi_radiance_tx_[1]);
    pass.bind_image("sh_2_img", &fast_gi_radiance_tx_[2]);
    pass.bind_image("sh_3_img", &fast_gi_radiance_tx_[3]);
    pass.bind_ssbo("tiles_coord_buf", &fast_gi_tracing_tiles_buf_);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.dispatch(fast_gi_tracing_dispatch_buf_);
    /* Result loaded by the next stage using samplers. */
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple &pass = fast_gi_denoise_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(FAST_GI_DENOISE);
    pass.shader_set(sh);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_texture("fast_gi_radiance_0_tx", &fast_gi_radiance_tx_[0]);
    pass.bind_texture("fast_gi_radiance_1_tx", &fast_gi_radiance_tx_[1]);
    pass.bind_texture("fast_gi_radiance_2_tx", &fast_gi_radiance_tx_[2]);
    pass.bind_texture("fast_gi_radiance_3_tx", &fast_gi_radiance_tx_[3]);
    pass.bind_texture("screen_normal_tx", &downsampled_in_normal_tx_);
    pass.bind_image("sh_0_img", &fast_gi_radiance_denoised_tx_[0]);
    pass.bind_image("sh_1_img", &fast_gi_radiance_denoised_tx_[1]);
    pass.bind_image("sh_2_img", &fast_gi_radiance_denoised_tx_[2]);
    pass.bind_image("sh_3_img", &fast_gi_radiance_denoised_tx_[3]);
    pass.bind_ssbo("tiles_coord_buf", &fast_gi_tracing_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.dispatch(fast_gi_tracing_dispatch_buf_);
    /* Result loaded by the next stage using samplers. */
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    const GPUSamplerState nearest_filter = GPUSamplerState::default_sampler();
    PassSimple &pass = fast_gi_temporal_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(FAST_GI_TEMPORAL);
    pass.shader_set(sh);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_texture("fast_gi_radiance_0_tx", &fast_gi_radiance_denoised_tx_[0]);
    pass.bind_texture("fast_gi_radiance_1_tx", &fast_gi_radiance_denoised_tx_[1]);
    pass.bind_texture("fast_gi_radiance_2_tx", &fast_gi_radiance_denoised_tx_[2]);
    pass.bind_texture("fast_gi_radiance_3_tx", &fast_gi_radiance_denoised_tx_[3]);
    pass.bind_texture("screen_normal_tx", &downsampled_in_normal_tx_);
    pass.bind_image("sh_0_img", &fast_gi_radiance_tx_[0]);
    pass.bind_image("sh_1_img", &fast_gi_radiance_tx_[1]);
    pass.bind_image("sh_2_img", &fast_gi_radiance_tx_[2]);
    pass.bind_image("sh_3_img", &fast_gi_radiance_tx_[3]);
    pass.bind_texture("history_sh_0_tx", &fast_gi_history_bind_tx_[0], nearest_filter);
    pass.bind_texture("history_sh_1_tx", &fast_gi_history_bind_tx_[1], nearest_filter);
    pass.bind_texture("history_sh_2_tx", &fast_gi_history_bind_tx_[2], nearest_filter);
    pass.bind_texture("history_sh_3_tx", &fast_gi_history_bind_tx_[3], nearest_filter);
    pass.bind_texture("vector_tx", &inst_.render_buffers.vector_tx);
    pass.bind_texture("history_depth_tx", &history_depth_tx_);
    pass.bind_ssbo("tiles_coord_buf", &fast_gi_tracing_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.velocity);
    pass.push_constant("prev_to_curr_rot_x", &fast_gi_rot_x_, 1);
    pass.push_constant("prev_to_curr_rot_y", &fast_gi_rot_y_, 1);
    pass.push_constant("prev_to_curr_rot_z", &fast_gi_rot_z_, 1);
    pass.push_constant("history_jitter_delta", &fast_gi_jitter_delta_, 1);
    pass.push_constant("prev_gi_bias", &fast_gi_prev_bias_, 1);
    pass.push_constant("max_blend", &fast_gi_max_blend_, 1);
    pass.push_constant("temporal_flags", &fast_gi_temporal_flags_, 1);
    pass.dispatch(fast_gi_tracing_dispatch_buf_);
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  {
    PassSimple &pass = fast_gi_resolve_ps_;
    pass.init();
    gpu::Shader *sh = inst_.shaders.static_shader_get(FAST_GI_RESOLVE);
    pass.shader_set(sh);
    pass.bind_texture("depth_tx", &depth_tx);
    pass.bind_texture("fast_gi_radiance_0_tx", &fast_gi_radiance_denoised_tx_[0]);
    pass.bind_texture("fast_gi_radiance_1_tx", &fast_gi_radiance_denoised_tx_[1]);
    pass.bind_texture("fast_gi_radiance_2_tx", &fast_gi_radiance_denoised_tx_[2]);
    pass.bind_texture("fast_gi_radiance_3_tx", &fast_gi_radiance_denoised_tx_[3]);
    pass.bind_texture("screen_normal_tx", &downsampled_in_normal_tx_);
    pass.bind_image("closure0_img", &fast_gi_scan_output_tx_[0]);
    pass.bind_image("closure1_img", &fast_gi_scan_output_tx_[1]);
    pass.bind_image("closure2_img", &fast_gi_scan_output_tx_[2]);
    pass.bind_ssbo("tiles_coord_buf", &fast_gi_denoise_tiles_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.gbuffer);
    pass.bind_resources(inst_.volume_probes);
    pass.bind_resources(inst_.sphere_probes);
    pass.dispatch(fast_gi_denoise_dispatch_buf_);
    /* Can either be loaded by another denoising stage or by combined pass as texture. */
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }

  for (int i : IndexRange(3)) {
    const bool use_denoise = (ray_tracing_options_.flag & RAYTRACE_EEVEE_USE_DENOISE);
    const bool use_spatial_denoise = (ray_tracing_options_.denoise_stages &
                                      RAYTRACE_EEVEE_DENOISE_SPATIAL) &&
                                     use_denoise;
    const bool use_temporal_denoise = (ray_tracing_options_.denoise_stages &
                                       RAYTRACE_EEVEE_DENOISE_TEMPORAL) &&
                                      use_spatial_denoise;
    const bool use_bilateral_denoise = (ray_tracing_options_.denoise_stages &
                                        RAYTRACE_EEVEE_DENOISE_BILATERAL) &&
                                       use_temporal_denoise;

    data_.closure_index = i;
    data_.trace_pixel_scale = max_ii(1, power_of_2_max_i(ray_tracing_options_.resolution_scale));
    data_.skip_denoise = !use_spatial_denoise;
    inst_.manager->warm_shader_specialization(tile_classify_ps_);
    inst_.manager->warm_shader_specialization(tile_compact_ps_);
    inst_.manager->warm_shader_specialization(generate_ps_);
    if (tracing_method_ == RAYTRACE_EEVEE_METHOD_SCREEN) {
      if (inst_.planar_probes.enabled()) {
        inst_.manager->warm_shader_specialization(trace_planar_ps_);
      }
      for (int j : IndexRange(2)) {
        data_.trace_refraction = bool(j);
        inst_.manager->warm_shader_specialization(trace_screen_ps_);
      }
    }
    else {
      inst_.manager->warm_shader_specialization(trace_fallback_ps_);
    }
    if (use_spatial_denoise) {
      inst_.manager->warm_shader_specialization(denoise_spatial_ps_);
    }
    if (use_temporal_denoise) {
      use_sequence_reproj_ = false;
      inst_.manager->warm_shader_specialization(denoise_temporal_ps_);
      if (inst_.sequence.screen_sequence_active()) {
        use_sequence_reproj_ = true;
        inst_.manager->warm_shader_specialization(denoise_temporal_ps_);
        use_sequence_reproj_ = false;
      }
    }
    if (use_bilateral_denoise) {
      inst_.manager->warm_shader_specialization(denoise_bilateral_ps_);
    }
    bool use_fast_gi_scan = ray_tracing_options_.trace_max_roughness < 1.0f;
    if (use_fast_gi_scan) {
      inst_.manager->warm_shader_specialization(fast_gi_schedule_ps_);
      inst_.manager->warm_shader_specialization(fast_gi_setup_ps_);
      inst_.manager->warm_shader_specialization(fast_gi_scan_ps_);
      inst_.manager->warm_shader_specialization(fast_gi_denoise_ps_);
      if (inst_.sequence.screen_sequence_active()) {
        inst_.manager->warm_shader_specialization(fast_gi_temporal_ps_);
      }
      inst_.manager->warm_shader_specialization(fast_gi_resolve_ps_);
    }
  }
}

void RayTraceModule::report_hardware_shadow_error(const char *reason)
{
  if (hardware_shadow_error_.empty()) {
    hardware_shadow_error_ = fmt::format("Hardware shadows: {}", reason);
  }
}

void RayTraceModule::resolve_shadow_backend()
{
  hardware_shadow_error_.clear();
  if (!hardware_shadows_requested_) {
    return;
  }

  const char *reason = inst_.pipelines.native_shadow_requirement;
  if (!GPU_viewport_hardware_raytracing_support()) {
    reason = "the active GPU backend does not support Vulkan hardware shadows";
  }
  else if (inst_.camera.is_panoramic()) {
    reason = "panoramic camera projection is unsupported";
  }
  else if (inst_.is_baking() || inst_.is_color_bake) {
    reason = "the scene is baking lighting";
  }
  else if (const Object *caster = inst_.sync.untraced_shadow_caster()) {
    report_hardware_shadow_error(fmt::format("unsupported shadow caster geometry ({})", caster->id.name + 2).c_str());
    return;
  }
  if (reason == nullptr) {
    reason = inst_.lights.hardware_shadow_unsupported_reason();
  }
  if (reason == nullptr) {
    return;
  }

  if (reason == inst_.pipelines.native_shadow_requirement && inst_.pipelines.native_shadow_subject) {
    report_hardware_shadow_error(fmt::format("{} ({})", reason, inst_.pipelines.native_shadow_subject).c_str());
  }
  else {
    report_hardware_shadow_error(reason);
  }
}

void RayTraceModule::debug_pass_sync() {}

void RayTraceModule::debug_draw(View & /*view*/, gpu::FrameBuffer * /*view_fb*/) {}

void RayTraceModule::thickness_parameters_setup(const float4x4 &winmat, const int2 extent)
{
  bool is_persp = winmat[3][3] == 0.0f;

  float left, right, bottom, top, near, far;
  projmat_dimensions(winmat.ptr(), &left, &right, &bottom, &top, &near, &far);

  float avg_pixel_radius_far = length(abs(float2(left - right, bottom - top)) / float2(extent));

  /* Average pixel radius at unit Z plane from the camera. */
  const float avg_pixel_radius_unit = is_persp ? avg_pixel_radius_far / near :
                                                 avg_pixel_radius_far;

  data_.ray_thickness = ScreenThicknessParameters::build(
      winmat, avg_pixel_radius_unit, 3.0f, data_.thickness);

  data_.fast_gi_thickness = ScreenThicknessParameters::build(
      winmat,
      avg_pixel_radius_unit,
      /* Eyeballed for 64 samples and scaled for lower step count. */
      4.0f * sqrtf(64.0f / float(fast_gi_step_count_)),
      inst_.uniform_data.data.ao.thickness_near);
}

RayTraceResult RayTraceModule::render(RayTraceBuffer &rt_buffer,
                                      gpu::Texture *screen_radiance_back_tx,
                                      eClosureBits active_closures,
                                      View &render_view)
{
  using namespace blender::math;
  BLI_assert(use_raytracing_);
  if (rt_buffer.npr_history_reset_generation != npr_history_reset_generation_) {
    for (RayTraceBuffer::DenoiseBuffer &buffer : rt_buffer.closures) {
      if (buffer.signature_history_tx.is_valid()) {
        buffer.signature_history_tx.clear(uint4(0u));
      }
    }
    rt_buffer.npr_history_reset_generation = npr_history_reset_generation_;
  }

  /* On the first sample of a continuous Screen Tracing sequence frame, import Opaque
   * persistent feedback and depth history (closure denoise textures import after acquire_2d). */
  const int2 seq_extent = inst_.render_extent_get();
  if (&rt_buffer == &inst_.main_view.opaque_rt_buffer() &&
      inst_.sequence.screen_cross_frame_sample_active())
  {
    ScreenTracingHistory *pending = inst_.sequence.pending_screen_history();
    if (pending != nullptr && pending->valid && pending->extent == seq_extent) {
      if (pending->radiance_feedback_tx && pending->radiance_feedback_tx->is_valid()) {
        draw::Texture::swap(rt_buffer.radiance_feedback_tx, *pending->radiance_feedback_tx);
        rt_buffer.history_persmat = pending->feedback_persmat;
      }
      if (pending->prev_depth_tx && pending->prev_depth_tx->is_valid()) {
        draw::Texture::swap(rt_buffer.prev_depth_tx, *pending->prev_depth_tx);
      }
      if (pending->fast_gi_valid && pending->fast_gi_extent.x > 0 &&
          pending->fast_gi_extent.y > 0)
      {
        bool all_valid = true;
        for (int i = 0; i < 4; i++) {
          all_valid &= (pending->fast_gi_history_tx[i] &&
                        pending->fast_gi_history_tx[i]->is_valid());
        }
        if (all_valid) {
          for (int i = 0; i < 4; i++) {
            draw::Texture::swap(rt_buffer.fast_gi_history_tx[i], *pending->fast_gi_history_tx[i]);
          }
          rt_buffer.fast_gi_history_extent = pending->fast_gi_extent;
          rt_buffer.fast_gi_history_bias = pending->fast_gi_bias;
          rt_buffer.fast_gi_history_persmat = pending->fast_gi_persmat;
          rt_buffer.fast_gi_history_viewinv = pending->fast_gi_viewinv;
          rt_buffer.fast_gi_history_valid = true;
        }
      }
      rt_buffer.history_jitter = pending->prev_jitter;
      rt_buffer.cross_frame_history_active = true;
      for (int i = 0; i < 3; i++) {
        rt_buffer.pending_closure_import[i] = pending->closures[i].valid_history;
      }
    }
  }

  screen_radiance_front_tx_ = rt_buffer.radiance_feedback_tx.is_valid() ?
                                  rt_buffer.radiance_feedback_tx :
                                  radiance_dummy_black_tx_;
  screen_radiance_back_tx_ = screen_radiance_back_tx ? screen_radiance_back_tx :
                                                       screen_radiance_front_tx_;

  RaytraceEEVEE options = ray_tracing_options_;

  const bool use_fast_gi_scan = options.trace_max_roughness < 1.0f;

  const int resolution_scale = max_ii(1, power_of_2_max_i(options.resolution_scale));
  const int fast_gi_resolution_scale = max_ii(
      1, power_of_2_max_i(inst_.scene->eevee.fast_gi_resolution));

  const int2 group_size(RAYTRACE_GROUP_SIZE);
  const int2 extent = inst_.render_extent_get();
  const int2 tracing_res = math::divide_ceil(extent, int2(resolution_scale));
  /* Just like HiZ, the FastGI needs a multiple of its dispatch size in order to use MipMaps. */
  const int2 tracing_res_fast_gi = math::ceil_to_multiple(
      math::divide_ceil(extent, int2(fast_gi_resolution_scale)), group_size);

  const int2 denoise_tiles = divide_ceil(extent, group_size);
  const int2 raytrace_tiles = divide_ceil(tracing_res, group_size);
  const int2 raytrace_tiles_fast_gi = divide_ceil(tracing_res_fast_gi, group_size);
  const int denoise_tile_count = denoise_tiles.x * denoise_tiles.y;
  const int raytrace_tile_count = raytrace_tiles.x * raytrace_tiles.y;
  const int raytrace_tile_count_fast_gi = raytrace_tiles_fast_gi.x * raytrace_tiles_fast_gi.y;
  tile_classify_dispatch_size_ = int3(denoise_tiles, 1);
  fast_gi_schedule_dispatch_size_ = int3(divide_ceil(raytrace_tiles_fast_gi, group_size), 1);
  tile_compact_dispatch_size_ = int3(divide_ceil(raytrace_tiles, group_size), 1);
  tracing_dispatch_size_ = int3(raytrace_tiles, 1);
  fast_gi_tracing_dispatch_size_ = int3(raytrace_tiles_fast_gi, 1);

  /* TODO(fclem): Use real max closure count from shader. */
  const int closure_count = 3;
  gpu::TextureFormat format = gpu::TextureFormat::RAYTRACE_TILEMASK_FORMAT;
  eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  tile_raytrace_denoise_tx_.ensure_2d_array(format, denoise_tiles, closure_count, usage_rw);
  tile_raytrace_tracing_tx_.ensure_2d_array(format, raytrace_tiles, closure_count, usage_rw);
  /* Kept as 2D array for compatibility with the tile compaction shader. */
  tile_fast_gi_denoise_tx_.ensure_2d_array(format, denoise_tiles, 1, usage_rw);
  tile_fast_gi_tracing_tx_.ensure_2d_array(format, raytrace_tiles_fast_gi, 1, usage_rw);

  tile_raytrace_denoise_tx_.clear(uint4(0u));
  tile_raytrace_tracing_tx_.clear(uint4(0u));
  tile_fast_gi_denoise_tx_.clear(uint4(0u));
  tile_fast_gi_tracing_tx_.clear(uint4(0u));

  fast_gi_tracing_tiles_buf_.resize(ceil_to_multiple_u(raytrace_tile_count_fast_gi, 512));
  fast_gi_denoise_tiles_buf_.resize(ceil_to_multiple_u(denoise_tile_count, 512));
  raytrace_tracing_tiles_buf_.resize(ceil_to_multiple_u(raytrace_tile_count, 512));
  raytrace_denoise_tiles_buf_.resize(ceil_to_multiple_u(denoise_tile_count, 512));

  data_.use_backface_hit = (options.flag & RAYTRACE_EEVEE_USE_BACKFACE) != 0;
  data_.backface_hit_scale = data_.use_backface_hit ? options.backface_radiance_scale : 0.0f;

  /* Data for tile classification. */
  float roughness_mask_start = options.trace_max_roughness;
  float roughness_mask_fade = 0.2f;
  data_.roughness_mask_scale = 1.0 / roughness_mask_fade;
  data_.roughness_mask_bias = data_.roughness_mask_scale * roughness_mask_start;

  /* Data for the radiance setup. */
  const bool ordered_tile_perm = inst_.sequence.screen_sequence_active();
  data_.trace_pixel_scale = resolution_scale;
  data_.trace_pixel_offset = int2(
      random_in_tile(inst_.sampling.rng_sample_index(), resolution_scale, ordered_tile_perm));
  data_.history_persmat = rt_buffer.history_persmat;
  data_.full_resolution = extent;
  data_.full_resolution_inv = 1.0f / float2(extent);

  data_.fast_gi_uv_scale = float2(extent) / float2(tracing_res_fast_gi * fast_gi_resolution_scale);
  data_.fast_gi_lod_bias = log2_floor_u(fast_gi_resolution_scale);
  data_.fast_gi_resolution_scale = fast_gi_resolution_scale;
  data_.fast_gi_resolution_bias = int2(random_in_tile(
      inst_.sampling.rng_sample_index(), fast_gi_resolution_scale, ordered_tile_perm));

  /* TODO(fclem): Eventually all uniform data is setup here. */

  inst_.uniform_data.raytrace.push_update();

  RayTraceResult result;

  GPU_debug_group_begin("Raytracing");

  const bool has_active_closure = active_closures != CLOSURE_NONE;

  if (has_active_closure) {
    inst_.manager->submit(tile_classify_ps_);
  }

  data_.trace_refraction = screen_radiance_back_tx != nullptr;

  for (int i = 0; i < 3; i++) {
    result.closures[i] = trace(i, (closure_count > i), options, rt_buffer, render_view);
  }

  if (has_active_closure) {
    if (use_fast_gi_scan) {
      GPU_debug_group_begin("Fast GI");

      downsampled_in_radiance_tx_.ensure_2d(
          gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, tracing_res_fast_gi, usage_rw, nullptr, 4);
      downsampled_in_normal_tx_.ensure_2d(
          gpu::TextureFormat::UNORM_10_10_10_2, tracing_res_fast_gi, usage_rw, nullptr, 4);

      downsampled_in_radiance_tx_.ensure_mip_views();
      downsampled_in_normal_tx_.ensure_mip_views();

      for (int i : IndexRange(4)) {
        downsampled_in_radiance_tx_ptr_[i] = downsampled_in_radiance_tx_.mip_view(i);
        downsampled_in_normal_tx_ptr_[i] = downsampled_in_normal_tx_.mip_view(i);
      }

      fast_gi_radiance_tx_[0].acquire_2d(
          tracing_res_fast_gi, gpu::TextureFormat::SFLOAT_16_16_16_16, usage_rw);
      fast_gi_radiance_denoised_tx_[0].acquire_2d(
          tracing_res_fast_gi, gpu::TextureFormat::SFLOAT_16_16_16_16, usage_rw);
      for (int i : IndexRange(1, 3)) {
        fast_gi_radiance_tx_[i].acquire_2d(
            tracing_res_fast_gi, gpu::TextureFormat::UNORM_8_8_8_8, usage_rw);
        fast_gi_radiance_denoised_tx_[i].acquire_2d(
            tracing_res_fast_gi, gpu::TextureFormat::UNORM_8_8_8_8, usage_rw);
      }
      for (int i : IndexRange(3)) {
        fast_gi_scan_output_tx_[i] = result.closures[i];
      }

      fast_gi_tracing_dispatch_buf_.clear_to_zero();
      fast_gi_denoise_dispatch_buf_.clear_to_zero();
      inst_.manager->submit(fast_gi_schedule_ps_);

      inst_.manager->submit(fast_gi_setup_ps_, render_view);
      inst_.manager->submit(fast_gi_scan_ps_, render_view);
      const bool enable_fast_gi_temporal =
          inst_.sequence.screen_sequence_active() &&
          (&rt_buffer == &inst_.main_view.opaque_rt_buffer()) && !inst_.camera.is_panoramic() &&
          !inst_.motion_blur.is_requested() &&
          std::getenv("EEVEE_SCREEN_SEQ_NO_FAST_GI_TEMPORAL") == nullptr;
      if (enable_fast_gi_temporal) {
        /* Explicitly mark unscheduled tiles invalid (-1 sentinel) before sparse denoise. */
        fast_gi_radiance_denoised_tx_[0].clear(float4(-1.0f));
      }

      inst_.manager->submit(fast_gi_denoise_ps_, render_view);

      if (enable_fast_gi_temporal) {
        bool hist_valid = rt_buffer.fast_gi_history_valid &&
                          rt_buffer.fast_gi_history_extent == tracing_res_fast_gi;
        for (int i = 0; i < 4; i++) {
          hist_valid &= rt_buffer.fast_gi_history_tx[i].is_valid();
        }
        const bool fg_cross_frame = hist_valid && rt_buffer.cross_frame_history_active &&
                                    inst_.sequence.screen_cross_frame_sample_active() &&
                                    rt_buffer.prev_depth_tx.is_valid();
        if (fg_cross_frame) {
          const float3x3 r_prev_to_curr = float3x3(render_view.viewmat()) *
                                          float3x3(rt_buffer.fast_gi_history_viewinv);
          fast_gi_rot_x_ = float4(r_prev_to_curr.x, 0.0f);
          fast_gi_rot_y_ = float4(r_prev_to_curr.y, 0.0f);
          fast_gi_rot_z_ = float4(r_prev_to_curr.z, 0.0f);
          fast_gi_temporal_flags_ = RAYTRACE_TEMPORAL_CROSS_FRAME;
          if (inst_.scene != nullptr && inst_.scene->eevee.raytracing_seq_use_deform_mv != 0) {
            fast_gi_temporal_flags_ |= RAYTRACE_TEMPORAL_USE_DEFORM_MV;
          }
          fast_gi_jitter_delta_ = rt_buffer.history_jitter - inst_.main_view.last_render_jitter();
          fast_gi_prev_bias_ = rt_buffer.fast_gi_history_bias;
          fast_gi_max_blend_ = (inst_.sampling.kept_sample_count() <= 1) ? 0.70f : 0.45f;
          data_.denoise_history_persmat = rt_buffer.fast_gi_history_persmat;
          inst_.uniform_data.raytrace.push_update();
          history_depth_tx_ = rt_buffer.prev_depth_tx.gpu_texture();
          for (int i = 0; i < 4; i++) {
            fast_gi_history_bind_tx_[i] = rt_buffer.fast_gi_history_tx[i].gpu_texture();
          }
          inst_.manager->submit(fast_gi_temporal_ps_, render_view);
          for (int i = 0; i < 4; i++) {
            TextureFromPool::swap(fast_gi_radiance_denoised_tx_[i], fast_gi_radiance_tx_[i]);
          }
        }
        /* Persist the final denoised/fused SH once per frame on the final sample. */
        if (inst_.sequence.should_capture_final_history()) {
          rt_buffer.fast_gi_history_tx[0].ensure_2d(
              gpu::TextureFormat::SFLOAT_16_16_16_16, tracing_res_fast_gi, usage_rw);
          bool all_ok = rt_buffer.fast_gi_history_tx[0].is_valid();
          for (int i = 1; i < 4; i++) {
            rt_buffer.fast_gi_history_tx[i].ensure_2d(
                gpu::TextureFormat::UNORM_8_8_8_8, tracing_res_fast_gi, usage_rw);
            all_ok &= rt_buffer.fast_gi_history_tx[i].is_valid();
          }
          if (all_ok) {
            for (int i = 0; i < 4; i++) {
              GPU_texture_copy(rt_buffer.fast_gi_history_tx[i], fast_gi_radiance_denoised_tx_[i]);
            }
            GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
            rt_buffer.fast_gi_history_extent = tracing_res_fast_gi;
            rt_buffer.fast_gi_history_bias = data_.fast_gi_resolution_bias;
            rt_buffer.fast_gi_history_persmat = render_view.persmat();
            rt_buffer.fast_gi_history_viewinv = render_view.viewinv();
            rt_buffer.fast_gi_history_valid = true;
            inst_.sequence.mark_fast_gi_captured();
          }
          else {
            rt_buffer.fast_gi_history_valid = false;
          }
        }
      }

      inst_.manager->submit(fast_gi_resolve_ps_, render_view);

      for (int i : IndexRange(4)) {
        fast_gi_radiance_tx_[i].release();
        fast_gi_radiance_denoised_tx_[i].release();
      }

      GPU_debug_group_end();
    }
  }

  GPU_debug_group_end();

  rt_buffer.history_persmat = render_view.persmat();

  return result;
}

RayTraceResultTexture RayTraceModule::trace(int closure_index,
                                            bool active_layer,
                                            RaytraceEEVEE options,
                                            RayTraceBuffer &rt_buffer,
                                            View &render_view)
{
  RayTraceBuffer::DenoiseBuffer *denoise_buf = &rt_buffer.closures[closure_index];

  if (!active_layer) {
    /* Early out. Release persistent buffers. Still acquire one dummy resource for validation. */
    denoise_buf->denoised_spatial_tx.acquire_2d(int2(1),
                                                gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT);
    denoise_buf->radiance_history_tx.release();
    denoise_buf->variance_history_tx.release();
    denoise_buf->signature_history_tx.release();
    denoise_buf->denoised_signature_tx.release();
    denoise_buf->tilemask_history_tx.free();
    return {denoise_buf->denoised_spatial_tx};
  }

  const int resolution_scale = max_ii(1, power_of_2_max_i(options.resolution_scale));

  const int2 extent = inst_.render_extent_get();
  const int2 tracing_res = math::divide_ceil(extent, int2(resolution_scale));

  const bool use_denoise = (options.flag & RAYTRACE_EEVEE_USE_DENOISE);
  const bool use_spatial_denoise = (options.denoise_stages & RAYTRACE_EEVEE_DENOISE_SPATIAL) &&
                                   use_denoise;
  const bool use_temporal_denoise = (options.denoise_stages & RAYTRACE_EEVEE_DENOISE_TEMPORAL) &&
                                    use_spatial_denoise;
  const bool use_bilateral_denoise = (options.denoise_stages & RAYTRACE_EEVEE_DENOISE_BILATERAL) &&
                                     use_temporal_denoise;
  use_npr_history_ = inst_.pipelines.deferred.header_layer_count() >= GBUF_NPR_HEADER_LAYER_COUNT;
  if (!use_temporal_denoise || !use_npr_history_) {
    denoise_buf->signature_history_tx.release();
    denoise_buf->denoised_signature_tx.release();
  }

  eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;

  GPU_debug_group_begin("Raytracing");

  data_.thickness = options.screen_trace_thickness;
  data_.quality = 1.0f - 0.95f * options.screen_trace_quality;

  float roughness_mask_start = options.trace_max_roughness;
  float roughness_mask_fade = 0.2f;
  data_.roughness_mask_scale = 1.0 / roughness_mask_fade;
  data_.roughness_mask_bias = data_.roughness_mask_scale * roughness_mask_start;

  data_.trace_pixel_scale = resolution_scale;
  data_.trace_pixel_offset = int2(random_in_tile(
      inst_.sampling.rng_sample_index(), resolution_scale, inst_.sequence.screen_sequence_active()));
  data_.denoise_history_persmat = denoise_buf->history_persmat;
  data_.full_resolution = extent;
  data_.full_resolution_inv = 1.0f / float2(extent);
  data_.skip_denoise = !use_spatial_denoise;
  data_.closure_index = closure_index;
  const bool cross_frame_mv =
      use_temporal_denoise && (&rt_buffer == &inst_.main_view.opaque_rt_buffer()) &&
      rt_buffer.cross_frame_history_active && inst_.sequence.screen_cross_frame_sample_active() &&
      rt_buffer.prev_depth_tx.is_valid() && std::getenv("EEVEE_SCREEN_SEQ_NO_MV_REPROJ") == nullptr;
  use_sequence_reproj_ = cross_frame_mv;
  data_.temporal_flags = 0u;
  data_.temporal_max_blend = 0.0f;
  data_.history_jitter_delta = float2(0.0f);
  if (cross_frame_mv) {
    data_.temporal_flags |= RAYTRACE_TEMPORAL_CROSS_FRAME;
    if (inst_.scene != nullptr && inst_.scene->eevee.raytracing_seq_use_deform_mv != 0) {
      data_.temporal_flags |= RAYTRACE_TEMPORAL_USE_DEFORM_MV;
    }
    data_.history_jitter_delta = rt_buffer.history_jitter - inst_.main_view.last_render_jitter();
  }
  history_depth_tx_ = cross_frame_mv ? rt_buffer.prev_depth_tx.gpu_texture() :
                                       history_depth_dummy_tx_.gpu_texture();
  inst_.uniform_data.raytrace.push_update();

  /* Ray setup. */
  raytrace_tracing_dispatch_buf_.clear_to_zero();
  raytrace_denoise_dispatch_buf_.clear_to_zero();
  inst_.manager->submit(tile_compact_ps_);

  {
    /* Tracing rays. */
    ray_data_tx_.acquire_2d(tracing_res, gpu::TextureFormat::SFLOAT_16_16_16_16);
    ray_time_tx_.acquire_2d(tracing_res, gpu::TextureFormat::RAYTRACE_RAYTIME_FORMAT);
    ray_radiance_tx_.acquire_2d(tracing_res, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT);

    inst_.manager->submit(generate_ps_, render_view);
    if (tracing_method_ == RAYTRACE_EEVEE_METHOD_SCREEN) {
      if (inst_.planar_probes.enabled()) {
        inst_.manager->submit(trace_planar_ps_, render_view);
      }
      inst_.manager->submit(trace_screen_ps_, render_view);
    }
    else {
      inst_.manager->submit(trace_fallback_ps_, render_view);
    }
  }

  RayTraceResultTexture result;

  /* Spatial denoise pass is required to resolve at least one ray per pixel. */
  {
    denoise_buf->denoised_spatial_tx.acquire_2d(extent,
                                                gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT);
    hit_variance_tx_.acquire_2d(use_temporal_denoise ? extent : int2(1),
                                gpu::TextureFormat::RAYTRACE_VARIANCE_FORMAT);
    hit_depth_tx_.acquire_2d(use_temporal_denoise ? extent : int2(1),
                             gpu::TextureFormat::SFLOAT_32);
    denoised_spatial_tx_ = denoise_buf->denoised_spatial_tx;

    inst_.manager->submit(denoise_spatial_ps_, render_view);

    result = {denoise_buf->denoised_spatial_tx};
  }

  ray_data_tx_.release();
  ray_time_tx_.release();
  ray_radiance_tx_.release();

  if (use_temporal_denoise) {
    denoise_buf->denoised_temporal_tx.acquire_2d(
        extent, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw);

    if (use_npr_history_) {
      denoise_buf->denoised_signature_tx.acquire_2d(extent, gpu::TextureFormat::UINT_32, usage_rw);
      if (denoise_buf->signature_history_tx.acquire_2d(
              extent, gpu::TextureFormat::UINT_32, usage_rw) ||
          !denoise_buf->valid_history)
      {
        denoise_buf->signature_history_tx.clear(uint4(0u));
      }
      signature_history_tx_ = denoise_buf->signature_history_tx;
      denoised_signature_tx_ = denoise_buf->denoised_signature_tx;
    }
    else {
      /* Valid descriptors without allocating history for scenes without NPR. Both accesses are
       * disabled by use_npr_history; the existing header layer is never modified by this pass. */
      signature_history_tx_ = inst_.gbuffer.header_tx.layer_view(0);
      denoised_signature_tx_ = inst_.gbuffer.header_tx.layer_view(0);
    }

    int2 variance_size = use_bilateral_denoise ? extent : int2(1);
    gpu::TextureFormat variance_format = gpu::TextureFormat::RAYTRACE_VARIANCE_FORMAT;

    denoise_variance_tx_.acquire_2d(variance_size, variance_format, usage_rw);
    denoise_buf->variance_history_tx.acquire_2d(variance_size, variance_format, usage_rw);

    denoise_buf->tilemask_history_tx.ensure_2d_array(gpu::TextureFormat::RAYTRACE_TILEMASK_FORMAT,
                                                     tile_raytrace_denoise_tx_.size().xy(),
                                                     tile_raytrace_denoise_tx_.size().z,
                                                     usage_rw);

    if (denoise_buf->radiance_history_tx.acquire_2d(
            extent, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw) ||
        denoise_buf->valid_history == false)
    {
      /* If viewport resolution changes, do not try to use history. */
      denoise_buf->tilemask_history_tx.clear(uint4(0u));
    }

    /* Copy persistent cross-frame closure histories into newly acquired pool textures once. */
    if (rt_buffer.pending_closure_import[closure_index] &&
        &rt_buffer == &inst_.main_view.opaque_rt_buffer())
    {
      rt_buffer.pending_closure_import[closure_index] = false;
      ScreenTracingHistory *pending = inst_.sequence.pending_screen_history();
      if (pending != nullptr && pending->extent == extent) {
        ScreenDenoiseHistory &imp = pending->closures[closure_index];
        if (imp.valid_history && imp.radiance_history_tx && imp.radiance_history_tx->is_valid() &&
            imp.tilemask_history_tx && imp.tilemask_history_tx->is_valid())
        {
          GPU_texture_copy(denoise_buf->radiance_history_tx, *imp.radiance_history_tx);
          GPU_texture_copy(denoise_buf->tilemask_history_tx, *imp.tilemask_history_tx);
          if (imp.has_variance && imp.variance_history_tx && imp.variance_history_tx->is_valid() &&
              use_bilateral_denoise)
          {
            GPU_texture_copy(denoise_buf->variance_history_tx, *imp.variance_history_tx);
          }
          else if (use_bilateral_denoise) {
            denoise_buf->variance_history_tx.clear(float4(0.0f));
          }
          if (imp.has_signature && imp.signature_history_tx &&
              imp.signature_history_tx->is_valid() && use_npr_history_)
          {
            GPU_texture_copy(denoise_buf->signature_history_tx, *imp.signature_history_tx);
          }
          else if (use_npr_history_) {
            denoise_buf->signature_history_tx.clear(uint4(0u));
          }
          denoise_buf->history_persmat = imp.history_persmat;
          denoise_buf->valid_history = true;
          data_.denoise_history_persmat = imp.history_persmat;
          inst_.uniform_data.raytrace.push_update();
          GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
        }
      }
    }

    radiance_history_tx_ = denoise_buf->radiance_history_tx;
    variance_history_tx_ = denoise_buf->variance_history_tx;
    tilemask_history_tx_ = denoise_buf->tilemask_history_tx;
    denoised_temporal_tx_ = denoise_buf->denoised_temporal_tx;

    inst_.manager->submit(denoise_temporal_ps_, render_view);

    if (use_npr_history_) {
      TextureFromPool::swap(denoise_buf->denoised_signature_tx, denoise_buf->signature_history_tx);
      denoise_buf->signature_history_tx.retain();
      denoise_buf->denoised_signature_tx.release();
    }

    /* Save view-projection matrix for next reprojection. */
    denoise_buf->history_persmat = render_view.persmat();
    /* Radiance will be swapped with history in #RayTraceResult::release().
     * Variance is swapped with history after bilateral denoise.
     * It keeps data-flow easier to follow. */
    result = {denoise_buf->denoised_temporal_tx, denoise_buf->radiance_history_tx};
    /* Not referenced by result anymore. */
    denoise_buf->denoised_spatial_tx.release();

    GPU_texture_copy(denoise_buf->tilemask_history_tx, tile_raytrace_denoise_tx_);
  }

  /* Only use history buffer for the next frame if temporal denoise was used by the current one. */
  denoise_buf->valid_history = use_temporal_denoise;
  if (&rt_buffer == &inst_.main_view.opaque_rt_buffer() &&
      !inst_.sequence.should_discard_film_sample())
  {
    inst_.sequence.mark_screen_closures_captured();
  }

  hit_variance_tx_.release();
  hit_depth_tx_.release();

  if (use_bilateral_denoise) {
    denoise_buf->denoised_bilateral_tx.acquire_2d(
        extent, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw);
    denoised_bilateral_tx_ = denoise_buf->denoised_bilateral_tx;

    inst_.manager->submit(denoise_bilateral_ps_, render_view);

    /* Swap after last use, retain history buffers until next cycle. */
    TextureFromPool::swap(denoise_buf->denoised_temporal_tx, denoise_buf->radiance_history_tx);
    TextureFromPool::swap(denoise_variance_tx_, denoise_buf->variance_history_tx);
    denoise_buf->radiance_history_tx.retain();
    denoise_buf->variance_history_tx.retain();

    result = {denoise_buf->denoised_bilateral_tx};
    /* Not referenced by result anymore. */
    denoise_buf->denoised_temporal_tx.release();
  }
  else if (use_temporal_denoise) {
    /* Not referenced by result anymore. */
    denoise_buf->variance_history_tx.retain();
  }

  denoise_variance_tx_.release();

  GPU_debug_group_end();

  return result;
}

RayTraceResult RayTraceModule::alloc_only(RayTraceBuffer &rt_buffer)
{
  const int2 extent = inst_.render_extent_get();
  eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;

  RayTraceResult result;
  for (int i = 0; i < 3; i++) {
    RayTraceBuffer::DenoiseBuffer *denoise_buf = &rt_buffer.closures[i];
    denoise_buf->signature_history_tx.release();
    denoise_buf->denoised_signature_tx.release();
    denoise_buf->denoised_bilateral_tx.acquire_2d(
        extent, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw);
    result.closures[i] = {denoise_buf->denoised_bilateral_tx};
  }
  return result;
}

RayTraceResult RayTraceModule::alloc_dummy(RayTraceBuffer &rt_buffer)
{
  eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;

  RayTraceResult result;
  for (int i = 0; i < 3; i++) {
    RayTraceBuffer::DenoiseBuffer *denoise_buf = &rt_buffer.closures[i];
    denoise_buf->signature_history_tx.release();
    denoise_buf->denoised_signature_tx.release();
    denoise_buf->denoised_bilateral_tx.acquire_2d(
        int2(1), gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw);
    result.closures[i] = {denoise_buf->denoised_bilateral_tx};
  }
  return result;
}
/** \} */

}  // namespace blender::eevee
