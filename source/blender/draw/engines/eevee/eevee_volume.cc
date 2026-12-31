/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw_engine
 *
 * Volumetric effects rendering using Frostbite's Physically-based & Unified Volumetric Rendering
 * approach.
 * https://www.ea.com/frostbite/news/physically-based-unified-volumetric-rendering-in-frostbite
 */

#include "GPU_capabilities.hh"

#include "GPU_debug.hh"

#include "eevee_instance.hh"
#include "eevee_pipeline.hh"

#include "eevee_volume.hh"

namespace blender::eevee {

void VolumeModule::init()
{
  enabled_ = false;

  const Scene *scene_eval = inst_.scene;

  /* The froxel grid's aspect ratio must match the view it will be sampled against in
   * `VolumeModule::set_view`, otherwise `coord_scale` ends up sampling outside the valid tile
   * range. */
  const int2 extent = inst_.film.render_extent_get();
  int tile_size = clamp_i(scene_eval->eevee.volumetric_tile_size, 1, 16);

  int3 tex_size;
  /* Try to match resolution setting but fall back to lower resolution
   * if it doesn't fit the hardware limits. */
  for (; tile_size <= 16; tile_size *= 2) {
    /* Find Froxel Texture resolution. */
    tex_size = int3(math::divide_ceil(extent, int2(tile_size)), 0);
    tex_size.z = std::max(1, scene_eval->eevee.volumetric_samples);

    if (math::reduce_max(tex_size) < GPU_max_texture_3d_size()) {
      /* Fits hardware limits. */
      break;
    }
  }

  if (tile_size != scene_eval->eevee.volumetric_tile_size) {
    inst_.info_append_i18n(
        "Warning: Volume rendering data could not be allocated. Now using a resolution of 1:{} "
        "instead of 1:{}.",
        tile_size,
        scene_eval->eevee.volumetric_tile_size);
  }

  data_.tile_size = tile_size;
  data_.tile_size_lod = int(log2(tile_size));
  data_.tex_size = tex_size;
  data_.inv_tex_size = 1.0f / float3(tex_size);
  data_.lighting_size = tex_size;
  data_.detail_begin = -1;
  data_.use_hybrid = scene_eval->eevee.volumetric_method == SCE_EEVEE_VOLUME_HYBRID;
  data_.multiple_scattering = scene_eval->eevee.volumetric_multiple_scattering;

  const bool shadow_enabled = (scene_eval->eevee.flag & SCE_EEVEE_VOLUMETRIC_SHADOWS) != 0;
  data_.shadow_steps = (shadow_enabled) ? scene_eval->eevee.volumetric_shadow_samples : 0;

  data_.light_clamp = scene_eval->eevee.volumetric_light_clamp;
  data_.light_clamp = (data_.light_clamp > 0.0) ? data_.light_clamp : 1e20;

  use_reprojection_ = (scene_eval->eevee.flag & SCE_EEVEE_TAA_REPROJECTION) != 0;
}

void VolumeModule::begin_sync()
{
  has_sequence_ = false;
  has_detail_volume_ = false;
  detail_bounds_.reset();
  previous_objects_ = current_objects_;
  current_objects_.clear();
}

void VolumeModule::compute_resources_select(const bool use_history)
{
  use_history_ = use_history;
  if (!enabled_) {
    result.scattering_tx_ = dummy_scatter_tx_;
    result.transmittance_tx_ = dummy_transmit_tx_;
    return;
  }

  scatter_history_tx_ = scatter_tx_.previous();
  extinction_history_tx_ = extinction_tx_.previous();

  if (use_history) {
    scatter_result_tx_ = scatter_tx_.current();
    extinction_result_tx_ = extinction_tx_.current();
    integrated_scatter_result_tx_ = integrated_scatter_tx_;
    integrated_transmit_result_tx_ = integrated_transmit_tx_;
  }
  else {
    scatter_result_tx_ = capture_scatter_tx_;
    extinction_result_tx_ = capture_extinction_tx_;
    integrated_scatter_result_tx_ = capture_integrated_scatter_tx_;
    integrated_transmit_result_tx_ = capture_integrated_transmit_tx_;
  }
  scatter_integration_tx_ = (use_lights_ && !use_detail_ && scatter_filtered_tx_.is_valid()) ?
                                scatter_filtered_tx_.gpu_texture() :
                                scatter_result_tx_;

  result.scattering_tx_ = integrated_scatter_result_tx_;
  result.transmittance_tx_ = integrated_transmit_result_tx_;
}

void VolumeModule::world_sync(const WorldHandle &world_handle)
{
  if (!use_reprojection_) {
    return;
  }

  if (world_handle.recalc && (data_.use_hybrid || !inst_.is_playback)) {
    valid_history_ = false;
  }
}

void VolumeModule::object_sync(const ObjectHandle &ob_handle,
                               const int grid_extent,
                               const bool is_sequence)
{
  has_sequence_ |= is_sequence;
  const SceneEEVEE &settings = inst_.scene->eevee;
  for (int i : IndexRange(ob_handle.instances_count())) {
    current_objects_.add(ObjectKey(ob_handle, i));
    if (grid_extent > 0 && data_.use_hybrid && settings.use_volumetric_detail &&
        settings.volumetric_detail_scale > 1)
    {
      has_detail_volume_ = true;
      if (inst_.camera.is_panoramic()) {
        detail_bounds_ = Bounds<float2>(float2(0.0f), float2(1.0f));
        continue;
      }
      const VolumeObjectBounds projected(inst_.camera, ob_handle, i);
      const Bounds<float2> &ndc = *projected.screen_bounds;
      const float2 lower = math::max(ndc.min * 0.5f + 0.5f, float2(0.0f));
      const float2 upper = math::min(ndc.max * 0.5f + 0.5f, float2(1.0f));
      const float2 extent = float2(data_.lighting_size.xy());
      const float diameter = math::reduce_max((upper - lower) * extent);
      if (math::reduce_min(upper - lower) > 0 && diameter >= 2.0f &&
          diameter / grid_extent >= 0.03125f &&
          projected.z_range->min < -inst_.camera.data_get().clip_near &&
          projected.z_range->max > -inst_.camera.data_get().clip_far)
      {
        detail_bounds_ = bounds::min_max(detail_bounds_, lower);
        detail_bounds_ = bounds::min_max(detail_bounds_, upper);
      }
    }
  }

  if (!use_reprojection_) {
    return;
  }

  if (ob_handle.recalc && (data_.use_hybrid || !inst_.is_playback)) {
    valid_history_ = false;
  }
}

bool VolumeModule::use_raster_volume() const
{
  /* Resolve the camera segment over the finished surface, never inside the diffusion
   * kernel. Secondary rays still integrate the path-traced volume. */
  return !inst_.path_tracing.enabled() || inst_.pipelines.forward.has_surface_draws() ||
         inst_.pipelines.deferred.has_refraction_layers() ||
         inst_.pipelines.deferred.has_npr_payload() ||
         inst_.pipelines.deferred.has_npr_pass() ||
         inst_.film.get_data().volume_light_id != -1 ||
         (inst_.pipelines.data.draw_context & DRAW_CONTEXT_RENDER_TEXTURE_CAPTURE);
}

bool VolumeModule::use_hardware_shadows() const
{
  return enabled_ && use_lights_ && inst_.raytracing.use_hardware_shadows() && use_raster_volume();
}

bool VolumeModule::can_reuse_frame_compute() const
{
  return enabled_ && frame_compute_valid_ && !use_detail_ && !inst_.camera.is_panoramic() &&
         (inst_.sampling.is_coverage_reuse_sample() || inst_.sequence.can_reuse_volume_compute());
}

bool VolumeModule::will_enable() const
{
  const SceneEEVEE &eevee = inst_.scene->eevee;
  if (inst_.path_tracing.enabled() && eevee.pathtracing_feature_initialized &&
      !(eevee.pathtracing_feature_flags & PATHTRACING_EEVEE_FEATURE_VOLUME))
  {
    return false;
  }
  return inst_.world.has_volume() || !current_objects_.is_empty() ||
         inst_.film.get_data().volume_light_id != -1;
}

void VolumeModule::end_sync()
{
  enabled_ = will_enable();
  frame_compute_valid_ = false;
  /* Save reset state. */
  viewport_sampling_is_reset_ = inst_.is_viewport() && inst_.sampling.is_reset();

  const Scene *scene_eval = inst_.scene;

  data_.tex_size = data_.lighting_size;
  data_.inv_tex_size = 1.0f / float3(data_.tex_size);
  detail_size_ = data_.lighting_size;
  detail_tiles_ = int4(0);
  if (has_detail_volume_ && inst_.render_textures.has_active()) {
    detail_bounds_ = Bounds<float2>(float2(0.0f), float2(1.0f));
  }
  if (enabled_ && detail_bounds_) {
    const int scale = scene_eval->eevee.volumetric_detail_scale;
    const int2 extent = data_.lighting_size.xy();
    if (data_.tile_size >= scale && math::reduce_max(extent) * scale < GPU_max_texture_3d_size()) {
      detail_size_.x *= scale;
      detail_size_.y *= scale;
    }
    detail_size_.z = std::min(256, detail_size_.z * scale);
    const int2 lower = math::max(int2(detail_bounds_->min * float2(extent)) - 2, int2(0));
    const int2 upper = math::min(int2(detail_bounds_->max * float2(extent)) + 3, extent);
    detail_tiles_ = int4(lower.x, lower.y, upper.x, upper.y);
  }
  if (assign_if_different(use_detail_, detail_size_ != int3(data_.lighting_size))) {
    valid_history_ = false;
  }
  if (!use_detail_) {
    detail_tiles_ = int4(0);
    detail_depth_tx_.free();
    detail_occupancy_tx_.free();
  }
  const bool refine_medium = use_detail_ &&
                             (inst_.pipelines.world_volume.needs_medium_refinement() ||
                              inst_.pipelines.volume.needs_medium_refinement(
                                  inst_.world.has_volume_scatter(),
                                  inst_.world.has_volume_absorption()));
  if (!refine_medium) {
    detail_slab_depth_ = 0;
    detail_scattering_tx_.free();
    detail_extinction_tx_.free();
    detail_emission_tx_.free();
    detail_phase_tx_.free();
    detail_phase_weight_tx_.free();
  }

  if (assign_if_different(history_camera_is_perspective_, inst_.camera.is_perspective())) {
    /* Currently, the re-projection uses the same path for volume_z_to_view_z conversion for both
     * the current view and the history view. Moreover, re-projecting in this huge change is more
     * detrimental than anything. */
    valid_history_ = false;
  }

  if (valid_history_) {
    /* Avoid the (potentially expensive) check if valid_history_ is already false. */
    if (current_objects_ != previous_objects_) {
      valid_history_ = false;
    }
  }
  if (!data_.use_hybrid && inst_.discard_viewport_history()) {
    valid_history_ = false;
  }

  use_lights_ = enabled_ &&
                (inst_.world.has_volume_scatter() || inst_.pipelines.volume.has_scatter());
  data_.use_diffusion = data_.use_hybrid && use_lights_ && data_.multiple_scattering > 0.0f &&
                        data_.shadow_steps > 0.0f &&
                        (use_hardware_shadows() ?
                             std::ranges::any_of(inst_.sync.hardware_raytrace_scene_entries(),
                                                 [](const auto &entry) { return entry.casts_shadow; }) :
                             inst_.shadows.has_casters());
  if (!data_.use_diffusion) {
    diffusion_tx_[0].free();
    diffusion_tx_[1].free();
  }

  if (!enabled_) {
    occupancy_tx_.free();
    prop_scattering_tx_.free();
    prop_extinction_tx_.free();
    prop_emission_tx_.free();
    prop_phase_tx_.free();
    prop_phase_weight_tx_.free();
    scatter_tx_.current().free();
    scatter_tx_.previous().free();
    scatter_filtered_tx_.free();
    extinction_tx_.current().free();
    extinction_tx_.previous().free();
    integrated_scatter_tx_.free();
    integrated_transmit_tx_.free();
    capture_scatter_tx_.free();
    capture_extinction_tx_.free();
    capture_integrated_scatter_tx_.free();
    capture_integrated_transmit_tx_.free();

    /* Update references for bindings. */
    result.scattering_tx_ = dummy_scatter_tx_;
    result.transmittance_tx_ = dummy_transmit_tx_;
    /* These shouldn't be used. */
    properties.scattering_tx_ = nullptr;
    properties.extinction_tx_ = nullptr;
    properties.emission_tx_ = nullptr;
    properties.phase_tx_ = nullptr;
    properties.phase_weight_tx_ = nullptr;
    properties.occupancy_tx_ = nullptr;
    occupancy.occupancy_tx_ = nullptr;
    occupancy.hit_depth_tx_ = nullptr;
    occupancy.hit_count_tx_ = nullptr;

    /* Avoid undefined re-projection behavior. */
    valid_history_ = false;
    return;
  }

  bool has_absorption = inst_.world.has_volume_absorption() ||
                        inst_.pipelines.volume.has_absorption();
  /* TODO(fclem): Allocate extinction texture as dummy (1px^3) if has_absorption are false. */
  UNUSED_VARS(has_absorption);

  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE |
                           GPU_TEXTURE_USAGE_ATTACHMENT;

  prop_scattering_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
  prop_extinction_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
  int3 emission_size = data_.tex_size;
  if (use_detail_) {
    emission_size.z *= 2;
  }
  prop_emission_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, emission_size, usage);
  /* We need 2 separate images to prevent bugs in Nvidia drivers (See #122454). */
  int3 phase_size = data_.tex_size;
  if (data_.use_hybrid) {
    phase_size.z *= 2;
  }
  prop_phase_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16, phase_size, usage);
  if (refine_medium) {
    phase_size.z += data_.lighting_size.z;
    constexpr int slab_budget = 128 * 1024 * 1024;
    const int slice_bytes = detail_size_.x * detail_size_.y * 20;
    detail_slab_depth_ = std::clamp(slab_budget / slice_bytes, 1, detail_size_.z);
    int3 slab_size(detail_size_.xy(), detail_slab_depth_);
    detail_scattering_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, slab_size, usage);
    detail_extinction_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, slab_size, usage);
    detail_emission_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, slab_size, usage);
    slab_size.z *= 2;
    detail_phase_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16, slab_size, usage);
    detail_phase_weight_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16, slab_size, usage);
  }
  prop_phase_weight_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16, phase_size, usage);

  int occupancy_layers = divide_ceil_u(data_.tex_size.z, 32u);
  eGPUTextureUsage occupancy_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                     GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_ATOMIC;
  occupancy_tx_.ensure_3d(
      gpu::TextureFormat::UINT_32, int3(data_.tex_size.xy(), occupancy_layers), occupancy_usage);

  {
    eGPUTextureUsage hit_count_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                       GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_ATOMIC;
    eGPUTextureUsage hit_depth_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                       GPU_TEXTURE_USAGE_SHADER_WRITE;
    int2 hit_list_size = int2(1);
    int hit_list_layer = 1;
    if (inst_.pipelines.volume.use_hit_list()) {
      hit_list_layer = clamp_i(inst_.scene->eevee.volumetric_ray_depth, 1, 16);
      hit_list_size = detail_size_.xy();
    }
    hit_depth_tx_.ensure_3d(
        gpu::TextureFormat::SFLOAT_32, int3(hit_list_size, hit_list_layer), hit_depth_usage);
    if (hit_count_tx_.ensure_2d(gpu::TextureFormat::UINT_32, hit_list_size, hit_count_usage)) {
      hit_count_tx_.clear(uint4(0u));
    }
  }

  eGPUTextureUsage front_depth_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                       GPU_TEXTURE_USAGE_ATTACHMENT;
  front_depth_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_32_DEPTH_UINT_8, data_.tex_size.xy(), front_depth_usage);
  occupancy_fb_.ensure(GPU_ATTACHMENT_TEXTURE(front_depth_tx_));
  if (use_detail_) {
    detail_depth_tx_.ensure_2d(
        gpu::TextureFormat::SFLOAT_32_DEPTH_UINT_8, detail_size_.xy(), front_depth_usage);
    detail_fb_.ensure(GPU_ATTACHMENT_TEXTURE(detail_depth_tx_));
    detail_occupancy_tx_.ensure_3d(gpu::TextureFormat::UINT_32,
                                   int3(detail_size_.xy(), divide_ceil_u(detail_size_.z, 32u)),
                                   occupancy_usage);
  }

  bool created = false;
  created |= scatter_tx_.current().ensure_3d(
      gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
  created |= extinction_tx_.current().ensure_3d(
      gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
  created |= scatter_tx_.previous().ensure_3d(
      gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
  created |= extinction_tx_.previous().ensure_3d(
      gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
  scatter_filtered_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, data_.lighting_size, usage);

  if (created) {
    valid_history_ = false;
  }
  /* restore_sequence_history() validates enabled_, use_detail_, tex_size, and projection type. */
  inst_.sequence.consume_pending_volume_history(*this);

  integrated_scatter_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, detail_size_, usage);
  integrated_transmit_tx_.ensure_3d(gpu::TextureFormat::UFLOAT_11_11_10, detail_size_, usage);

  if (inst_.render_textures.has_active()) {
    capture_scatter_tx_.ensure_3d(
        gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
    capture_extinction_tx_.ensure_3d(
        gpu::TextureFormat::UFLOAT_11_11_10, data_.tex_size, usage);
    capture_integrated_scatter_tx_.ensure_3d(
        gpu::TextureFormat::UFLOAT_11_11_10, detail_size_, usage);
    capture_integrated_transmit_tx_.ensure_3d(
        gpu::TextureFormat::UFLOAT_11_11_10, detail_size_, usage);
  }
  else {
    capture_scatter_tx_.free();
    capture_extinction_tx_.free();
    capture_integrated_scatter_tx_.free();
    capture_integrated_transmit_tx_.free();
  }

  /* Update references for bindings. */
  compute_resources_select(true);
  const ShaderGroups required_volume_shaders =
      VOLUME_EVAL_SHADERS | (use_hardware_shadows() ? VOLUME_HWRT_SHADERS : ShaderGroups::NONE);
  if (!inst_.is_loaded(required_volume_shaders)) {
    /* Avoid blocking the viewport main thread on volume shader compilation; the viewport skips
     * rendering and redraws automatically once async static compilation completes. */
    result.scattering_tx_ = dummy_scatter_tx_;
    result.transmittance_tx_ = dummy_transmit_tx_;
    return;
  }
  properties.scattering_tx_ = prop_scattering_tx_;
  properties.extinction_tx_ = prop_extinction_tx_;
  properties.emission_tx_ = prop_emission_tx_;
  properties.phase_tx_ = prop_phase_tx_;
  properties.phase_weight_tx_ = prop_phase_weight_tx_;
  properties.occupancy_tx_ = occupancy_tx_;
  properties.direct_tx_ = dummy_scatter_tx_;
  properties.indirect_tx_ = dummy_scatter_tx_;
  properties.light_weight_tx_ = dummy_transmit_tx_;
  properties.multiple_tx_ = dummy_scatter_tx_;
  occupancy.occupancy_tx_ = occupancy_tx_;
  occupancy.hit_depth_tx_ = hit_depth_tx_;
  occupancy.hit_count_tx_ = hit_count_tx_;

  /* Set extend mode to extend and reject invalid samples in the shader.
   * This avoids some black rim artifacts near the edge of the re-projected volume.
   * Filter linear to avoid sharp artifacts during re-projection. */
  const GPUSamplerState history_sampler = {GPU_SAMPLER_FILTERING_LINEAR,
                                           GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                           GPU_SAMPLER_EXTEND_MODE_EXTEND};
  const int3 light_size = data_.lighting_size;
  if (data_.use_diffusion) {
    const int3 size = math::divide_ceil(light_size, int3(VOLUME_GROUP_SIZE));
    const int3 groups = math::divide_ceil(size, int3(VOLUME_GROUP_SIZE));
    for (Texture &texture : diffusion_tx_) {
      texture.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16, size, usage);
    }
    diffusion_ps_.init();
    PassSimple::Sub &seed = diffusion_ps_.sub("Seed");
    seed.shader_set(inst_.shaders.static_shader_get(VOLUME_DIFFUSION_SEED));
    seed.bind_resources(inst_.uniform_data);
    seed.bind_resources(inst_.hiz_buffer.front);
    seed.bind_texture("seed_scattering_tx", &prop_scattering_tx_);
    seed.bind_texture("seed_extinction_tx", &prop_extinction_tx_);
    seed.bind_texture("seed_multiple_tx", &prop_emission_tx_);
    seed.bind_texture("seed_weight_tx", &prop_phase_weight_tx_);
    seed.bind_image("seed_img", &diffusion_tx_[0]);
    seed.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    seed.dispatch(groups);
    for (int axis = 0; axis < 3; axis++) {
      PassSimple::Sub &filter = diffusion_ps_.sub("Propagate");
      filter.shader_set(inst_.shaders.static_shader_get(VOLUME_DIFFUSION_FILTER));
      filter.bind_resources(inst_.uniform_data);
      filter.push_constant("filter_axis", axis);
      filter.bind_texture("diffusion_in_tx", &diffusion_tx_[axis % 2]);
      filter.bind_image("diffusion_out_img", &diffusion_tx_[(axis + 1) % 2]);
      filter.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
      filter.dispatch(groups);
    }
  }
  properties.diffusion_tx_ = data_.use_diffusion ? diffusion_tx_[1] : dummy_scatter_tx_;
  const int3 batch_size = use_lights_ ? inst_.lights.sync_volume_light_shaders(light_size) :
                                       light_size;
  const bool hardware_shadows = use_hardware_shadows();
  const eShaderType scatter_shader = hardware_shadows ? VOLUME_SCATTER_WITH_HWRT :
                                    use_lights_ ? VOLUME_SCATTER_WITH_LIGHTS : VOLUME_SCATTER;
  auto sync_scatter = [&](PassSimple &pass, const bool refine) {
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(scatter_shader));
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_resources(inst_.lights);
    if (use_lights_) {
      inst_.lights.bind_volume_light_shader_resources(pass);
    }
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_resources(inst_.volume_probes);
    if (hardware_shadows) {
      inst_.raytracing.bind_hardware_scene(pass, true);
    }
    else {
      pass.bind_resources(inst_.shadows);
    }
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_image("in_scattering_img", refine ? &detail_scattering_tx_ : &prop_scattering_tx_);
    pass.bind_image("in_extinction_img", refine ? &detail_extinction_tx_ : &prop_extinction_tx_);
    pass.bind_texture("extinction_tx", &prop_extinction_tx_);
    pass.bind_image("in_emission_img", refine ? &detail_emission_tx_ : &prop_emission_tx_);
    pass.bind_image("in_phase_img", refine ? &detail_phase_tx_ : &prop_phase_tx_);
    pass.bind_image("in_phase_weight_img", refine ? &detail_phase_weight_tx_ : &prop_phase_weight_tx_);
    pass.bind_texture("coarse_phase_tx", refine ? &prop_phase_tx_ : &dummy_scatter_tx_, history_sampler);
    pass.bind_texture("coarse_weights_tx", refine ? &prop_phase_weight_tx_ : &dummy_transmit_tx_, history_sampler);
    pass.bind_texture("coarse_multiple_tx", refine ? &prop_emission_tx_ : &dummy_scatter_tx_, history_sampler);
    pass.bind_texture("coarse_diffusion_tx", &properties.diffusion_tx_, history_sampler);
    pass.bind_texture("scattering_history_tx", refine ? &scatter_result_tx_ : &scatter_history_tx_, history_sampler);
    pass.bind_texture("extinction_history_tx", refine ? &extinction_result_tx_ : &extinction_history_tx_, history_sampler);
    pass.bind_image("out_scattering_img", refine ? &integrated_scatter_result_tx_ : &scatter_result_tx_);
    pass.bind_image("out_extinction_img", refine ? &integrated_transmit_result_tx_ : &extinction_result_tx_);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    const int3 size = refine ? math::min(batch_size, int3(detail_size_.xy(), detail_slab_depth_)) :
                               batch_size;
    pass.dispatch(math::divide_ceil(size, int3(VOLUME_GROUP_SIZE)));
  };
  sync_scatter(scatter_ps_, false);
  if (refine_medium) {
    sync_scatter(detail_scatter_ps_, true);
  }

  scatter_filter_ps_.init();
  scatter_filter_ps_.shader_set(inst_.shaders.static_shader_get(VOLUME_SCATTER_FILTER));
  scatter_filter_ps_.bind_texture("in_scattering_tx", &scatter_result_tx_);
  scatter_filter_ps_.bind_texture("in_extinction_tx", &extinction_result_tx_);
  scatter_filter_ps_.bind_image("out_scattering_img", &scatter_filtered_tx_);
  scatter_filter_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  scatter_filter_ps_.dispatch(math::divide_ceil(light_size, int3(VOLUME_GROUP_SIZE)));

  integration_ps_.init();
  integration_ps_.shader_set(inst_.shaders.static_shader_get(VOLUME_INTEGRATION));
  integration_ps_.bind_resources(inst_.uniform_data);
  integration_ps_.bind_resources(inst_.sampling);
  integration_ps_.bind_texture("in_scattering_tx", &scatter_integration_tx_, history_sampler);
  integration_ps_.bind_texture("in_extinction_tx", &extinction_result_tx_, history_sampler);
  integration_ps_.bind_texture("medium_scattering_tx", &prop_scattering_tx_, history_sampler);
  integration_ps_.bind_texture("medium_extinction_tx", &prop_extinction_tx_, history_sampler);
  integration_ps_.bind_texture("medium_emission_tx", &prop_emission_tx_, history_sampler);
  integration_ps_.bind_texture("medium_weight_tx", &prop_phase_weight_tx_, history_sampler);
  integration_ps_.bind_texture("medium_diffusion_tx", &properties.diffusion_tx_, history_sampler);
  integration_ps_.bind_image("out_scattering_img", &integrated_scatter_result_tx_);
  integration_ps_.bind_image("out_transmittance_img", &integrated_transmit_result_tx_);
  /* Sync with the scatter pass. */
  integration_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  integration_ps_.dispatch(
      math::divide_ceil(detail_size_.xy(), int2(VOLUME_INTEGRATION_GROUP_SIZE)));

  resolve_ps_.init();
  resolve_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_CUSTOM);
  resolve_ps_.shader_set(inst_.shaders.static_shader_get(VOLUME_RESOLVE));
  resolve_ps_.bind_resources(inst_.uniform_data);
  resolve_ps_.bind_resources(this->result);
  resolve_ps_.bind_resources(inst_.hiz_buffer.front);
  resolve_ps_.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
  resolve_ps_.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
  /* Sync with the integration pass. */
  resolve_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH);
  resolve_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
}

