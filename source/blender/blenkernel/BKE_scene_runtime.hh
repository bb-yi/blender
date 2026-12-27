/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "BKE_compositor.hh"
#include "BKE_eevee_frame_timing.hh"
#include "BKE_sound_types.hh"

#include "BLI_mutex.hh"
#include "BLI_set.hh"
#include "BLI_utility_mixins.hh"

namespace blender {

struct Depsgraph;

namespace nodes::eval_log {
class NodesEvalLog;
}  // namespace nodes::eval_log

namespace bke {

/* Runtime data specific to the compositing trees. */
class CompositorRuntime {
 public:
  CompositorRuntime();

  /* A nodes log of the last compositor evaluation. */
  std::unique_ptr<nodes::eval_log::NodesEvalLog> nodes_evaluation_log;
  /* Cached data for the interactive compositor. */
  bke::compositor::Cache cache;
  /* A dependency graph used for interactive compositing. This is initialized the first time it is
   * needed, and then kept persistent for the lifetime of the scene. This is done to allow the
   * compositor to track changes to resources its uses as well as reduce the overhead of creating
   * the dependency graph every time it executes. */
  Depsgraph *preview_depsgraph = nullptr;
  /* True when an interactive compositor refresh was deferred during animation playback or
   * timeline scrubbing so it can be triggered once playback/scrubbing finishes. */
  bool needs_playback_end_refresh = false;

  ~CompositorRuntime();
};

/* Runtime data specific to the sequencer, e.g. when using scene strips. */
class SequencerRuntime {
 public:
  Depsgraph *depsgraph = nullptr;

  ~SequencerRuntime();
};

/* Audio runtime data. */
struct SceneAudioRuntime {
  AUD_Sequence sound_scene;
  AUD_Handle playback_handle;
  AUD_Handle sound_scrub_handle;
  Set<AUD_SequenceEntry> speaker_handles;
};

/* Immutable, machine-readable Eevee performance data shared by the Outliner and RNA clients.
 * Render threads build a complete value and publish it as one shared_ptr; readers keep the pointer
 * alive for the whole tree/report build and never observe partially written children. */
struct SceneEeveePerformanceNode {
  std::string id;
  std::string kind;
  std::string label;
  double current_ms = 0.0;
  double average_ms = 0.0;
  double self_ms = 0.0;
  double gpu_ms = 0.0;
  double average_gpu_ms = 0.0;
  double self_gpu_ms = 0.0;
  int gpu_calls = 0;
  int calls = 0;
  bool active = false;
  std::vector<SceneEeveePerformanceNode> children;
};

struct ViewportFrameTiming {
  /* True end-to-end window pacing (Present -> Present). */
  double frame_interval_ms = 0.0;
  double avg_frame_interval_ms = 0.0;
  double p95_frame_interval_ms = 0.0;
  double real_fps = 0.0;

  /* True hand latency (Input -> GPU Done). */
  double hand_latency_ms = 0.0;
  bool has_hand_latency = false;
  bool is_navigating = false;

  /* Non-draw CPU stages (exact wall time). */
  double input_ops_ms = 0.0;
  double depsgraph_eval_ms = 0.0;
  double python_handlers_ms = 0.0;
  int python_handler_count = 0;
  double other_ui_cpu_ms = 0.0;

  /* Cross-engine Viewport GPU breakdown (Vulkan timestamps). */
  double total_viewport_gpu_ms = 0.0;
  double eevee_gpu_ms = 0.0;
  double overlay_gpu_ms = 0.0;
  double compositor_gpu_ms = 0.0;
  double gpencil_gpu_ms = 0.0;
  bool has_cross_engine_gpu = false;

  /* Vulkan queue backpressure. */
  double fence_wait_ms = 0.0;
  double acquire_wait_ms = 0.0;
  double present_call_ms = 0.0;
  int in_flight_frames = 0;
  int swapchain_image_count = 0;
  bool has_swapchain_stats = false;

