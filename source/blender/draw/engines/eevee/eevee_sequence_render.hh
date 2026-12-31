/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared offline animation sequence session, continuity, cut detection,
 * balanced subpixel jitter, and cross-frame history ownership for EEVEE
 * Path Tracing, Screen Tracing, and Probe rendering modes.
 */

#pragma once

#include <memory>
#include <string>

#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_raytrace_shared.hh"

namespace blender::eevee {

class Instance;
class VelocityModule;
class VolumeModule;
struct PathTracingHistory;
struct VolumePersistentHistory;
struct VelocityPersistentStep;
struct RayTraceBuffer;

enum class SequenceBackend {
  Screen,
  Probe,
  PathTracing,
};

enum class MotionRequirement {
  None,
  Previous,
  PreviousAndNext,
};

struct SequenceViewKey {
  uint32_t scene_uid = 0;
  std::string view_layer;
  std::string view;

  friend bool operator<(const SequenceViewKey &a, const SequenceViewKey &b)
  {
    if (a.scene_uid != b.scene_uid) {
      return a.scene_uid < b.scene_uid;
    }
    if (a.view_layer != b.view_layer) {
      return a.view_layer < b.view_layer;
    }
    return a.view < b.view;
  }

  friend bool operator==(const SequenceViewKey &a, const SequenceViewKey &b) = default;
};

struct SequenceFrameInfo {
  uint64_t sequence_id = 0;
  int frame = -1;
  float subframe = 0.0f;
  uint32_t camera_uid = 0;
  int camera_type = -1;
  SequenceBackend backend = SequenceBackend::Screen;
  int2 display_extent = int2(0);
  int2 film_extent = int2(0);
  int2 film_offset = int2(0);
  int2 render_extent = int2(0);
  bool motion_blur = false;
  bool seq_active = false;
};

struct ScreenDenoiseHistory {
  std::unique_ptr<draw::Texture> radiance_history_tx;
  std::unique_ptr<draw::Texture> variance_history_tx;
  std::unique_ptr<draw::Texture> signature_history_tx;
  std::unique_ptr<draw::Texture> tilemask_history_tx;
  float4x4 history_persmat = float4x4::identity();
  bool has_variance = false;
  bool has_signature = false;
  bool valid_history = false;

  void reset()
  {
    radiance_history_tx.reset();
    variance_history_tx.reset();
    signature_history_tx.reset();
    tilemask_history_tx.reset();
    history_persmat = float4x4::identity();
    has_variance = false;
    has_signature = false;
    valid_history = false;
  }
};

struct ScreenTracingHistory {
  std::unique_ptr<draw::Texture> radiance_feedback_tx;
  float4x4 feedback_persmat = float4x4::zero();
  ScreenDenoiseHistory closures[3];
  std::unique_ptr<draw::Texture> prev_depth_tx;
  std::unique_ptr<draw::Texture> fast_gi_history_tx[4];
  int2 fast_gi_extent = int2(0);
  int2 fast_gi_bias = int2(0);
  float4x4 fast_gi_persmat = float4x4::identity();
  float4x4 fast_gi_viewinv = float4x4::identity();
  bool fast_gi_valid = false;
  float2 prev_jitter = float2(0.0f);
  int2 extent = int2(0);
  bool valid = false;

  void reset()
  {
    radiance_feedback_tx.reset();
    feedback_persmat = float4x4::zero();
    for (ScreenDenoiseHistory &c : closures) {
      c.reset();
    }
    prev_depth_tx.reset();
    for (std::unique_ptr<draw::Texture> &tx : fast_gi_history_tx) {
      tx.reset();
    }
    fast_gi_extent = int2(0);
    fast_gi_bias = int2(0);
    fast_gi_persmat = float4x4::identity();
    fast_gi_viewinv = float4x4::identity();
    fast_gi_valid = false;
    prev_jitter = float2(0.0f);
    extent = int2(0);
    valid = false;
  }
};

struct SequenceTaaHistory {
  std::unique_ptr<draw::Texture> history_tx;
  std::unique_ptr<draw::Texture> outline_history_tx;
  int2 extent = int2(0);
  float2 prev_jitter = float2(0.0f);
  float4x4 prev_world_to_view = float4x4::identity();
  float4x4 prev_view_to_clip = float4x4::identity();
  bool has_prev = false;
  bool valid = false;