void VolumeModule::set_view(View &main_view, int2 render_extent)
{
  this->set_view(main_view, render_extent, true);
}

void VolumeModule::restore_sequence_history(draw::Texture &scatter_tx,
                                            draw::Texture &extinction_tx,
                                            const int3 &tex_size,
                                            const float4x4 &viewmat,
                                            const float4x4 &winmat_stable,
                                            const float depth_near,
                                            const float depth_far,
                                            const float depth_dist,
                                            const int frame_count,
                                            const bool is_persp)
{
  if (!enabled_ || use_detail_ || tex_size != data_.lighting_size ||
      is_persp != inst_.camera.is_perspective() || !scatter_tx.is_valid() ||
      !extinction_tx.is_valid())
  {
    return;
  }
  draw::Texture::swap(scatter_tx_.current(), scatter_tx);
  draw::Texture::swap(extinction_tx_.current(), extinction_tx);
  history_viewmat_ = viewmat;
  data_.history_winmat_stable = winmat_stable;
  data_.history_depth_near = depth_near;
  data_.history_depth_far = depth_far;
  data_.history_depth_distribution = depth_dist;
  history_frame_count_ = frame_count;
  history_camera_is_perspective_ = is_persp;
  valid_history_ = true;
}

bool VolumeModule::export_sequence_history(std::unique_ptr<draw::Texture> &r_scatter_tx,
                                           std::unique_ptr<draw::Texture> &r_extinction_tx,
                                           int3 &r_tex_size,
                                           float4x4 &r_viewmat,
                                           float4x4 &r_winmat_stable,
                                           float &r_depth_near,
                                           float &r_depth_far,
                                           float &r_depth_dist,
                                           int &r_frame_count,
                                           bool &r_is_persp)
{
  if (!enabled_ || !valid_history_ || use_detail_ || !scatter_tx_.current().is_valid() ||
      !extinction_tx_.current().is_valid())
  {
    return false;
  }
  r_scatter_tx = std::make_unique<draw::Texture>("VolumePersistedScatter");
  r_extinction_tx = std::make_unique<draw::Texture>("VolumePersistedExtinction");
  draw::Texture::swap(scatter_tx_.current(), *r_scatter_tx);
  draw::Texture::swap(extinction_tx_.current(), *r_extinction_tx);
  r_tex_size = data_.lighting_size;
  r_viewmat = history_viewmat_;
  r_winmat_stable = data_.history_winmat_stable;
  r_depth_near = data_.history_depth_near;
  r_depth_far = data_.history_depth_far;
  r_depth_dist = data_.history_depth_distribution;
  r_frame_count = history_frame_count_;
  r_is_persp = history_camera_is_perspective_;
  valid_history_ = false;
  return true;
}

