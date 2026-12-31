/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Random number generator, contains persistent state and sample count logic.
 */

#include "DNA_camera_types.h"
#include "RNA_access.hh"

#include "BKE_colortools.hh"
#include "BKE_scene.hh"

#include "BLI_rand.hh"
#include "BLI_rand_c.hh"
#include "BLI_time.hh"

#include "BLI_math_base.hh"
#include "BLI_math_base_safe.hh"

#include "eevee_instance.hh"
#include "eevee_sampling.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name Sampling
 * \{ */

void Sampling::init(const Scene *scene, const int viewport_pixel_size)
{
  const Scene *scene_ref = (scene != nullptr) ? scene : inst_.scene;
  const ViewLayer *view_layer = inst_.view_layer;

  /* Note: Cycles have different option for view layers sample overrides. The current behavior
   * matches the default `Use`, which simply override if non-zero. */
  const bool pt_enabled = inst_.path_tracing.enabled();
  const bool use_pt_custom = pt_enabled && scene_ref != nullptr &&
                             scene_ref->eevee.pathtracing_use_custom_samples != 0;
  const int pt_vp_samples = (scene_ref != nullptr &&
                             scene_ref->eevee.pathtracing_samples_initialized != 0) ?
                                scene_ref->eevee.pathtracing_viewport_samples :
                                16;
  const int pt_render_samples = math::max(
      1,
      (scene_ref != nullptr && scene_ref->eevee.pathtracing_samples_initialized != 0) ?
          scene_ref->eevee.pathtracing_render_samples :
          16);

  uint64_t render_sample_count = (view_layer != nullptr && view_layer->samples > 0) ?
                                     view_layer->samples :
                                     (use_pt_custom ? uint64_t(pt_render_samples) :
                                                      ((scene_ref != nullptr) ?
                                                           uint64_t(scene_ref->eevee.taa_render_samples) :
                                                           1));

  sample_count_ = (inst_.is_viewport() && scene_ref != nullptr) ?
                      (use_pt_custom ? uint64_t(math::max(0, pt_vp_samples)) :
                                       uint64_t(scene_ref->eevee.taa_samples)) :
                      render_sample_count;
  time_limit_ = scene->eevee.time_limit;
  if (inst_.is_viewport() && !inst_.is_image_render && inst_.path_tracing.realtime_1spp()) {
    sample_count_ = infinite_sample_count_;
  }

  if (inst_.is_image_render) {
    sample_count_ = math::max(uint64_t(1), sample_count_);
  }

  if (sample_count_ == 0) {
    BLI_assert(inst_.is_viewport());
    sample_count_ = infinite_sample_count_;
  }

  if (inst_.is_viewport()) {
    /* Film can override this after SR is actually available. Keep native pixel coverage before
     * DOF ring rounding, including when a requested SR mode falls back to native rendering. */
    const int pixel_size = viewport_pixel_size > 0 ?
                               viewport_pixel_size :
                               BKE_render_preview_pixel_size(&inst_.scene->r);
    if (pixel_size > 1) {
      sample_count_ = max_ii(sample_count_, square_i(pixel_size));
    }
  }

  motion_blur_steps_ = !inst_.is_viewport() && inst_.motion_blur.is_requested() ?
                           scene_ref->eevee.motion_blur_steps :
                           1;
  discard_count_ = 0;
  sequence_sample_offset_ = 0;
  auto_pt_spp_ = 1;
  pre_auto_spp_sample_count_ = 0;
  const bool sequence = inst_.path_tracing.sequence_render_active();
  if (sequence) {
    if (inst_.path_tracing.sequence_fast_1spp()) {
      motion_blur_steps_ = 1;
      sample_count_ = 1;
    }
    else {
      sample_count_ = std::clamp(scene_ref->eevee.pathtracing_seq_samples, 1, 4096);
    }
  }
  else if (inst_.sequence.screen_sequence_active() && scene_ref->eevee.raytracing_seq_samples > 0)
  {
    sample_count_ = std::clamp(scene_ref->eevee.raytracing_seq_samples, 1, 4096);
  }
  sample_count_ = divide_ceil_u(sample_count_, motion_blur_steps_);

  const Object *cam_ob = inst_.camera_eval_object != nullptr ?
                             inst_.camera_eval_object :
                             (scene_ref != nullptr ? scene_ref->camera : nullptr);
  const blender::Camera *cam_data = (cam_ob != nullptr && cam_ob->type == OB_CAMERA &&
                                     cam_ob->data != nullptr) ?
                                        id_cast<const blender::Camera *>(cam_ob->data) :
                                        nullptr;
  const bool has_cam_dof = (cam_data != nullptr &&
                            (cam_data->dof.flag & CAM_DOF_ENABLED) != 0 &&
                            cam_data->type != CAM_PANO);
  const bool explicit_dof_jitter = scene_ref != nullptr &&
                                   ((scene_ref->eevee.flag & SCE_EEVEE_DOF_JITTER) != 0);
  const bool motion_blur_requested = !inst_.is_viewport() && inst_.motion_blur.is_requested();
  const bool preserve_pt_camera_samples = !explicit_dof_jitter && pt_enabled &&
                                          !inst_.is_viewport() && !inst_.is_dlss_guide_render &&
                                          scene_ref != nullptr &&
                                          scene_ref->eevee.pathtracing_cycles_alignment != 0 &&
                                          has_cam_dof && sample_count_ >= 4;
  const bool auto_pt_dof_jitter = preserve_pt_camera_samples &&
                                  scene_ref->eevee.pathtracing_preset ==
                                      PATHTRACING_EEVEE_PRESET_REFERENCE;
  const bool user_explicit_pt_spp = scene_ref != nullptr &&
                                    scene_ref->eevee.pathtracing_samples_initialized != 0 &&
                                    scene_ref->eevee.pathtracing_samples_per_pixel > 1;
  const int pt_channels = (scene_ref != nullptr &&
                           scene_ref->eevee.pathtracing_channels_initialized != 0) ?
                              scene_ref->eevee.pathtracing_channels :
                              15;
  const int pt_denoiser_pref = (scene_ref != nullptr &&
                                scene_ref->eevee.pathtracing_feature_initialized != 0) ?
                                   scene_ref->eevee.pathtracing_denoiser_backend :
                                   PATHTRACING_EEVEE_DENOISER_AUTO;
  const bool pt_denoise_on = (pt_channels & PATHTRACING_EEVEE_CHANNEL_DENOISE) != 0 &&
                             pt_denoiser_pref != PATHTRACING_EEVEE_DENOISER_NONE &&
                             std::getenv("EEVEE_PT_NO_NRD") == nullptr &&
                             !inst_.path_tracing.sequence_unbiased_final();
  /* Cap auto_pt_spp_ <= 2 at >= 32 spp (with motion_blur_steps_ == 1) so NRD/DLSS-RR/OIDN3/SHaRC
   * retain >= 16 temporal frames and >= 4 auto-split shutter intervals on moving stills while
   * giving static indoor scenes with R_MBLUR enabled 2x Frame-0 samples and faster offline NRD. */
  const bool pt_may_auto_spp = ELEM(pt_denoiser_pref,
                                    PATHTRACING_EEVEE_DENOISER_AUTO,
                                    PATHTRACING_EEVEE_DENOISER_DLSS_RR,
                                    PATHTRACING_EEVEE_DENOISER_OIDN3,
                                    PATHTRACING_EEVEE_DENOISER_NRD_SH);
  if (pt_enabled && !inst_.is_viewport() && !sequence && motion_blur_steps_ == 1 &&
      scene_ref != nullptr && pt_denoise_on && pt_may_auto_spp &&
      !explicit_dof_jitter && !preserve_pt_camera_samples &&
      scene_ref->eevee.pathtracing_preset != PATHTRACING_EEVEE_PRESET_REFERENCE &&
      scene_ref->eevee.pathtracing_debug_view == 0 && !inst_.path_tracing.realtime_1spp() &&
      !user_explicit_pt_spp)
  {
    if (sample_count_ >= 32) {
      auto_pt_spp_ = 2;
    }
    if (auto_pt_spp_ > 1) {
      pre_auto_spp_sample_count_ = sample_count_;
      sample_count_ = divide_ceil_u(sample_count_, uint64_t(auto_pt_spp_));
    }
  }

  if (explicit_dof_jitter) {
    if (sample_count_ == infinite_sample_count_) {
      /* Special case for viewport continuous rendering. We clamp to a max sample
       * to avoid the jittered dof never converging. */
      dof_ring_count_ = 6;
    }
    else {
      dof_ring_count_ = sampling_web_ring_count_get(dof_web_density_, sample_count_);
    }
    if (sequence ||
        (inst_.sequence.screen_sequence_active() && scene_ref->eevee.raytracing_seq_samples > 0))
    {
      dof_sample_count_ = sample_count_;
    }
    else {
      dof_sample_count_ = sampling_web_sample_count_get(dof_web_density_, dof_ring_count_);
      sample_count_ = divide_ceil_u(sample_count_, dof_sample_count_) * dof_sample_count_;
    }
  }
  else if (auto_pt_dof_jitter) {
    /* Preserve the exact sample budget without web-ring inflation. When single-step motion blur
     * may auto-split the shutter, keep a 4-sample lens period so split_motion_blur_steps() can
     * divide the shutter while dof_disk_sample_get() stratifies across all sample groups. */
    const bool may_auto_split_shutter = motion_blur_requested && !sequence &&
                                        motion_blur_steps_ == 1 &&
                                        scene_ref->eevee.time_limit <= 0.0f &&
                                        sample_count_ >= 8 && (sample_count_ % 4) == 0;
    dof_sample_count_ = may_auto_split_shutter ? 4 : sample_count_;
    dof_ring_count_ = math::max<uint64_t>(
        1, sampling_web_ring_count_get(dof_web_density_, dof_sample_count_));
  }
  else {
    dof_ring_count_ = 0;
    dof_sample_count_ = 1;
  }

  /* Each shutter time receives the same number of kept samples. */
  sample_count_ *= motion_blur_steps_;

  plan_ = {};
  plan_.shutter_steps = int(motion_blur_steps_);
  plan_.coverage_samples = int(sample_count_);
  plan_.lighting_evaluations = int(samples_per_shutter_step());
  plan_.physical_lens = dof_ring_count_ > 0;
  plan_.discarded_iterations = int(discard_count_);

  auto clamp_value_load = [](float value) { return (value > 0.0) ? value : unclamped_max; };

  clamp_data_.sun_threshold = clamp_value_load(inst_.world.sun_threshold());
  clamp_data_.surface_direct = clamp_value_load(
      scene_ref != nullptr ? scene_ref->eevee.clamp_surface_direct : 0.0f);
  clamp_data_.surface_indirect = clamp_value_load(
      scene_ref != nullptr ? scene_ref->eevee.clamp_surface_indirect : 0.0f);
  clamp_data_.volume_direct = clamp_value_load(
      scene_ref != nullptr ? scene_ref->eevee.clamp_volume_direct : 0.0f);
  clamp_data_.volume_indirect = clamp_value_load(
      scene_ref != nullptr ? scene_ref->eevee.clamp_volume_indirect : 0.0f);

  clamp_data_.direct_scale = (scene_ref != nullptr) ? scene_ref->eevee.direct_light_intensity : 1.0f;
  clamp_data_.indirect_scale = (scene_ref != nullptr) ? scene_ref->eevee.indirect_light_intensity :
                                                        1.0f;

  /* Options for overwriting pixel jitter sample position. */
  use_custom_pixel_jitter_sample_ = false;
  if (scene_ref != nullptr) {
    PointerRNA prop_scene = RNA_id_pointer_create(const_cast<ID *>(&scene_ref->id));
    blender::PropertyRNA *override_pixel_jitter_sample_prop = RNA_struct_find_property(
        &prop_scene, "[\"override_pixel_jitter_sample\"]");
    if (override_pixel_jitter_sample_prop) {
      const int array_length = RNA_property_array_length(&prop_scene,
                                                         override_pixel_jitter_sample_prop);
      if (array_length == 2) {
        RNA_property_float_get_array(
            &prop_scene, override_pixel_jitter_sample_prop, &custom_pixel_jitter_sample_[0]);
        use_custom_pixel_jitter_sample_ = true;
      }
      else if (array_length != 0) {
        printf("%s: scene.custom_pixel_jitter_sample length is not 0 or 2.\n", __func__);
      }
    }
  }

  if (!inst_.is_viewport()) {
    start_render_time_ = BLI_time_now_seconds();
  }
}

void Sampling::init(const Object &probe_object)
{
  BLI_assert(inst_.is_baking());
  const blender::LightProbe &lightprobe = DRW_object_get_data_for_drawing<blender::LightProbe>(
      probe_object);

  sample_count_ = max_ii(1, lightprobe.grid_bake_samples);
  discard_count_ = 0;
  auto_pt_spp_ = 1;
  pre_auto_spp_sample_count_ = 0;
  sample_ = 0;
  start_render_time_ = BLI_time_now_seconds();
}

void Sampling::end_sync()
{
  if (auto_pt_spp_ > 1 && pre_auto_spp_sample_count_ > 0 && inst_.path_tracing.enabled() &&
      (!inst_.path_tracing.denoise_enabled() || dof_ring_count_ > 0 ||
       inst_.pipelines.needs_pt_global_components) &&
      motion_blur_steps_ == 1)
  {
    sample_count_ = pre_auto_spp_sample_count_;
    auto_pt_spp_ = 1;
    pre_auto_spp_sample_count_ = 0;
  }

  const Scene *scene_ref = inst_.scene;
  const uint64_t per_step = samples_per_shutter_step();
  const bool decouple = !inst_.is_viewport() && inst_.is_image_render &&
                        inst_.path_tracing.enabled() &&
                        inst_.path_tracing.sequence_render_active() &&
                        !inst_.path_tracing.sequence_unbiased_final() &&
                        !inst_.path_tracing.sequence_fast_1spp() &&
                        inst_.path_tracing.denoise_enabled() &&
                        !inst_.path_tracing.debug_view_active() && scene_ref != nullptr &&
                        scene_ref->eevee.pathtracing_preset != PATHTRACING_EEVEE_PRESET_REFERENCE &&
                        !inst_.camera.is_panoramic() && dof_ring_count_ == 0 && per_step > 1 &&
                        inst_.path_tracing.can_decouple_coverage();
  plan_.shutter_steps = int(motion_blur_steps_);
  plan_.coverage_samples = int(sample_count_);
  plan_.physical_lens = dof_ring_count_ > 0;
  plan_.discarded_iterations = int(discard_count_);
  plan_.decoupled_coverage = decouple;
  plan_.lighting_evaluations = decouple ? 1 : int(per_step);
  if (decouple) {
    if (const char *env_paths = std::getenv("EEVEE_PT_DECOUPLED_PATHS")) {
      plan_.paths_per_evaluation = std::clamp(std::atoi(env_paths), 1, 16);
    }
    else if (scene_ref->eevee.pathtracing_samples_initialized != 0 &&
             scene_ref->eevee.pathtracing_samples_per_pixel > 1)
    {
      plan_.paths_per_evaluation = std::clamp(
          scene_ref->eevee.pathtracing_samples_per_pixel, 1, 16);
    }
    else {
      plan_.paths_per_evaluation = (per_step >= 4) ? 2 : 1;
    }
  }
  else {
    plan_.paths_per_evaluation = 1;
  }

  if (reset_) {
    viewport_sample_ = 0;
    start_render_time_ = BLI_time_now_seconds();
  }

  if (inst_.is_viewport()) {
    interactive_mode_ = viewport_sample_ < interactive_mode_threshold;

    bool interactive_mode_disabled = (inst_.scene->eevee.flag & SCE_EEVEE_TAA_REPROJECTION) == 0 ||
                                     inst_.is_viewport_image_render;
    if (interactive_mode_disabled) {
      interactive_mode_ = false;
      sample_ = viewport_sample_;
    }
    else if (interactive_mode_) {
      int interactive_sample_count = interactive_sample_max_;

      if (viewport_sample_ < interactive_sample_count) {
        /* Loop over the same starting samples. */
        sample_ = sample_ % interactive_sample_count;
      }
      else {
        /* Break out of the loop and resume normal pattern. */
        sample_ = interactive_sample_count;
      }
    }
  }
}

void Sampling::update_time()
{
  if (time_limit_ > 0.0f) {
    current_time_ = BLI_time_now_seconds();
  }
}

bool Sampling::check_time_limit_reached() const
{
  const bool has_kept_sample = inst_.is_viewport() ? (sample_ > 0 && viewport_sample_ > 0) :
                                                     (sample_ > discard_count_);
  if (time_limit_ > 0.0f && has_kept_sample) {
    if (current_time_ - start_render_time_ >= time_limit_) {
      return true;
    }
  }
  return false;
}

void Sampling::step()
{
  {
    /* Repeat the sequence for all pixels that are being up-scaled. */
    uint64_t sample_filter = ((inst_.sequence.screen_sequence_active() && inst_.dlss_sr.active()) ?
                                  rng_sample_index() :
                                  sample_) /
                             square_i(inst_.film.scaling_factor_get());
    if (interactive_mode()) {
      sample_filter = sample_filter % interactive_sample_aa_;
    }
    /* TODO(fclem) we could use some persistent states to speedup the computation. */
    double2 r, offset = {0, 0};
    if (use_custom_pixel_jitter_sample_) {
      r[0] = custom_pixel_jitter_sample_[0];
      r[1] = custom_pixel_jitter_sample_[1];
      data_.dimensions[SAMPLING_FILTER_U] = fractf(r[0] + 0.5f);
      data_.dimensions[SAMPLING_FILTER_V] = fractf(r[1] + 0.5f);
    }
    else {
      /* Using 2,3 primes as per UE4 Temporal AA presentation.
       * http://advances.realtimerendering.com/s2014/epic/TemporalAA.pptx (slide 14) */
      uint2 primes = {2, 3};
      BLI_halton_2d(primes, offset, sample_filter + 1, r);
      /* WORKAROUND: We offset the distribution to make the first sample (0,0). This way, we are
       * assured that at least one of the samples inside the TAA rotation will match the one from
       * the draw manager. This makes sure overlays are correctly composited in static scene. */
      data_.dimensions[SAMPLING_FILTER_U] = fractf(r[0] + (1.0f / 2.0f));
      data_.dimensions[SAMPLING_FILTER_V] = fractf(r[1] + (2.0f / 3.0f));
    }
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_TIME] = r[0];
    data_.dimensions[SAMPLING_CLOSURE] = r[1];
    data_.dimensions[SAMPLING_RAYTRACE_X] = r[0];
  }
  const uint64_t rng_idx = rng_sample_index();
  {
    double3 r, offset = {0, 0, 0};
    uint3 primes = {5, 7, 3};
    BLI_halton_3d(primes, offset, sample_ + 1, r);
    data_.dimensions[SAMPLING_LENS_U] = r[0];
    data_.dimensions[SAMPLING_LENS_V] = r[1];
    /* Cross-frame decorrelated dimensions for Screen Tracing sequences. */
    double3 r_seq = r;
    if (rng_idx != sample_) {
      double3 seq_offset = {0, 0, 0};
      BLI_halton_3d(primes, seq_offset, rng_idx + 1, r_seq);
    }
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_LIGHTPROBE] = r_seq[0];
    data_.dimensions[SAMPLING_TRANSPARENCY] = r_seq[1];
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_AO_U] = r_seq[0];
    data_.dimensions[SAMPLING_AO_V] = r_seq[1];
    data_.dimensions[SAMPLING_AO_W] = r_seq[2];
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_CURVES_U] = r_seq[0];
  }
  {
    uint64_t sample_raytrace = rng_idx;
    if (interactive_mode()) {
      sample_raytrace = sample_ % interactive_sample_raytrace_;
    }
    /* Using leaped Halton sequence so we can reused the same primes as lens. */
    double3 r, offset = {0, 0, 0};
    uint64_t leap = 13;
    uint3 primes = {5, 7, 11};
    BLI_halton_3d(primes, offset, sample_raytrace * leap + 1, r);
    data_.dimensions[SAMPLING_SHADOW_U] = r[0];
    data_.dimensions[SAMPLING_SHADOW_V] = r[1];
    data_.dimensions[SAMPLING_SHADOW_W] = r[2];
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_RAYTRACE_U] = r[0];
    data_.dimensions[SAMPLING_RAYTRACE_V] = r[1];
    data_.dimensions[SAMPLING_RAYTRACE_W] = r[2];
  }
  {
    double3 r, offset = {0, 0, 0};
    uint3 primes = {2, 3, 5};
    BLI_halton_3d(primes, offset, rng_idx + 1, r);
    /* WORKAROUND: We offset the distribution to make the first sample (0,0,0). */
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_SHADOW_I] = fractf(r[0] + (1.0 / 2.0));
    data_.dimensions[SAMPLING_SHADOW_J] = fractf(r[1] + (2.0 / 3.0));
    data_.dimensions[SAMPLING_SHADOW_K] = fractf(r[2] + (4.0 / 5.0));
  }
  {
    uint64_t sample_volume = rng_idx;
    if (interactive_mode()) {
      sample_volume = sample_ % interactive_sample_volume_;
    }
    double3 r, offset = {0, 0, 0};
    uint3 primes = {2, 3, 5};
    BLI_halton_3d(primes, offset, sample_volume + 1, r);
    /* WORKAROUND: We offset the distribution to make the first sample (0,0,0). */
    data_.dimensions[SAMPLING_VOLUME_U] = fractf(r[0] + (1.0 / 2.0));
    data_.dimensions[SAMPLING_VOLUME_V] = fractf(r[1] + (2.0 / 3.0));
    data_.dimensions[SAMPLING_VOLUME_W] = fractf(r[2] + (4.0 / 5.0));
  }
  {
    /* Using leaped Halton sequence so we can reused the same primes. */
    double2 r, offset = {0, 0};
    uint64_t leap = 5;
    uint2 primes = {2, 3};
    BLI_halton_2d(primes, offset, rng_idx * leap + 1, r);
    data_.dimensions[SAMPLING_SHADOW_X] = r[0];
    data_.dimensions[SAMPLING_SHADOW_Y] = r[1];
    /* TODO de-correlate. */
    data_.dimensions[SAMPLING_SSS_U] = r[0];
    data_.dimensions[SAMPLING_SSS_V] = r[1];
  }
  {
    /* Separate sequence for G-buffer quantization dithering. */
    double3 r, offset = {0, 0, 0};
    uint3 primes = {11, 13, 17};
    BLI_halton_3d(primes, offset, rng_idx + 1, r);
    data_.dimensions[SAMPLING_GBUFFER_U] = r[0];
    data_.dimensions[SAMPLING_GBUFFER_V] = r[1];
    data_.dimensions[SAMPLING_GBUFFER_W] = r[2];
  }
  {
    /* Separate sequence for film accumulation buffer quantization dithering (see #129533). */
    double x, offset = 0;
    BLI_halton_1d(19, offset, sample_ + 1, &x);
    data_.dimensions[SAMPLING_FILM_U] = float(x);
  }
  {
    /* Separate sequence for panoramic film sample jittering. */
    double2 r, offset = {0, 0};
    uint64_t leap = 4;
    uint2 primes = {5, 7};
    BLI_halton_2d(primes, offset, sample_ * leap + 1, r);
    data_.dimensions[SAMPLING_PANORAMIC_U] = r[0];
    data_.dimensions[SAMPLING_PANORAMIC_V] = r[1];
  }

  for (int i : IndexRange(SAMPLING_DIMENSION_COUNT)) {
    /* These numbers are often fed to `sqrt`. Make sure their values are in the expected range. */
    BLI_assert(data_.dimensions[i] >= 0.0f);
    BLI_assert(data_.dimensions[i] < 1.0f);
    UNUSED_VARS_NDEBUG(i);
  }

  data_.sample_index = int(sample_);
  data_.sample_count = int(sample_count());

  data_.push_update();

  viewport_sample_++;
  sample_++;

  reset_ = false;
}