  void reset()
  {
    history_tx.reset();
    outline_history_tx.reset();
    extent = int2(0);
    prev_jitter = float2(0.0f);
    prev_world_to_view = float4x4::identity();
    prev_view_to_clip = float4x4::identity();
    has_prev = false;
    valid = false;
  }
};

/**
 * Stable per-view history entry stored in SequenceRenderSession.
 * Note: path_tracing pointer address MUST stay stable for the lifetime of this slot
 * because Vulkan NRD / DLSS-RR / OIDN3 key viewport sessions by `PathTracingHistory *`.
 */
struct SequenceViewHistory {
  bool committed = false;
  bool in_use = false;
  uint64_t last_used_tick = 0;
  SequenceFrameInfo last_frame;
  float4x4 prev_cam_viewinv = float4x4::identity();
  float3 prev_cam_pos = float3(0.0f);
  float3 prev_cam_forward = float3(0.0f, 0.0f, -1.0f);
  bool has_cam_pose = false;
  CameraData last_camera_data{};
  float last_camera_time = 0.0f;
  bool has_last_camera_data = false;
  uint64_t sequence_sample_counter = 0;
  std::unique_ptr<PathTracingHistory> path_tracing;
  std::unique_ptr<ScreenTracingHistory> screen;
  std::unique_ptr<VolumePersistentHistory> volume;
  std::unique_ptr<SequenceTaaHistory> taa;
  std::unique_ptr<VelocityPersistentStep> velocity;

  SequenceViewHistory();
  ~SequenceViewHistory();
};

class SequenceRenderModule {
 private:
  Instance &inst_;

  SequenceBackend backend_ = SequenceBackend::Screen;
  bool pt_seq_active_ = false;
  bool pt_seq_unbiased_ = false;
  bool screen_seq_active_ = false;
  bool has_anim_sequence_ = false;
  bool history_continuous_ = false;
  bool cut_detected_ = false;
  bool frame_active_ = false;
  bool frame_committed_ = false;
  bool screen_cross_frame_imported_ = false;
  bool depth_captured_this_frame_ = false;
  bool fast_gi_captured_this_frame_ = false;
  bool screen_closures_captured_this_frame_ = false;
  bool volume_captured_this_frame_ = false;
  uint64_t sequence_sample_offset_ = 0;

  SequenceViewHistory *slot_ = nullptr;
  SequenceFrameInfo current_frame_;
  std::unique_ptr<VolumePersistentHistory> pending_volume_history_;
  std::unique_ptr<ScreenTracingHistory> pending_screen_history_;

  draw::UniformBuffer<SequenceTaaData> taa_data_buf_{"SequenceTaaData"};
  draw::Texture taa_history_tx_{"SeqTaaHistory"};
  draw::Texture taa_outline_history_tx_{"SeqTaaOutlineHistory"};
  draw::Texture taa_scratch_tx_{"SeqTaaScratch"};
  draw::PassSimple taa_pass_{"Sequence.TAA"};
  draw::PassSimple taa_outline_pass_{"Sequence.TAAOutline"};
  bool taa_history_valid_ = false;
  bool taa_outline_history_valid_ = false;
  bool taa_has_prev_ = false;
  float2 taa_prev_jitter_ = float2(0.0f);
  float4x4 taa_prev_world_to_view_ = float4x4::identity();
  float4x4 taa_prev_view_to_clip_ = float4x4::identity();

  /* Save original camera pose for cut detection consistency on commit. */
  float4x4 current_cam_o2w() const;

 public:
  explicit SequenceRenderModule(Instance &inst);
  ~SequenceRenderModule();