  /* Auto bottleneck classification. */
  std::string bottleneck;
};

struct SceneEeveePerformanceSnapshot {
  std::string schema = "eevee.performance.v3";
  std::string id;
  std::string kind;
  std::string mode;
  std::string status;
  std::string source_label;
  uint64_t source_id = 0;
  uint64_t capture_seq = 0;
  uint64_t epoch = 0;
  bool is_playback = false;
  uint32_t scene_session_uid = 0;
  uint64_t render_run_id = 0;
  std::string view_layer_name;
  std::string render_view_name;
  int frame = 0;
  int sample_index = 0;
  uint64_t sample_count = 0;
  int resolution_x = 0;
  int resolution_y = 0;
  bool has_last_evaluation = false;
  double last_evaluation_ms = 0.0;
  /* Monotonic depsgraph evaluation serial, not a count of updated IDs. */
  uint64_t depsgraph_eval_serial = 0;
  double total_cpu_ms = 0.0;
  double total_gpu_ms = 0.0;
  bool has_gpu_timings = false;
  bool gpu_timings_strict = false;
  std::string pt_backend;
  std::string pt_denoiser;
  std::string pt_res_scale;
  int pt_spp = 1;
  double draw_sync_ms = 0.0;
  double draw_submission_ms = 0.0;
  /* CPU spent finalizing telemetry history/scope accounting after the measured draw boundary. */
  double profiler_accounting_ms = 0.0;
  double instance_init_ms = 0.0;
  int64_t readback_count = 0;
  int64_t readback_bytes = 0;
  ViewportFrameTiming frame_timing;
  SceneEeveePerformanceNode root;
  std::string summary;
  std::string report;
};

struct SceneEeveePerformanceViewportSource {
  uint64_t source_id = 0;
  std::string label;
  std::weak_ptr<const void> lifetime;
  bool closed = false;
  std::shared_ptr<const SceneEeveePerformanceSnapshot> latest;
};

struct SceneEeveePerformanceSnapshotSet {
  std::vector<SceneEeveePerformanceViewportSource> viewport_sources;
  /* All layer/view results from one complete RE_engine_render() invocation. */
  uint64_t final_render_run_id = 0;
  int final_frame_number = 0;
  EeveeFrameTiming final_timing;
  std::vector<std::shared_ptr<const SceneEeveePerformanceSnapshot>> final_renders;
  /* Latest result retained for legacy single-report RNA consumers. */
  std::shared_ptr<const SceneEeveePerformanceSnapshot> final_render;
  std::shared_ptr<const SceneEeveePerformanceSnapshot> color_bake;
  std::shared_ptr<const SceneEeveePerformanceSnapshot> light_probe_bake;
};

struct SceneEeveePerformanceRuntime {
 private:
  mutable Mutex snapshot_mutex;
  std::shared_ptr<const SceneEeveePerformanceSnapshotSet> snapshot_set;
  struct FinalFrame {
    int number;
    uint64_t run, sequence;
    EeveeFrameTiming timing;
    std::vector<std::shared_ptr<const SceneEeveePerformanceSnapshot>> layers;
  };
  std::vector<FinalFrame> final_frames;

  ViewportFrameTiming latest_window_timing;
  std::shared_ptr<const SceneEeveePerformanceSnapshot> last_nav_snapshot;
  double pending_eval_ms = 0.0;
  double pending_python_handlers_ms = 0.0;
  int pending_python_handler_count = 0;

 public:
  void scene_update_accumulate(double eval_ms, double python_handlers_ms, int handler_runs)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    pending_eval_ms += std::max(0.0, eval_ms);
    pending_python_handlers_ms += std::max(0.0, python_handlers_ms);
    pending_python_handler_count += std::max(0, handler_runs);
  }

  void scene_update_peek(double &r_eval_ms, double &r_python_handlers_ms, int &r_handler_runs) const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    r_eval_ms = pending_eval_ms;
    r_python_handlers_ms = pending_python_handlers_ms;
    r_handler_runs = pending_python_handler_count;
  }