void Sampling::reset()
{
  BLI_assert(inst_.is_viewport());
  reset_ = true;
}

uint64_t Sampling::rng_sample_index() const
{
  return inst_.is_viewport() ? sample_ : (sample_ + sequence_sample_offset_);
}

bool Sampling::is_reset() const
{
  BLI_assert(inst_.is_viewport());
  return reset_;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Sampling patterns
 * \{ */

float3 Sampling::sample_ball(const float3 &rand)
{
  float3 sample;
  sample.z = rand.x * 2.0f - 1.0f; /* cos theta */

  float r = sqrtf(fmaxf(0.0f, 1.0f - square_f(sample.z))); /* sin theta */

  float omega = rand.y * 2.0f * M_PI;
  sample.x = r * cosf(omega);
  sample.y = r * sinf(omega);

  sample *= sqrtf(sqrtf(rand.z));
  return sample;
}

float2 Sampling::sample_disk(const float2 &rand)
{
  float omega = rand.y * 2.0f * M_PI;
  return sqrtf(rand.x) * float2(cosf(omega), sinf(omega));
}

float3 Sampling::sample_hemisphere(const float2 &rand)
{
  const float omega = rand.y * 2.0f * M_PI;
  const float cos_theta = rand.x;
  const float sin_theta = safe_sqrtf(1.0f - square_f(cos_theta));
  return float3(sin_theta * float2(cosf(omega), sinf(omega)), cos_theta);
}

float3 Sampling::sample_sphere(const float2 &rand)
{
  const float omega = rand.y * 2.0f * M_PI;
  const float cos_theta = rand.x * 2.0f - 1.0f;
  const float sin_theta = safe_sqrtf(1.0f - square_f(cos_theta));
  return float3(sin_theta * float2(cosf(omega), sinf(omega)), cos_theta);
}

float2 Sampling::sample_spiral(const float2 &rand)
{
  /* Fibonacci spiral. */
  float omega = 4.0f * M_PI * (1.0f + sqrtf(5.0f)) * rand.x;
  float r = sqrtf(rand.x);
  /* Random rotation. */
  omega += rand.y * 2.0f * M_PI;
  return r * float2(cosf(omega), sinf(omega));
}

void Sampling::dof_disk_sample_get(float *r_radius, float *r_theta) const
{
  if (dof_ring_count_ == 0) {
    *r_radius = *r_theta = 0.0f;
    return;
  }

  /* Keep the lens phase independent of any discarded warmup samples. */
  const int index = int(sample_ - 1 - (sample_ > discard_count_ ? discard_count_ : 0));
  const int count = int(dof_sample_count_);
  if (count != sampling_web_sample_count_get(dof_web_density_, dof_ring_count_)) {
    /* A partial ring can shift the center of the bokeh. Sample opposite pairs in
     * equal-area annuli, reserving the center for an odd budget. Rotate the pattern
     * between shutter intervals to cover the aperture even at two samples per time. */
    const int i = index % count;
    const bool center = (count & 1) && i == count - 1;
    const int group = index / count;
    const uint64_t phase_count = math::max(
        motion_blur_steps_, math::max<uint64_t>(1, sample_count_ / uint64_t(count)));
    const float phase = float(group) / float(phase_count);
    const float step = 0.5f * (std::sqrt(5.0f) - 1.0f);
    uint32_t bits = uint32_t(group);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    bits = (bits << 16u) | (bits >> 16u);
    const float vdc = float(bits) * 2.3283064365386963e-10f;
    const float r_sub = math::fract(vdc + 0.5f / float(phase_count));
    *r_radius = center ? 0.0f :
                         std::sqrt((float((i & ~1) + (count & 1)) + 2.0f * r_sub) / float(count));
    *r_theta = float(M_PI) * (math::fract(phase + step * float(i / 2)) + float(i & 1));
    return;
  }

  int s = index;
  int ring = 0;
  int ring_sample_count = 1;
  int ring_sample = 1;

  s = s * (dof_web_density_ - 1);
  s = s % dof_sample_count_;

  /* Choosing sample to we get faster convergence.
   * The issue here is that we cannot map a low discrepancy sequence to this sampling pattern
   * because the same sample could be chosen twice in relatively short intervals. */
  /* For now just use an ascending sequence with an offset. This gives us relatively quick
   * initial coverage and relatively high distance between samples. */
  /* TODO(@fclem) We can try to order samples based on a LDS into a table to avoid duplicates.
   * The drawback would be some memory consumption and initialize time. */
  int samples_passed = 1;
  while (s >= samples_passed) {
    ring++;
    ring_sample_count = ring * dof_web_density_;
    ring_sample = s - samples_passed;
    ring_sample = (ring_sample + 1) % ring_sample_count;
    samples_passed += ring_sample_count;
  }

  *r_radius = ring / float(dof_ring_count_);
  *r_theta = 2.0f * M_PI * ring_sample / float(ring_sample_count);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Cumulative Distribution Function (CDF)
 * \{ */

void Sampling::cdf_from_curvemapping(const CurveMapping &curve, Vector<float> &cdf)
{
  BLI_assert(cdf.size() > 1);
  cdf[0] = 0.0f;
  /* Actual CDF evaluation. */
  for (int u : IndexRange(cdf.size() - 1)) {
    float x = float(u + 1) / float(cdf.size() - 1);
    cdf[u + 1] = cdf[u] + BKE_curvemapping_evaluateF(&curve, 0, x);
  }
  /* Normalize the CDF. */
  for (int u : cdf.index_range()) {
    cdf[u] /= cdf.last();
  }
  /* Just to make sure. */
  cdf.last() = 1.0f;
}

void Sampling::cdf_invert(Vector<float> &cdf, Vector<float> &inverted_cdf)
{
  BLI_assert(cdf.first() == 0.0f && cdf.last() == 1.0f);
  for (int u : inverted_cdf.index_range()) {
    float x = clamp_f(u / float(inverted_cdf.size() - 1), 1e-5f, 1.0f - 1e-5f);
    for (int i : cdf.index_range().drop_front(1)) {
      if (cdf[i] >= x) {
        float t = (x - cdf[i]) / (cdf[i] - cdf[i - 1]);
        inverted_cdf[u] = (float(i) + t) / float(cdf.size() - 1);
        break;
      }
    }
  }
}

/** \} */

}  // namespace blender::eevee