void VolumeModule::set_view(View &main_view, const int2 extent, const bool use_history)
{
  if (!use_history) {
    frame_compute_valid_ = false;
  }
  compute_resources_select(use_history);
  data_.tex_size = data_.lighting_size;
  data_.inv_tex_size = 1.0f / float3(data_.tex_size);
  data_.detail_bounds = detail_tiles_;
  data_.detail_begin = -1;

  data_.coord_scale = use_history ? float2(extent) / float2(data_.tile_size * data_.tex_size.xy()) :
                                    float2(1.0f);
  data_.main_view_extent = float2(extent);
  data_.main_view_extent_inv = 1.0f / float2(extent);
  /* Cull froxels strictly behind opaque HiZ only when raster volume serves camera resolve
   * directly (not when PT secondary bounce rays sample the GPU froxel volume behind walls,
   * nor when NPR refraction / layered forward layers overwrite foreground depth before volume
   * compute). */
  data_.use_hiz_cull = (use_history && !inst_.path_tracing.needs_gpu_froxel_volume() &&
                        !inst_.pipelines.deferred.has_refraction_layers() &&
                        !inst_.pipelines.forward.layered_active() &&
                        !inst_.camera.is_panoramic() && !data_.use_diffusion) ?
                           1 :
                           0;

  const SceneEEVEE &settings = inst_.scene->eevee;
  const CameraData &camera = inst_.camera.data_get();
  const bool custom_range = settings.flag & SCE_EEVEE_VOLUME_CUSTOM_RANGE;
  float integration_start = custom_range ? settings.volumetric_start : camera.clip_near;
  float integration_end = custom_range ? settings.volumetric_end : camera.clip_far;
  if (inst_.path_tracing.needs_gpu_froxel_volume() && !this->use_raster_volume() &&
      !inst_.world.has_volume() && !inst_.camera.is_panoramic())
  {
    const float4x4 *capture_view = use_history ? nullptr : &main_view.viewmat();
    if (const auto bounds = inst_.pipelines.volume.object_integration_range(capture_view)) {
      integration_start = math::max(camera.clip_near, -bounds->max);
      integration_end = math::min(camera.clip_far, -bounds->min);
    }
  }
  if (!inst_.camera.is_camera_object() && inst_.camera.is_orthographic()) {
    integration_start = -integration_end;
  }
  if (!inst_.world.has_volume() && !inst_.camera.is_panoramic()) {
    const float4x4 *capture_view = use_history ? nullptr : &main_view.viewmat();
    if (const auto bounds = inst_.pipelines.volume.object_integration_range(capture_view)) {
      integration_start = math::max(integration_start, -bounds->max);
      integration_end = math::min(integration_end, -bounds->min);
    }
  }
  const float start = -math::max(integration_start, camera.clip_near);
  const float end = math::min(-math::min(integration_end, camera.clip_far),
                              start - math::max(1e-6f, math::abs(start) * 1e-6f));
  data_.depth_near = start;
  data_.view_z_end = end;
  if (main_view.is_persp()) {
    const float distribution = 4.0f * math::max(1.0f - settings.volumetric_sample_distribution, 1e-2f);
    data_.depth_far = (exp2(1.0f / distribution) - 1.0f) / (end - start);
    data_.depth_distribution = distribution;
  }
  else {
    data_.depth_far = end;
    data_.depth_distribution = 0.0f;
  }

  if (!inst_.is_image_render) {
    data_.hwrt_shadow_samples = 1;
  }
  else if (inst_.sampling.is_decoupled_coverage_active()) {
    data_.hwrt_shadow_samples = 4;
  }
  else if (inst_.path_tracing.sequence_render_active() &&
           inst_.sampling.kept_sample_count() <= 4)
  {
    data_.hwrt_shadow_samples = 4;
  }
  else {
    data_.hwrt_shadow_samples = 2;
  }

  if (use_history) {
    /* Number of frame to consider for blending with exponential (infinite) average. */
    int exponential_frame_count = 16;
    const bool seq_volume_history = inst_.sequence.volume_history_enabled() && !use_detail_ &&
                                    !inst_.camera.is_panoramic();
    if (seq_volume_history) {
      exponential_frame_count = 8;
    }
    else if (inst_.is_image_render ||
             (use_detail_ && !inst_.sampling.interactive_mode() && !inst_.is_navigating))
    {
      exponential_frame_count = 0;
    }
    else if (!use_reprojection_ || inst_.camera.is_panoramic()) {
      /* No re-projection if TAA is disabled. */
      exponential_frame_count = 0;
    }
    else if (data_.use_hybrid && (inst_.is_playback || inst_.is_transforming)) {
      exponential_frame_count = 0;
    }
    else if (inst_.is_playback) {
      /* For now, we assume we want responsiveness for volume animation.
       * But this makes general animation inside uniform volumes less stable.
       * When we introduce updated volume tagging, we will be able to increase this for general
       * playback. */
      exponential_frame_count = 3;
    }
    else if (inst_.is_transforming) {
      /* Improve responsiveness of volume if we are transforming objects. */
      /* TODO(fclem): This is too general as it will be triggered even for non volume object.
       * Instead, we should tag which areas of the volume that need increased responsiveness. */
      exponential_frame_count = 3;
    }
    else if (inst_.is_navigating) {
      /* Navigation is usually smooth because of the re-projection but we can get ghosting
       * artifacts on lights because of voxels stretched in Z or anisotropy. */
      exponential_frame_count = 8;
    }
    else if (viewport_sampling_is_reset_) {
      /* If we are not falling in any cases above, this usually means there is a scene or object
       * parameter update. Reset accumulation completely. */
      exponential_frame_count = 0;
    }

    if (data_.use_hybrid && inst_.discard_viewport_history()) {
      valid_history_ = false;
    }
    if (!valid_history_) {
      history_frame_count_ = 0;
    }
    /* Interactive mode accumulate samples using exponential average.
     * We still reuse the history when we go into static mode.
     * However, using re-projection for static mode will show the precision limit of RG11B10 format.
     * So we clamp it to the exponential frame count in any case. */
    history_frame_count_ = math::min(history_frame_count_, exponential_frame_count);

    /* In interactive mode, use exponential average (fixed ratio).
     * For static / render mode use simple average (moving ratio). */
    float history_opacity = history_frame_count_ / (history_frame_count_ + 1.0f);
    if (seq_volume_history && inst_.sampling.kept_sample_count() > 1 &&
        !inst_.sampling.is_decoupled_coverage_active() && !inst_.sequence.volume_reuse_active())
    {
      const float kept = float(std::max<uint64_t>(1, inst_.sampling.kept_sample_count()));
      history_opacity = powf(history_opacity, 1.0f / kept);
    }

    /* Setting opacity to 0.0 will bypass any sampling of history buffer.
     * Allowing us to skip the 3D texture clear. */
    data_.history_opacity = (valid_history_) ? history_opacity : 0.0f;
  }
  else {
    data_.history_opacity = 0.0f;
  }

  float left, right, bottom, top, near, far;
  projmat_dimensions(main_view.winmat().ptr(), &left, &right, &bottom, &top, &near, &far);

  /* Just like up-sampling matrix computation, we have to be careful to where to put the bounds of
   * our froxel volume so that a 2D pixel covers exactly the number of pixel in a tile. */
  float2 render_size = float2(right - left, top - bottom);
  float2 volume_size = render_size / data_.coord_scale;
  /* Change to the padded extends. */
  right = left + volume_size.x;
  top = bottom + volume_size.y;

  float4x4 winmat_infinite, winmat_finite;
  /* Create an infinite projection matrix to avoid far clipping plane clipping the object. This
   * way, surfaces that are further away than the far clip plane will still be voxelized. */
  winmat_infinite = main_view.is_persp() ?
                        math::projection::perspective_infinite(left, right, bottom, top, near) :
                        math::projection::orthographic_infinite(left, right, bottom, top, near);
  /* We still need a bounded projection matrix to get correct froxel location. */
  winmat_finite = main_view.is_persp() ?
                      math::projection::perspective(left, right, bottom, top, near, far) :
                      math::projection::orthographic(left, right, bottom, top, near, far);
  /* Save non-jittered finite matrix for re-projection. */
  data_.winmat_stable = winmat_finite;
  data_.wininv_stable = math::invert(winmat_finite);

  /* Anti-Aliasing / Super-Sampling jitter. */
  float2 jitter = inst_.sampling.rng_2d_get(SAMPLING_VOLUME_U);
  /* Wrap to keep first sample centered (0,0) and scale to convert to NDC. */
  jitter = math::fract(jitter + 0.5f) * 2.0f - 1.0f;
  /* Convert to pixel size. */
  jitter *= use_detail_ ? 1.0f / float2(detail_size_.xy()) : float2(data_.inv_tex_size.xy());
  /* Apply jitter to both matrices. */
  winmat_infinite = math::projection::translate(winmat_infinite, jitter);
  winmat_finite = math::projection::translate(winmat_finite, jitter);

  data_.winmat_finite = winmat_finite;
  data_.wininv_finite = math::invert(winmat_finite);

  /* Compute re-projection matrix. */
  data_.curr_view_to_past_view = history_viewmat_ * main_view.viewinv();

  volume_view.sync(main_view.viewmat(), winmat_infinite);
}

