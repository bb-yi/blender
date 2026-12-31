/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Random number generator, contains persistent state and sample count logic.
 */

#pragma once

#include "BLI_vector.hh"
#include "DNA_scene_types.h"

#include "eevee_sampling_shared.hh"
#include "eevee_uniform_shared.hh"

namespace blender::eevee {

class Instance;

using SamplingDataBuf = draw::StorageBuffer<SamplingData>;

struct RenderSamplingPlan {
  int shutter_steps = 1;
  int coverage_samples = 1;
  int lighting_evaluations = 1;
  int paths_per_evaluation = 1;
  int warmup_iterations = 0;
  int discarded_iterations = 0;
  bool decoupled_coverage = false;
  bool physical_lens = false;
};

class Sampling {
 private:
  Instance &inst_;

  /* Number of samples in the first ring of jittered depth of field. */
  static constexpr uint64_t dof_web_density_ = 6;
  /* High number of sample for viewport infinite rendering. */
  static constexpr uint64_t infinite_sample_count_ = 0xFFFFFFu;
  /* During interactive rendering, loop over the first few samples. */
  static constexpr uint64_t interactive_sample_aa_ = 8;
  static constexpr uint64_t interactive_sample_raytrace_ = 32;
  static constexpr uint64_t interactive_sample_volume_ = 32;
  static constexpr uint64_t interactive_sample_max_ = interactive_sample_aa_ *
                                                      interactive_sample_raytrace_ *
                                                      interactive_sample_volume_;
  static constexpr float unclamped_max = 1e20;

  /** 0 based current sample. Might not increase sequentially in viewport. */
  uint64_t sample_ = 0;
  /** Exposure budget, independent of the discarded prefix at the first shutter time. */
  uint64_t sample_count_ = 64;
  uint64_t discard_count_ = 0;
  /** Cross-frame progressive RNG offset for continuous animation sequences. */
  uint64_t sequence_sample_offset_ = 0;
  /** Number of ring in the web pattern of the jittered Depth of Field. */
  uint64_t dof_ring_count_ = 0;
  /** Number of samples in the web pattern of the jittered Depth of Field. */
  uint64_t dof_sample_count_ = 1;
  /** Motion blur steps. */
  uint64_t motion_blur_steps_ = 1;
  RenderSamplingPlan plan_;
  /** Automatic offline PT sub-samples per denoised Film frame (1 when unused). */
  int auto_pt_spp_ = 1;
  /** Original sample count saved before auto_pt_spp_ halving (restored if AUTO falls back to NRD). */
  uint64_t pre_auto_spp_sample_count_ = 0;
  /** Increases if the view and the scene is static. Does increase sequentially. */
  int64_t viewport_sample_ = 0;
  /** Tag to reset sampling for the next sample. */
  bool reset_ = false;
  /**
   * Switch between interactive and static accumulation.
   * In interactive mode, image stability is prioritized over quality.
   */
  bool interactive_mode_ = false;
  /**
   * Sample count after which we use the static accumulation.
   * Interactive sampling from sample 0 to (interactive_mode_threshold - 1).
   * Accumulation sampling from sample interactive_mode_threshold to sample_count_.
   */
  static constexpr int interactive_mode_threshold = 3;
  /**
   * Limits the render time. Zero disables the limit.
   */
  float time_limit_ = 0.0f;
  float start_render_time_ = 0.0f;
  float current_time_ = 0.0f;
  /**
   * For overwriting pixel jitter sample position.
   */
  bool use_custom_pixel_jitter_sample_ = false;
  float2 custom_pixel_jitter_sample_ = {};

  SamplingDataBuf data_ = {"SamplingDataBuf"};

  ClampData &clamp_data_;

  bool check_time_limit_reached() const;

 public:
  Sampling(Instance &inst, ClampData &clamp_data) : inst_(inst), clamp_data_(clamp_data) {};
  ~Sampling() {};

  void init(const Scene *scene, int viewport_pixel_size = 0);
  void init(const Object &probe_object);
  void end_sync();
  void step();

  /* Viewport Only: Function to call to notify something in the scene changed.
   * This will reset accumulation. Do not call after end_sync() or during sample rendering. */
  void reset();

  /** Discard all samples of a failed offline SR frame before a native retry. */
  void restart_render()
  {
    sample_ = 0;
    viewport_sample_ = 0;
    reset_ = true;
  }