  void scene_update_consume(double &r_eval_ms, double &r_python_handlers_ms, int &r_handler_runs)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    r_eval_ms = pending_eval_ms;
    r_python_handlers_ms = pending_python_handlers_ms;
    r_handler_runs = pending_python_handler_count;
    pending_eval_ms = 0.0;
    pending_python_handlers_ms = 0.0;
    pending_python_handler_count = 0;
  }

  void window_frame_publish(const ViewportFrameTiming &timing)
  {
    auto smooth = [](double &dst, const double sample) {
      constexpr double alpha = 0.25;
      if (dst <= 0.0 || sample <= 0.0) {
        dst = (sample > 0.0) ? sample : dst * (1.0 - alpha);
      }
      else {
        dst = dst * (1.0 - alpha) + sample * alpha;
      }
      if (dst < 0.005) {
        dst = 0.0;
      }
    };
    std::lock_guard<Mutex> lock(snapshot_mutex);
    latest_window_timing.frame_interval_ms = timing.frame_interval_ms;
    latest_window_timing.avg_frame_interval_ms = timing.avg_frame_interval_ms;
    latest_window_timing.p95_frame_interval_ms = timing.p95_frame_interval_ms;
    latest_window_timing.real_fps = timing.real_fps;
    latest_window_timing.has_hand_latency = timing.has_hand_latency;
    if (timing.has_hand_latency) {
      latest_window_timing.hand_latency_ms = timing.hand_latency_ms;
    }
    latest_window_timing.is_navigating = timing.is_navigating;
    smooth(latest_window_timing.input_ops_ms, timing.input_ops_ms);
    if (timing.depsgraph_eval_ms > 0.0) {
      latest_window_timing.depsgraph_eval_ms = timing.depsgraph_eval_ms;
    }
    else {
      smooth(latest_window_timing.depsgraph_eval_ms, 0.0);
    }
    if (timing.python_handlers_ms > 0.0) {
      latest_window_timing.python_handlers_ms = timing.python_handlers_ms;
      latest_window_timing.python_handler_count = timing.python_handler_count;
    }
    else {
      smooth(latest_window_timing.python_handlers_ms, 0.0);
      if (latest_window_timing.python_handlers_ms == 0.0) {
        latest_window_timing.python_handler_count = 0;
      }
    }
    smooth(latest_window_timing.other_ui_cpu_ms, timing.other_ui_cpu_ms);
    smooth(latest_window_timing.fence_wait_ms, timing.fence_wait_ms);
    smooth(latest_window_timing.acquire_wait_ms, timing.acquire_wait_ms);
    smooth(latest_window_timing.present_call_ms, timing.present_call_ms);
    latest_window_timing.in_flight_frames = timing.in_flight_frames;
    latest_window_timing.swapchain_image_count = timing.swapchain_image_count;
    latest_window_timing.has_swapchain_stats = timing.has_swapchain_stats;
  }

  ViewportFrameTiming window_timing_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return latest_window_timing;
  }

  void nav_snapshot_publish(std::shared_ptr<const SceneEeveePerformanceSnapshot> snapshot)
  {
    if (!snapshot) {
      return;
    }
    std::lock_guard<Mutex> lock(snapshot_mutex);
    last_nav_snapshot = std::move(snapshot);
  }

  std::shared_ptr<const SceneEeveePerformanceSnapshot> nav_snapshot_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return last_nav_snapshot;
  }
  uint64_t frame_complete(int number, uint64_t sequence, uint64_t previous_run,
                          const EeveeFrameTiming &timing);
  void frame_saved(uint64_t run, double save_ms);
  std::shared_ptr<const SceneEeveePerformanceSnapshotSet> snapshot_for_timeline_frame(int number) const;
  std::string frame_history_json(bool latest_only = false) const;
  std::string viewport_summary;
  std::string viewport_report;
  std::string render_report;
  std::string dlss5_viewport_status;
  std::string dlss5_render_status;
  std::string dlss_sr_viewport_status;
  std::string dlss_sr_render_status;
  std::string pt_active_tracing_backend;
  std::string pt_active_denoiser_backend;
  std::string pt_active_res_scale;

  bool pt_auto_status_publish(std::string tracing, std::string denoiser, std::string scale)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    const bool changed = (pt_active_tracing_backend != tracing) ||
                         (pt_active_denoiser_backend != denoiser) ||
                         (pt_active_res_scale != scale);
    if (changed) {
      pt_active_tracing_backend = std::move(tracing);
      pt_active_denoiser_backend = std::move(denoiser);
      pt_active_res_scale = std::move(scale);
    }
    return changed;
  }

  std::string pt_active_tracing_backend_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return pt_active_tracing_backend;
  }

  std::string pt_active_denoiser_backend_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return pt_active_denoiser_backend;
  }

  std::string pt_active_res_scale_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return pt_active_res_scale;
  }

  void dlss_sr_status_publish(bool viewport, std::string status)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    (viewport ? dlss_sr_viewport_status : dlss_sr_render_status) = std::move(status);
  }

  std::string dlss_sr_status_get(bool viewport) const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return viewport ? dlss_sr_viewport_status : dlss_sr_render_status;
  }

  void dlss5_status_publish(bool viewport, std::string status)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    (viewport ? dlss5_viewport_status : dlss5_render_status) = std::move(status);
  }

  std::string dlss5_status_get(bool viewport) const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return viewport ? dlss5_viewport_status : dlss5_render_status;
  }


  std::shared_ptr<const SceneEeveePerformanceSnapshotSet> snapshot_set_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return snapshot_set;
  }

  void snapshot_set_publish(std::shared_ptr<const SceneEeveePerformanceSnapshotSet> value)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    snapshot_set = std::move(value);
  }

  void viewport_snapshot_publish(std::shared_ptr<const SceneEeveePerformanceSnapshotSet> value,
                                 const std::string &summary,
                                 const std::string &report)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    snapshot_set = std::move(value);
    viewport_summary = summary;
    viewport_report = report;
  }

  void render_snapshot_publish(std::shared_ptr<const SceneEeveePerformanceSnapshotSet> value,
                               const std::string &report)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    snapshot_set = std::move(value);
    render_report = report;
  }

  void viewport_source_publish(SceneEeveePerformanceViewportSource source,
                               const std::string &summary,
                               const std::string &report)
  {
    static constexpr size_t closed_source_limit = 8;
    std::lock_guard<Mutex> lock(snapshot_mutex);
    auto next = snapshot_set ? std::make_shared<SceneEeveePerformanceSnapshotSet>(*snapshot_set) :
                               std::make_shared<SceneEeveePerformanceSnapshotSet>();
    for (auto it = next->viewport_sources.begin(); it != next->viewport_sources.end();) {
      if (it->lifetime.expired() && !it->closed && it->source_id != source.source_id) {
        /* A destroyed viewport has no safe Scene pointer left for a final publish. Keep its last
         * immutable snapshot, but make the lifecycle state explicit so the Outliner can archive it
         * as closed rather than presenting it as a live source. */
        it->closed = true;
      }
      ++it;
    }
    bool replaced = false;
    for (SceneEeveePerformanceViewportSource &existing : next->viewport_sources) {
      if (existing.source_id != source.source_id) {
        continue;
      }
      if (existing.latest && source.latest &&
          (existing.latest->epoch > source.latest->epoch ||
           (existing.latest->epoch == source.latest->epoch &&
            existing.latest->capture_seq > source.latest->capture_seq)))
      {
        return;
      }
      existing = std::move(source);
      replaced = true;
      break;
    }
    if (!replaced) {
      next->viewport_sources.push_back(std::move(source));
    }

    size_t closed_count = 0;
    for (const SceneEeveePerformanceViewportSource &entry : next->viewport_sources) {
      closed_count += size_t(entry.closed);
    }
    while (closed_count > closed_source_limit) {
      auto it = std::find_if(next->viewport_sources.begin(),
                             next->viewport_sources.end(),
                             [&](const SceneEeveePerformanceViewportSource &entry) {
                               return entry.closed && entry.source_id != source.source_id;
                             });
      if (it == next->viewport_sources.end()) {
        break;
      }
      next->viewport_sources.erase(it);
      closed_count--;
    }
    snapshot_set = std::move(next);
    viewport_summary = summary;
    viewport_report = report;
  }

  void final_render_publish(std::shared_ptr<const SceneEeveePerformanceSnapshot> snapshot,
                            const std::string &report)
  {
    if (!snapshot) {
      return;
    }
    std::lock_guard<Mutex> lock(snapshot_mutex);
    auto next = snapshot_set ? std::make_shared<SceneEeveePerformanceSnapshotSet>(*snapshot_set) :
                               std::make_shared<SceneEeveePerformanceSnapshotSet>();
    if (snapshot->render_run_id < next->final_render_run_id) {
      return;
    }
    if (snapshot->render_run_id != next->final_render_run_id) {
      next->final_render_run_id = snapshot->render_run_id;
      next->final_timing = {};
      next->final_renders.clear();
      next->final_render.reset();
    }
    const auto same_source = [&](const auto &existing) {
      return existing && existing->render_run_id == snapshot->render_run_id &&
             existing->scene_session_uid == snapshot->scene_session_uid &&
             existing->view_layer_name == snapshot->view_layer_name &&
             existing->render_view_name == snapshot->render_view_name;
    };
    const auto existing = std::find_if(
        next->final_renders.begin(), next->final_renders.end(), same_source);
    if (existing != next->final_renders.end()) {
      *existing = snapshot;
    }
    else {
      next->final_renders.push_back(snapshot);
    }
    next->final_render = std::move(snapshot);
    snapshot_set = std::move(next);
    render_report = report;
  }

  void final_render_session_begin(const uint64_t render_run_id)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    auto next = snapshot_set ? std::make_shared<SceneEeveePerformanceSnapshotSet>(*snapshot_set) :
                               std::make_shared<SceneEeveePerformanceSnapshotSet>();
    if (render_run_id <= next->final_render_run_id) {
      return;
    }
    next->final_render_run_id = render_run_id;
    next->final_timing = {};
    next->final_renders.clear();
    next->final_render.reset();
    snapshot_set = std::move(next);
    render_report.clear();
  }

  void viewport_strings_publish(const std::string &summary, const std::string &report)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    viewport_summary = summary;
    viewport_report = report;
  }

  void render_string_publish(const std::string &report)
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    render_report = report;
  }

  std::string viewport_summary_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return viewport_summary;
  }

  std::string viewport_report_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return viewport_report;
  }

  std::string render_report_get() const
  {
    std::lock_guard<Mutex> lock(snapshot_mutex);
    return render_report;
  }
};

class SceneRuntime : NonCopyable, NonMovable {
 public:
  CompositorRuntime compositor;
  SequencerRuntime sequencer;
  SceneAudioRuntime audio;
  SceneEeveePerformanceRuntime eevee_performance;
};

}  // namespace bke
}  // namespace blender