void VolumeModule::draw_prepass(View &main_view)
{
  if (!enabled_) {
    return;
  }

  GPU_debug_group_begin("Volumes");
  occupancy_fb_.bind();
  inst_.pipelines.world_volume.render(main_view);

  /* TODO(fclem): The infinite projection matrix makes the culling test unreliable (see #115595).
   * We need custom culling for these but that's not implemented yet. */
  volume_view.visibility_test(false);

  if (!current_objects_.is_empty()) {
    inst_.pipelines.volume.render(volume_view, occupancy_tx_);
  }
  GPU_debug_group_end();
}

void VolumeModule::draw_detail(View &main_view)
{
  gpu::FrameBuffer *previous_fb = GPU_framebuffer_active_get();
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  data_.tex_size = detail_size_;
  data_.inv_tex_size = 1.0f / float3(detail_size_);
  properties.occupancy_tx_ = detail_occupancy_tx_;
  occupancy.occupancy_tx_ = detail_occupancy_tx_;
  if (detail_slab_depth_ > 0) {
    properties.scattering_tx_ = detail_scattering_tx_;
    properties.extinction_tx_ = detail_extinction_tx_;
    properties.emission_tx_ = detail_emission_tx_;
    properties.phase_tx_ = detail_phase_tx_;
    properties.phase_weight_tx_ = detail_phase_weight_tx_;
    for (int depth = 0; depth < detail_size_.z; depth += detail_slab_depth_) {
      data_.detail_begin = depth;
      inst_.uniform_data.data.push_update();
      GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_UPDATE);
      detail_fb_.bind();
      inst_.pipelines.world_volume.render(main_view);
      inst_.pipelines.volume.render(volume_view, detail_occupancy_tx_);
      const int3 slab_size(detail_size_.xy(), std::min(detail_slab_depth_, detail_size_.z - depth));
      if (use_hardware_shadows()) {
        inst_.raytracing.submit_volume_scatter_pass(main_view, detail_scatter_ps_, slab_size, depth);
      }
      else {
        inst_.lights.submit_volume_scatter(main_view, detail_scatter_ps_, slab_size, depth);
      }
    }
    data_.detail_begin = -1;
    inst_.uniform_data.data.push_update();
    properties.phase_tx_ = prop_phase_tx_;
    properties.phase_weight_tx_ = prop_phase_weight_tx_;
  }
  else {
    inst_.uniform_data.data.push_update();
    properties.direct_tx_ = scatter_result_tx_;
    properties.indirect_tx_ = extinction_result_tx_;
    properties.light_weight_tx_ = prop_phase_weight_tx_;
    properties.multiple_tx_ = prop_emission_tx_;
    properties.emission_tx_ = prop_scattering_tx_;
    properties.scattering_tx_ = integrated_scatter_result_tx_;
    properties.extinction_tx_ = integrated_transmit_result_tx_;
    detail_fb_.bind();
    inst_.pipelines.world_volume.render(main_view);
    inst_.pipelines.volume.render(volume_view, detail_occupancy_tx_);
  }
  properties.scattering_tx_ = prop_scattering_tx_;
  properties.extinction_tx_ = prop_extinction_tx_;
  properties.emission_tx_ = prop_emission_tx_;
  properties.multiple_tx_ = dummy_scatter_tx_;
  properties.occupancy_tx_ = occupancy_tx_;
  occupancy.occupancy_tx_ = occupancy_tx_;
  properties.direct_tx_ = dummy_scatter_tx_;
  properties.indirect_tx_ = dummy_scatter_tx_;
  properties.light_weight_tx_ = dummy_transmit_tx_;
  GPU_framebuffer_bind(previous_fb);
}