  /** Split an offline single-step budget into equal shutter intervals. */
  int split_motion_blur_steps(const bool sequence)
  {
    BLI_assert(motion_blur_steps_ == 1 && dof_sample_count_ > 0);
    /* A fixed-budget sequence uses a centered lens pattern at each shutter time.
     * Other renders use complete rings, with at least four samples per interval. */
    const uint64_t samples_per_step = sequence ? 2 : 4;
    const uint64_t lens_period = sequence ? 1 : dof_sample_count_;
    for (int steps = sequence ? 2 : 8; steps > 1; steps--) {
      if (sample_count_ >= steps * samples_per_step && sample_count_ % (steps * lens_period) == 0) {
        motion_blur_steps_ = steps;
        plan_.shutter_steps = steps;
        if (sequence && dof_ring_count_ > 0) {
          dof_sample_count_ = samples_per_shutter_step();
          dof_ring_count_ = sampling_web_ring_count_get(dof_web_density_, dof_sample_count_);
        }
        return steps;
      }
    }
    return 1;
  }

  uint64_t samples_per_shutter_step() const
  {
    return sample_count_ / motion_blur_steps_;
  }

  bool has_multiple_shutter_steps() const
  {
    return motion_blur_steps_ > 1;
  }

  int motion_blur_steps_get() const
  {
    return int(motion_blur_steps_);
  }

  int auto_pt_spp() const
  {
    return auto_pt_spp_;
  }

  void set_discard_count(uint64_t count)
  {
    discard_count_ = count;
  }

  uint64_t discard_count() const
  {
    return discard_count_;
  }

  void set_sequence_sample_offset(uint64_t offset)
  {
    sequence_sample_offset_ = offset;
  }

  uint64_t sequence_sample_offset() const
  {
    return sequence_sample_offset_;
  }

  /** Cross-frame RNG index for noise dimensions; equals sample_ outside sequences. */
  uint64_t rng_sample_index() const;

  uint64_t kept_sample_count() const
  {
    return sample_count_;
  }

  const RenderSamplingPlan &plan() const
  {
    return plan_;
  }

  bool is_decoupled_coverage_active() const
  {
    return plan_.decoupled_coverage;
  }

  bool is_lighting_sample() const
  {
    if (!plan_.decoupled_coverage || sample_ == 0 || sample_ <= discard_count_) {
      return true;
    }
    const uint64_t kept_idx = sample_ - discard_count_ - 1;
    return (kept_idx % samples_per_shutter_step()) == 0;
  }

  bool is_coverage_reuse_sample() const
  {
    return plan_.decoupled_coverage && !is_lighting_sample();
  }

  uint64_t current_coverage_index() const
  {
    if (sample_ <= discard_count_) {
      return 0;
    }
    return (sample_ - discard_count_ - 1) % samples_per_shutter_step();
  }

  /* Viewport Only: true if an update happened in the scene and accumulation needs reset. */
  bool is_reset() const;

  template<typename PassType> void bind_resources(PassType &pass)
  {
    pass.bind_ssbo(SAMPLING_BUF_SLOT, &data_);
  }

  /* Returns a pseudo random number in [0..1] range. Each dimension are de-correlated.
   * WARNING: Don't use during init or sync,
   * results are only valid during render, after step() has been called. */
  float rng_get(eSamplingDimension dimension) const
  {
    return data_.dimensions[dimension];
  }

  /* Returns a pseudo random number in [0..1] range. Each dimension are de-correlated.
   * WARNING: Don't use during init or sync,
   * results are only valid during render, after step() has been called. */
  float2 rng_2d_get(eSamplingDimension starting_dimension) const
  {
    return *reinterpret_cast<const float2 *>(&data_.dimensions[starting_dimension]);
  }

  /* Returns a pseudo random number in [0..1] range. Each dimension are de-correlated.
   * WARNING: Don't use during init or sync,
   * results are only valid during render, after step() has been called. */
  float3 rng_3d_get(eSamplingDimension starting_dimension) const
  {
    return *reinterpret_cast<const float3 *>(&data_.dimensions[starting_dimension]);
  }

  /* Returns true if rendering has finished. */
  bool finished() const
  {
    return (sample_ >= sample_count()) || check_time_limit_reached();
  }

  /* Returns true if viewport smoothing and sampling has finished. */
  bool finished_viewport() const
  {
    return ((viewport_sample_ >= sample_count()) && !interactive_mode_) ||
           check_time_limit_reached();
  }