  void init();
  void begin_frame(const char *view_name);
  void restart_current_frame_attempt();
  void refresh_after_native_retry();
  void invalidate_taa_history();
  void commit_frame();
  void abort_frame();

  SequenceBackend backend() const
  {
    return backend_;
  }
  bool pt_sequence_active() const
  {
    return pt_seq_active_;
  }
  bool screen_sequence_active() const
  {
    return screen_seq_active_;
  }
  bool any_sequence_active() const
  {
    return pt_seq_active_ || screen_seq_active_;
  }
  bool has_animation_sequence() const
  {
    return has_anim_sequence_;
  }
  bool history_continuous() const
  {
    return history_continuous_;
  }
  bool cut_detected() const
  {
    return cut_detected_;
  }
  uint64_t sequence_sample_offset() const
  {
    return sequence_sample_offset_;
  }
  bool has_slot() const
  {
    return slot_ != nullptr;
  }
  bool is_frame_committed() const
  {
    return frame_committed_;
  }

  /** Acquire the stable heap-allocated PathTracingHistory slot owned by SequenceRenderSession. */
  PathTracingHistory *acquire_pt_history_slot();
  /** Discard the PT slot reference on PT teardown/abort without freeing session storage. */
  void release_pt_history_slot();

  /** Check whether sequence frame discards initial warm-up / cold samples. */
  bool should_discard_film_sample() const;
  bool is_first_kept_sequence_sample() const;
  bool should_capture_final_history() const;
  void mark_depth_captured()
  {
    depth_captured_this_frame_ = true;
  }
  void mark_fast_gi_captured()
  {
    fast_gi_captured_this_frame_ = true;
  }
  void mark_screen_closures_captured()
  {
    screen_closures_captured_this_frame_ = true;
  }
  void mark_volume_captured()
  {
    volume_captured_this_frame_ = true;
  }

  /** Volume sequence integration hooks shared by PT and Screen/Probe. */
  bool volume_history_enabled() const;
  bool volume_reuse_active() const;
  bool can_reuse_volume_compute() const;
  void consume_pending_volume_history(VolumeModule &volume);

  /** Velocity cross-frame STEP_PREVIOUS reuse (Screen sequences only). */
  bool try_restore_velocity_step(VelocityModule &velocity, float initial_time);
  /** Restore real previous-frame CameraData when deform MV is disabled (H-12). */
  bool try_restore_prev_camera_for_sequence(CameraData &r_prev_cam,
                                            float &r_prev_time,
                                            float initial_time) const;

  /** True when 1 SPP Screen/Probe SequenceTAA is active (requires stable-grid recenter). */
  bool screen_sequence_taa_active() const;

  /** Screen tracing cross-frame history accessors. */
  ScreenTracingHistory *pending_screen_history()
  {
    return pending_screen_history_.get();
  }
  bool screen_cross_frame_imported() const
  {
    return screen_cross_frame_imported_;
  }
  void set_screen_cross_frame_imported(bool imported)
  {
    screen_cross_frame_imported_ = imported;
  }
  /** True only on the first sample of a frame when valid cross-frame Screen history is active. */
  bool screen_cross_frame_sample_active() const;

  /** Shared post-composite full-res TAA for 1 SPP PT / Screen / Probe sequences. */
  void render_sequence_taa(draw::View &render_view,
                           const draw::View &main_view,
                           const float2 &curr_jitter,
                           gpu::Texture *outline_tx = nullptr,
                           gpu::Texture *outline_depth_tx = nullptr,
                           gpu::Texture *outline_velocity_tx = nullptr);

  MotionRequirement motion_requirement() const;

  /** Shared balanced subpixel jitter (RGSS4 / N-Rooks 8 / CMJ 16 / paired golden-ratio strata). */
  static float2 balanced_jitter_get(int index,
                                    int count,
                                    int per_step,
                                    bool native_scale,
                                    bool allow_tables);
};

/** Helper to destroy Vulkan denoiser state tied to a PathTracingHistory pointer. */
void sequence_destroy_pt_denoiser_state(PathTracingHistory *pt_history);

}  // namespace blender::eevee