void VolumeModule::draw_compute(View &main_view, int2 extent)
{
  if (!enabled_) {
    return;
  }
  ScopedTelemetrySample compute_sample(inst_.telemetry, TelemetryStageId::MainVolumeCompute);

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainVolumeComputeSetup);
    if (inst_.pipelines.deferred.is_empty()) {
      /* This assume the volume are computed after deferred passes. This is needed to avoid broken
       * lighting and shadowing as the lights are not setup otherwise (see #121971). */
      inst_.hiz_buffer.swap_layer();
      inst_.hiz_buffer.update();
      inst_.volume_probes.set_view(main_view);
      inst_.sphere_probes.set_view(main_view);
      if (!inst_.path_tracing.enabled()) {
        inst_.shadows.render(main_view, extent);
      }
    }
    inst_.lights.eval_uniform_light_shaders(main_view);

    if (use_history_) {
      scatter_tx_.swap();
      extinction_tx_.swap();
      compute_resources_select(true);
    }
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainVolumeScatter);
    if (use_lights_) {
      if (use_hardware_shadows()) {
        inst_.shadows.log_consumer(main_view, "volume", "ray_visibility");
        inst_.raytracing.submit_volume_scatter_pass(main_view, scatter_ps_, data_.lighting_size);
      }
      else {
        inst_.lights.submit_volume_scatter(main_view, scatter_ps_, data_.lighting_size);
      }
    }
    else {
      inst_.manager->submit(scatter_ps_, main_view);
    }
    if (data_.use_diffusion) {
      inst_.manager->submit(diffusion_ps_, main_view);
    }
    if (use_lights_ && !use_detail_) {
      inst_.manager->submit(scatter_filter_ps_, main_view);
    }
  }
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainVolumeIntegration);
    if (use_detail_) {
      draw_detail(main_view);
    }
    inst_.manager->submit(integration_ps_, main_view);
  }
  /* NPR deferred passes sample the integrated images before the final volume resolve. */
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  if (use_history_) {
    /* Copy history data. Auxiliary captures deliberately leave the main-view history untouched. */
    history_viewmat_ = main_view.viewmat();
    data_.history_depth_near = data_.depth_near;
    data_.history_depth_far = data_.depth_far;
    data_.history_depth_distribution = data_.depth_distribution;
    data_.history_winmat_stable = data_.winmat_stable;
    valid_history_ = true;
    const bool seq_vol_first_sample =
        !(inst_.sequence.volume_history_enabled() && !use_detail_ &&
          !inst_.camera.is_panoramic()) ||
        (inst_.sampling.sample_index() == inst_.sampling.discard_count() + 1);
    if (seq_vol_first_sample && !inst_.sequence.should_discard_film_sample()) {
      history_frame_count_ += 1;
    }
    if (!use_detail_ && inst_.sampling.is_lighting_sample() &&
        !inst_.sequence.should_discard_film_sample())
    {
      frame_compute_valid_ = true;
      inst_.sequence.mark_volume_captured();
    }
  }
}

void VolumeModule::draw_resolve(View &view)
{
  if (!enabled_) {
    return;
  }
  ScopedTelemetrySample resolve_sample(inst_.telemetry, TelemetryStageId::MainVolumeResolve);

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainVolumeResolveHiZUpdate);
    inst_.hiz_buffer.update();
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainVolumeResolveComposite);
    resolve_fb_.ensure(GPU_ATTACHMENT_NONE,
                       GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.combined_tx));
    resolve_fb_.bind();
    inst_.manager->submit(resolve_ps_, view);
  }
}

}  // namespace blender::eevee