  /* Returns true if viewport renderer is in interactive mode and should use TAA. */
  bool interactive_mode() const
  {
    return interactive_mode_;
  }

  /* Total work, including the discarded prefix. */
  uint64_t sample_count() const
  {
    return sample_count_ + discard_count_;
  }

  /* 0 based current sample. Might not increase sequentially in viewport. */
  uint64_t sample_index() const
  {
    return sample_;
  }

  /* 0 based accumulation progress for the current viewport view. */
  uint64_t viewport_sample_index() const
  {
    return max_ii(viewport_sample_, 0);
  }

  /* Updates the current progress towards the time limit. Must be called after a sample has been
   * rendered and before `finished` or `finished_viewport` are called. */
  void update_time();

  /* Returns true if a custom pixel jitter sample position is set. */
  bool use_custom_pixel_jitter_sample() const
  {
    return use_custom_pixel_jitter_sample_;
  }

  bool use_clamp_direct() const
  {
    return clamp_data_.surface_direct != unclamped_max;
  }

  bool use_clamp_indirect() const
  {
    return clamp_data_.surface_indirect != unclamped_max;
  }

  bool use_direct_scale() const
  {
    return clamp_data_.direct_scale != 1.0f;
  }

  float direct_scale() const
  {
    return clamp_data_.direct_scale;
  }

  bool use_indirect_scale() const
  {
    return clamp_data_.indirect_scale != 1.0f;
  }

  float indirect_scale() const
  {
    return clamp_data_.indirect_scale;
  }

  /* Return true if we are starting a new motion blur step. We need to run sync again since
   * depsgraph was updated by MotionBlur::step(). */
  bool do_render_sync() const
  {
    if (sample_ <= discard_count_) {
      return sample_ == 0;
    }
    return (sample_ - discard_count_) % samples_per_shutter_step() == 0;
  }

  /**
   * Special ball distribution:
   * Point are distributed in a way that when they are orthogonally
   * projected into any plane, the resulting distribution is (close to)
   * a uniform disc distribution.
   * \a rand is 3 random float in the [0..1] range.
   * Returns point in a ball of radius 1 and centered on the origin.
   */
  static float3 sample_ball(const float3 &rand);

  /**
   * Uniform disc distribution.
   * \a rand is 2 random float in the [0..1] range.
   * Returns point in a disk of radius 1 and centered on the origin.
   */
  static float2 sample_disk(const float2 &rand);

  /**
   * Uniform hemisphere distribution.
   * \a rand is 2 random float in the [0..1] range.
   * Returns point on a Z positive hemisphere of radius 1 and centered on the origin.
   */
  static float3 sample_hemisphere(const float2 &rand);

  /**
   * Uniform sphere distribution.
   * \a rand is 2 random float in the [0..1] range.
   * Returns point on the sphere of radius 1 and centered on the origin.
   */
  static float3 sample_sphere(const float2 &rand);

  /**
   * Uniform disc distribution using Fibonacci spiral sampling.
   * \a rand is 2 random float in the [0..1] range.
   * Returns point in a disk of radius 1 and centered on the origin.
   */
  static float2 sample_spiral(const float2 &rand);

  /**
   * Special RNG for depth of field.
   * Returns \a radius and \a theta angle offset to apply to the web sampling pattern.
   */
  void dof_disk_sample_get(float *r_radius, float *r_theta) const;

  /**
   * Returns sample count inside the jittered depth of field web pattern.
   */
  uint64_t dof_ring_count_get() const
  {
    return dof_ring_count_;
  }

  /**
   * Returns sample count inside the jittered depth of field web pattern.
   */
  uint64_t dof_sample_count_get() const
  {
    return dof_sample_count_;
  }

  /* Cumulative Distribution Function Utils. */

  /**
   * Creates a discrete cumulative distribution function table from a given curvemapping.
   * Output cdf vector is expected to already be sized according to the wanted resolution.
   */
  static void cdf_from_curvemapping(const CurveMapping &curve, Vector<float> &cdf);
  /**
   * Inverts a cumulative distribution function.
   * Output vector is expected to already be sized according to the wanted resolution.
   */
  static void cdf_invert(Vector<float> &cdf, Vector<float> &inverted_cdf);
};

}  // namespace blender::eevee
