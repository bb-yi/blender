/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "BKE_colortools.hh"

#include "RE_engine.h"

#include "GPU_debug.hh"

#include "eevee_instance.hh"
#include "eevee_motion_blur.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name MotionBlurModule
 *
 * \{ */

bool MotionBlurModule::is_requested() const
{
  /* Do not blur the viewport while editing outside animation playback. */
  return !inst_.is_dlss_guide_render && (inst_.scene->r.mode & R_MBLUR) &&
         (inst_.is_image_render || inst_.is_playback) &&
         (inst_.view_layer->layflag & SCE_LAY_MOTION_BLUR);
}

void MotionBlurModule::init()
{
  const Scene *scene = inst_.scene;
  enabled_ = is_requested();
  time_restored_ = false;

  if (!enabled_) {
    motion_blur_fx_enabled_ = false;
    return;
  }

  initial_frame_ = scene->r.cfra;
  initial_subframe_ = scene->r.subframe;
  frame_time_ = initial_frame_ + initial_subframe_;
  shutter_position_ = scene->r.motion_blur_position;
  shutter_time_ = scene->r.motion_blur_shutter;

  data_.depth_scale = scene->eevee.motion_blur_depth_scale;
  motion_blur_fx_enabled_ = true; /* TODO(fclem): UI option. */

  /* Viewport stops here. We only do Post-FX motion blur. */
  if (inst_.is_viewport()) {
    enabled_ = false;
    return;
  }

  /* Without this there is the possibility of the curve table not being allocated. */
  BKE_curvemapping_changed(const_cast<CurveMapping *>(&scene->r.mblur_shutter_curve), false);

  Vector<float> cdf(CM_TABLE);
  Sampling::cdf_from_curvemapping(scene->r.mblur_shutter_curve, cdf);
  auto set_time_steps = [&](int steps) {
    time_steps_.resize(steps * 2 + 1);
    Sampling::cdf_invert(cdf, time_steps_);
    for (float &time : time_steps_) {
      time = this->shutter_time_to_scene_time(time);
    }
  };
  const int effective_steps = max_ii(1, inst_.sampling.motion_blur_steps_get());
  set_time_steps(effective_steps);

  /* Screen-space blur only knows the receiver's velocity. Sample moving shadows and
   * reflections at their own shutter times in aligned PT renders. Keep the scene's
   * explicit multi-step and time-limited schedules intact. */
  const bool sample_shutter = inst_.is_image_render && inst_.path_tracing.enabled() &&
                              scene->eevee.pathtracing_cycles_alignment &&
                              effective_steps == 1 && !inst_.path_tracing.sequence_fast_1spp() &&
                              shutter_time_ > 0.0f && scene->eevee.time_limit <= 0.0f &&
                              inst_.sampling.kept_sample_count() >= 4;

  step_id_ = 1;

  if (motion_blur_fx_enabled_) {
    /* A bit weird but we have to sync the first 2 steps here because the step()
     * function is only called after rendering a sample. */
    inst_.velocity.step_sync(STEP_PREVIOUS, time_steps_[0]);
    inst_.velocity.step_sync(STEP_NEXT, time_steps_[2]);
    if (sample_shutter && inst_.velocity.shutter_has_transform_motion()) {
      const int steps = inst_.sampling.split_motion_blur_steps(
          inst_.path_tracing.sequence_render_active());
      if (steps > 1) {
        /* The shutter opening is unchanged. Only replace the first interval's endpoint. */
        set_time_steps(steps);
        inst_.velocity.step_sync(STEP_NEXT, time_steps_[2]);
      }
    }
    /* Let the main sync loop handle the current step. */
  }
  inst_.set_time(time_steps_[1]);
}

void MotionBlurModule::restore_time()
{
  if (enabled_ && !time_restored_) {
    RE_engine_frame_set(inst_.render, initial_frame_, initial_subframe_);
    time_restored_ = true;
  }
}

void MotionBlurModule::step()
{
  if (!enabled_) {
    return;
  }

  if (inst_.sampling.finished()) {
    /* Restore original frame number. This is because the render pipeline expects it. */
    restore_time();
  }
  else if (inst_.sampling.do_render_sync()) {
    /* Time to change motion step. */
    BLI_assert(time_steps_.size() > step_id_ + 2);
    step_id_ += 2;

    if (motion_blur_fx_enabled_) {
      inst_.velocity.step_swap();
      inst_.velocity.step_sync(eVelocityStep::STEP_NEXT, time_steps_[step_id_ + 1]);
    }
    inst_.set_time(time_steps_[step_id_]);
    /* Offline SR has no inter-step motion vectors. Reuse history within one shutter time,
     * but never reproject samples from a different time with zero motion. */
    inst_.dlss_sr.invalidate();
  }
}

float MotionBlurModule::shutter_time_to_scene_time(float time)
{
  switch (shutter_position_) {
    case SCE_MB_START:
      /* No offset. */
      break;
    case SCE_MB_CENTER:
      time -= 0.5f;
      break;
    case SCE_MB_END:
      time -= 1.0;
      break;
    default:
      BLI_assert_msg(false, "Invalid motion blur position enum!");
      break;
  }
  time *= shutter_time_;
  time += frame_time_;
  return time;
}

void MotionBlurModule::sync()
{
  /* Disable motion blur in viewport when changing camera projection type.
   * Avoids really high velocities. */
  if (inst_.velocity.camera_changed_projection() ||
      (inst_.is_viewport() && (inst_.camera.overscan_changed() || inst_.camera.camera_changed())))
  {
    motion_blur_fx_enabled_ = false;
  }

  if (!motion_blur_fx_enabled_) {
    return;
  }

  sync_passes(inst_.render_buffers.vector_tx_format());
}

void MotionBlurModule::sync_passes(gpu::TextureFormat velocity_format)
{
  flatten_format_ = velocity_format;

  GPUSamplerState no_filter = GPUSamplerState::default_sampler();
  motion_blur_ps_.init();
  motion_blur_ps_.bind_resources(inst_.velocity);
  motion_blur_ps_.bind_resources(inst_.sampling);
  {
    /* Create max velocity tiles. */
    PassSimple::Sub &sub = motion_blur_ps_.sub("TilesFlatten");
    eShaderType shader = velocity_format == gpu::TextureFormat::SFLOAT_16_16 ?
                             MOTION_BLUR_TILE_FLATTEN_RG :
                             MOTION_BLUR_TILE_FLATTEN_RGBA;
    gpu::Shader *flatten = inst_.shaders.static_shader_get(shader);
    sub.specialize_constant(flatten, "use_extension", &use_extension_);
    sub.shader_set(flatten);
    sub.bind_texture("extension_tx", &extension_tx_);
    sub.bind_ubo("motion_blur_buf", data_);
    sub.bind_texture("depth_tx", &depth_tx_);
    sub.bind_image("velocity_img", &velocity_tx_);
    sub.bind_image("out_tiles_img", &tiles_tx_);
    sub.dispatch(&dispatch_flatten_size_);
    sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    /* Expand max velocity tiles by spreading them in their neighborhood. */
    PassSimple::Sub &sub = motion_blur_ps_.sub("TilesDilate");
    sub.shader_set(inst_.shaders.static_shader_get(MOTION_BLUR_TILE_DILATE));
    sub.bind_ssbo("tile_indirection_buf", tile_indirection_buf_);
    sub.bind_image("in_tiles_img", &tiles_tx_);
    sub.dispatch(&dispatch_dilate_size_);
    sub.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  {
    /* Do the motion blur gather algorithm. */
    PassSimple::Sub &sub = motion_blur_ps_.sub("ConvolveGather");
    gpu::Shader *gather = inst_.shaders.static_shader_get(MOTION_BLUR_GATHER);
    sub.specialize_constant(gather, "use_extension", &use_extension_);
    sub.shader_set(gather);
    sub.bind_texture("extension_tx", &extension_tx_);
    sub.bind_ubo("motion_blur_buf", data_);
    sub.bind_ssbo("tile_indirection_buf", tile_indirection_buf_);
    sub.bind_texture("depth_tx", &depth_tx_, no_filter);
    sub.bind_texture("velocity_tx", &velocity_tx_, no_filter);
    sub.bind_texture("in_color_tx", &input_color_tx_, no_filter);
    sub.bind_image("in_tiles_img", &tiles_tx_);
    sub.bind_image("out_color_img", &output_color_tx_);

    sub.dispatch(&dispatch_gather_size_);
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
}

void MotionBlurModule::render(View &view,
                              gpu::Texture **input_tx,
                              gpu::Texture **output_tx,
                              gpu::Texture *depth_tx,
                              gpu::Texture *velocity_tx)
{
  if (!motion_blur_fx_enabled_) {
    return;
  }

  /* Independent native outputs have their own coverage and velocity. */
  const auto &extension = inst_.render_buffers.extension_motion;
  use_extension_ = !depth_tx && !velocity_tx && extension.origin.x >= 0;
  extension_tx_ = extension.input;
  data_.extension_origin = extension.origin;
  depth_tx_ = (depth_tx != nullptr) ? depth_tx : inst_.render_buffers.depth_tx;
  velocity_tx_ = (velocity_tx != nullptr) ? velocity_tx : inst_.render_buffers.vector_tx;

  /* An independent native output may provide RGBA velocity while the viewport scene uses RG. */
  if (flatten_format_ != GPU_texture_format(velocity_tx_)) {
    sync_passes(GPU_texture_format(velocity_tx_));
  }

  int2 extent = {GPU_texture_width(depth_tx_), GPU_texture_height(depth_tx_)};
  int2 tiles_extent = math::divide_ceil(extent, int2(MOTION_BLUR_TILE_SIZE));

  if (inst_.is_viewport()) {
    float frame_delta_between_steps = fabsf(
        inst_.velocity.step_time_delta_get(STEP_PREVIOUS, STEP_CURRENT));
    /* Avoid highly disturbing blurs, during navigation with high shutter time. */
    if (frame_delta_between_steps > 0.0f && !inst_.is_navigating) {
      /* Rescale motion blur intensity to be shutter time relative and avoid long streak when we
       * have frame skipping. Always try to stick to what the render frame would look like.
       * For viewport, only previous motion is supported and always uses "Center on Frame" shutter
       * position. */
      data_.motion_scale = float2(0.5f, 0.5f) * float2(shutter_time_ / frame_delta_between_steps);
    }
    else {
      /* There is no time change. Motion only comes from viewport navigation and object transform.
       * Apply motion blur as smoothing and only blur towards last frame. */
      data_.motion_scale = float2(1.0f, 0.0f);

      if (was_navigating_ != inst_.is_navigating) {
        /* Special case for navigation events that only last for one frame (for instance mouse
         * scroll for zooming). For this case we have to wait for the next frame before enabling
         * the navigation motion blur. */
        was_navigating_ = inst_.is_navigating;
        return;
      }
    }
    was_navigating_ = inst_.is_navigating;
  }
  else {
    data_.motion_scale = float2(1.0f);
  }
  /* Second motion vector is stored inverted. */
  data_.motion_scale.y = -data_.motion_scale.y;
  data_.target_size_inv = 1.0f / float2(extent);

  if (inst_.camera.is_panoramic()) {
    float overscan = inst_.camera.data_get().panoramic_view_overscan;
    const float safety_factor = 0.7f;
    data_.motion_max_offset_px = (1.0f - 1.0f / overscan) * 0.5f * float(extent.x) * safety_factor;
  }
  else {
    data_.motion_max_offset_px = math::length(float2(extent));
  }

  data_.push_update();

  input_color_tx_ = *input_tx;
  output_color_tx_ = *output_tx;

  dispatch_flatten_size_ = int3(tiles_extent, 1);
  dispatch_dilate_size_ = int3(math::divide_ceil(tiles_extent, int2(MOTION_BLUR_GROUP_SIZE)), 1);
  dispatch_gather_size_ = int3(math::divide_ceil(extent, int2(MOTION_BLUR_GROUP_SIZE)), 1);

  GPU_debug_group_begin("Motion Blur");

  tiles_tx_.acquire_2d(tiles_extent, gpu::TextureFormat::SFLOAT_16_16_16_16);

  tile_indirection_buf_.clear_to_zero();

  inst_.manager->submit(motion_blur_ps_, view);

  tiles_tx_.release();

  GPU_debug_group_end();

  /* Swap buffers so that next effect has the right input. */
  *input_tx = output_color_tx_;
  *output_tx = input_color_tx_;
}

/** \} */

}  // namespace blender::eevee
