/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** ile
 * ingroup eevee
 */

#include <cmath>
#include <map>
#include <mutex>
#include <tuple>

#include "BLI_math_base.hh"
#include "BLI_rand_c.hh"

#include "DEG_depsgraph_query.hh"
#include "GPU_context.hh"
#include "GPU_dlss_rr.hh"
#include "GPU_nrd.hh"
#include "RE_engine.h"
#include "RE_pipeline.h"
#include "render_types.h"

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"

namespace blender::eevee {
namespace {

/* A render context outlives individual EEVEE instances. Keep only its current sequence.
 * Map node addresses are stable identifiers for the Vulkan denoiser instances. */
struct AnimationHistory {
  uint64_t sequence = 0;
  using ViewKey = std::tuple<uint32_t, std::string, std::string>;
  std::map<ViewKey, PathTracingHistory> views;

  void clear()
  {
#ifdef WITH_VULKAN_BACKEND
    for (auto &view : views) {
      gpu::dlss_rr_destroy_viewport(&view.second);
      gpu::oidn3_destroy_viewport(&view.second);
      gpu::nrd_destroy_viewport(&view.second);
    }
#endif
    views.clear();
  }
};

static std::mutex history_mutex;
static std::map<GPUContext *, AnimationHistory> histories;

static void free_animation_history(void *user_data)
{
  std::lock_guard lock(history_mutex);
  auto entry = histories.find(static_cast<GPUContext *>(user_data));
  entry->second.clear();
  histories.erase(entry);
}

}  // namespace

static float4x4 current_target_camera_o2w(const Instance &inst)
{
  if (inst.camera_eval_object != nullptr) {
    return inst.camera_eval_object->object_to_world();
  }
  if (inst.camera_orig_object != nullptr && inst.depsgraph != nullptr) {
    if (const Object *eval_cam = DEG_get_evaluated(inst.depsgraph, inst.camera_orig_object)) {
      return eval_cam->object_to_world();
    }
  }
  return inst.camera.data_get().viewinv;
}

static float3x3 orthonormal_rot3(const float4x4 &m)
{
  float3 x = float3(m.x_axis());
  float3 y = float3(m.y_axis());
  float3 z = float3(m.z_axis());
  x = math::length_squared(x) > 1e-12f ? math::normalize(x) : float3(1.0f, 0.0f, 0.0f);
  y = math::length_squared(y) > 1e-12f ? math::normalize(y) : float3(0.0f, 1.0f, 0.0f);
  z = math::length_squared(z) > 1e-12f ? math::normalize(z) : float3(0.0f, 0.0f, 1.0f);
  float3x3 r;
  r.x = x;
  r.y = y;
  r.z = z;
  return r;
}

bool PathTracingModule::sequence_render_active() const
{
  return enabled_ && !inst_.is_viewport() && inst_.is_image_render &&
         inst_.scene != nullptr && inst_.scene->eevee.pathtracing_seq_enable != 0;
}

bool PathTracingModule::sequence_unbiased_final() const
{
  return sequence_render_active() &&
         inst_.scene->eevee.pathtracing_seq_mode == PATHTRACING_EEVEE_SEQ_UNBIASED_FINAL;
}

bool PathTracingModule::sequence_fast_1spp() const
{
  return sequence_render_active() &&
         inst_.scene->eevee.pathtracing_seq_mode == PATHTRACING_EEVEE_SEQ_FAST_1SPP;
}

bool PathTracingModule::should_discard_film_sample() const
{
  if (!sequence_render_active() || inst_.sampling.discard_count() == 0) {
    return false;
  }
  /* sampling.step() already incremented sample_index() to 1..N for the active sample. */
  return inst_.sampling.sample_index() <= inst_.sampling.discard_count();
}

bool PathTracingModule::is_first_kept_sequence_sample() const
{
  if (!sequence_render_active()) {
    return false;
  }
  return inst_.sampling.sample_index() == inst_.sampling.discard_count() + 1;
}

bool PathTracingModule::validation_overlay_active() const
{
  if (!enabled_ || use_reconstruction() || !denoise_enabled()) {
    return false;
  }
  const int channels = (inst_.scene != nullptr &&
                        inst_.scene->eevee.pathtracing_channels_initialized != 0) ?
                           inst_.scene->eevee.pathtracing_channels :
                           15;
  return (channels & PATHTRACING_EEVEE_CHANNEL_VALIDATION) != 0 ||
         std::getenv("EEVEE_PT_NRD_VALIDATE") != nullptr;
}

float2 PathTracingModule::trace_jitter_get() const
{
  /* Film resolves raster coverage within each exposure, including transparent layers
   * composited after ray reconstruction. */
  if (sequence_render_active() && denoise_enabled()) {
    const int count = int(inst_.sampling.kept_sample_count());
    const int index = int(inst_.sampling.sample_index()) - int(inst_.sampling.discard_count()) - 1;
    const int per_step = int(inst_.sampling.samples_per_shutter_step());
    const int group_size = per_step == 1 ? count : per_step;
    /* Balance a two-sample exposure so both offsets cannot miss the same thin edge.
     * A longer exposure may also have two samples per shutter step. Repeating its
     * full pattern every frame would starve RR of new subpixel positions. */
    const int2 full_extent = math::max(inst_.film.render_extent_get(), int2(1));
    const bool native_scale = trace_extent_get(full_extent) == full_extent;
    const bool balance_rr_strata =
        resolved_denoiser_ == PATHTRACING_EEVEE_DENOISER_DLSS_RR &&
        (count == 2 || (native_scale && (count == 4 || count == 8 || count == 16)) ||
         (animation_slot_ != nullptr && count >= 4 && native_scale));
    if ((!use_reconstruction() || balance_rr_strata) && count > 1 && index >= 0 && index < count) {
      if (count == 4 && native_scale) {
        /* 4x Rotated Grid (RGSS): exact zero mean, symmetric opposite pairs for 2x2 shutter steps,
         * and 4 uniform strata on both X and Y (eliminates 1st-3rd horizontal-edge harmonics). */
        static constexpr float2 rgss4[4] = {
            {-0.375f, 0.125f},
            {0.375f, -0.125f},
            {-0.125f, -0.375f},
            {0.125f, 0.375f},
        };
        return rgss4[index];
      }
      if (count == 8 && native_scale) {
        /* 8x N-Rooks: exact zero mean, antipodal pairs, 8 uniform strata on both X and Y.
         * Index 0 sits near pixel center so lighting evaluation 0 stays well-centered. */
        static constexpr float2 nrooks8[8] = {
            {-1.0f / 16.0f, -3.0f / 16.0f},
            {1.0f / 16.0f, 3.0f / 16.0f},
            {-5.0f / 16.0f, -5.0f / 16.0f},
            {5.0f / 16.0f, 5.0f / 16.0f},
            {-3.0f / 16.0f, 7.0f / 16.0f},
            {3.0f / 16.0f, -7.0f / 16.0f},
            {-7.0f / 16.0f, 1.0f / 16.0f},
            {7.0f / 16.0f, -1.0f / 16.0f},
        };
        return nrooks8[index];
      }
      if (count == 16 && native_scale) {
        /* 16x Correlated Multi-Jitter (4x4 RGSS): exact zero mean, antipodal pairs,
         * 16 uniform strata on both X and Y, central pair first. */
        static constexpr float2 cmj16[16] = {
            {-5.0f / 32.0f, -3.0f / 32.0f},
            {5.0f / 32.0f, 3.0f / 32.0f},
            {3.0f / 32.0f, -5.0f / 32.0f},
            {-3.0f / 32.0f, 5.0f / 32.0f},
            {-13.0f / 32.0f, -1.0f / 32.0f},
            {13.0f / 32.0f, 1.0f / 32.0f},
            {-7.0f / 32.0f, -11.0f / 32.0f},
            {7.0f / 32.0f, 11.0f / 32.0f},
            {1.0f / 32.0f, -13.0f / 32.0f},
            {-1.0f / 32.0f, 13.0f / 32.0f},
            {-11.0f / 32.0f, 7.0f / 32.0f},
            {11.0f / 32.0f, -7.0f / 32.0f},
            {-15.0f / 32.0f, -9.0f / 32.0f},
            {15.0f / 32.0f, 9.0f / 32.0f},
            {9.0f / 32.0f, -15.0f / 32.0f},
            {-9.0f / 32.0f, 15.0f / 32.0f},
        };
        return cmj16[index];
      }
      /* Pair opposite strata within each shutter interval. With only one sample at each
       * time, balance the entire exposure instead. Odd groups share the central stratum. */
      const int local = index % group_size;
      if ((group_size & 1) && local == group_size - 1) {
        return float2(0.0f);
      }
      const int groups = count / group_size;
      const int lattice = 2 * (group_size / 2) * groups + (group_size & 1);
      const int pair = (local / 2) * groups + index / group_size;
      const int stratum = (local & 1) ? lattice - 1 - pair : pair;
      const float x = float(stratum) + 0.5f - 0.5f * float(lattice);
      const float step = 0.5f * (std::sqrt(5.0f) - 1.0f);
      return float2(x / float(lattice), math::fract(x * step + 0.5f) - 0.5f);
    }
  }
  /* Progressive jitter spans a trace pixel. Convert it to the raster units used by Film.
   * For multi-sample offline image/animation renders (kept >= 8), index Halton by the
   * per-frame kept sample index so every animation frame integrates the same stratified
   * subpixel pattern instead of splitting Halton-64 into alternating even/odd frame halves
   * (e.g. 1..32 vs 33..64 at 32 camera samples), which causes 15 Hz specular-edge strobing.
   * Viewport and low-SPP (< 8) sequence renders keep cross-frame progression. */
  const uint2 primes(2, 3);
  double2 offset(0.0), sample;
  uint halton_index = (history_.frame_counter % 64u) + 1u;
  if (!inst_.is_viewport() && inst_.is_image_render &&
      inst_.sampling.kept_sample_count() >= 8 &&
      inst_.sampling.sample_index() > inst_.sampling.discard_count())
  {
    const uint local_sample = uint(inst_.sampling.sample_index() - inst_.sampling.discard_count() - 1);
    halton_index = local_sample + 1u;
  }
  BLI_halton_2d(primes, offset, halton_index, sample);
  const int2 extent = math::max(inst_.film.render_extent_get(), int2(1));
  const int2 trace = math::max(trace_extent_get(extent), int2(1));
  return (float2(sample) - 0.5f) * (float2(extent) / float2(trace));
}

bool PathTracingModule::needs_vector_pass() const
{
  if (!enabled_) {
    return false;
  }
  if (sequence_render_active()) {
    return !sequence_unbiased_final() && inst_.scene->eevee.pathtracing_seq_use_deform_mv != 0;
  }
  if (inst_.is_viewport()) {
    return true;
  }
  return inst_.render != nullptr && inst_.render->re != nullptr &&
         inst_.render->re->animation_sequence_id != 0;
}

void PathTracingModule::begin_render_frame(const char *view_name)
{
  if (has_saved_main_components_ && refr_components_tx_.is_valid() &&
      inst_.render_buffers.pt_components_tx.is_valid())
  {
    draw::Texture::swap(inst_.render_buffers.pt_components_tx, refr_components_tx_);
  }
  has_saved_main_components_ = false;
  frame_cache_.valid = false;
  sequence_cut_detected_ = false;
  if (!enabled_) {
    return;
  }
  const bool seq_active = sequence_render_active();
  const bool has_anim_seq = inst_.render != nullptr && inst_.render->re != nullptr &&
                            inst_.render->re->animation_sequence_id != 0;
  if (has_anim_seq) {
    const Render &render = *inst_.render->re;
    GPUContext *context = GPU_context_active_get();
    const Scene *scene = DEG_get_input_scene(inst_.depsgraph);
    const uint32_t camera_uid = inst_.camera_orig_object ?
                                    inst_.camera_orig_object->id.session_uid :
                                    0;
    const int2 extent = inst_.film.film_extent_get();
    const int2 offset = inst_.film.film_offset_get();
    {
      std::lock_guard lock(history_mutex);
      auto [entry, inserted] = histories.try_emplace(context);
      if (inserted) {
        GPU_context_free_callback_add(free_animation_history, context);
      }
      AnimationHistory &cache = entry->second;
      if (cache.sequence != render.animation_sequence_id) {
        cache.clear();
        cache.sequence = render.animation_sequence_id;
      }
      if (cache.views.size() >= 16) {
        const auto key = std::make_tuple(scene->id.session_uid,
                                         std::string(inst_.view_layer->name),
                                         std::string(view_name));
        if (cache.views.find(key) == cache.views.end()) {
          cache.clear();
        }
      }
      animation_slot_ = &cache.views[{scene->id.session_uid, inst_.view_layer->name, view_name}];
    }
    /* Invalidate on acquisition. A cancelled or failed frame must never publish partial history. */
    PathTracingHistory &previous = *animation_slot_;
    if (previous.nrd_session_started && previous.last_render_frame + 1 == render.r.cfra &&
        previous.camera_uid == camera_uid && previous.film_extent == extent &&
        previous.film_offset == offset)
    {
      history_ = std::move(previous);
    }
    else {
      history_ = {};
      invalidate_all_temporal_history();
    }
    previous = {};
    history_.camera_uid = camera_uid;
    history_.film_extent = extent;
    history_.film_offset = offset;
  }

  /* Camera hard-cut detection across consecutive animation frames (uses synced eval camera
   * matrix and full 3D relative rotation angle so 180 deg roll cuts are caught). */
  if (seq_active && history_.has_cam_pose) {
    const SceneEEVEE &eevee = inst_.scene->eevee;
    const float4x4 curr_o2w = current_target_camera_o2w(inst_);
    const float3 cam_pos = curr_o2w.location();
    const float3x3 r_prev = orthonormal_rot3(history_.prev_cam_viewinv);
    const float3x3 r_curr = orthonormal_rot3(curr_o2w);
    const float3x3 r_rel = math::transpose(r_prev) * r_curr;
    const float trace_r = r_rel[0][0] + r_rel[1][1] + r_rel[2][2];
    const float cos_ang = std::clamp(0.5f * (trace_r - 1.0f), -1.0f, 1.0f);
    const float ang_deg = acosf(cos_ang) * (180.0f / float(M_PI));
    const float dist = math::distance(cam_pos, history_.prev_cam_pos);
    const float cut_dist = eevee.pathtracing_seq_cut_distance;
    const float cut_ang = eevee.pathtracing_seq_cut_angle;
    if ((cut_dist > 0.0f && dist > cut_dist) || (cut_ang > 0.0f && ang_deg > cut_ang)) {
      sequence_cut_detected_ = true;
      invalidate_all_temporal_history();
    }
  }

  /* Restore persisted SHaRC cache if valid and not cut/disabled. */
  if (history_.persisted_sharc_buf) {
    const bool keep_sharc = !sequence_cut_detected_ && !sequence_unbiased_final() &&
                            (!seq_active ||
                             inst_.scene->eevee.pathtracing_seq_sharc_policy !=
                                 PATHTRACING_EEVEE_SEQ_SHARC_DISABLED);
    if (keep_sharc) {
      sharc_buf_ = std::move(history_.persisted_sharc_buf);
      sharc_buf_initialized_ = true;
      sharc_reset_pending_ = false;
      prev_use_sharc_ = true;
    }
    else {
      history_.persisted_sharc_buf.reset();
    }
  }

  /* Restore persisted ReSTIR PT-E reservoir history across animation frames. */
  if (history_.persisted_rpte.prev_reservoirs && history_.persisted_rpte.prev_geometry) {
    const bool keep_rpte = !sequence_cut_detected_ && !sequence_unbiased_final() &&
                           history_.persisted_rpte.px_size > 4u &&
                           history_.persisted_rpte.matches(history_.persisted_rpte.px_size);
    if (keep_rpte) {
      rpte_res_prev_buf_ = std::move(history_.persisted_rpte.prev_reservoirs);
      rpte_temporal_buf_ = std::move(history_.persisted_rpte.prev_geometry);
      rpte_px_size_ = history_.persisted_rpte.px_size;
      rpte_history_restored_ = true;
      restir_reset_pending_ = false;
      prev_use_restir_gi_ = true;
    }
    history_.persisted_rpte.reset();
  }

  /* Restore persisted camera-space component history across animation frames. */
  if (history_.persisted_components.valid && history_.persisted_components.prev_components_tx) {
    const bool keep_comp = !sequence_cut_detected_ && !sequence_unbiased_final() &&
                           history_.persisted_components.extent.x > 0 &&
                           history_.persisted_components.extent.y > 0 &&
                           history_.persisted_components.prev_components_tx->is_valid();
    if (keep_comp) {
      draw::Texture::swap(prev_components_tx_, *history_.persisted_components.prev_components_tx);
      components_history_valid_ = true;
      components_history_restored_ = true;
    }
    history_.persisted_components.reset();
  }

  /* Restore persisted full-res post-composite TAA history across animation frames. */
  taa_history_restored_ = false;
  taa_outline_history_restored_ = false;
  if (history_.persisted_taa.valid && history_.persisted_taa.history_tx) {
    const bool keep_taa = seq_active && !sequence_cut_detected_ && !sequence_unbiased_final() &&
                          history_.persisted_taa.extent.x > 0 &&
                          history_.persisted_taa.extent.y > 0 &&
                          history_.persisted_taa.history_tx->is_valid();
    if (keep_taa) {
      draw::Texture::swap(taa_history_tx_, *history_.persisted_taa.history_tx);
      if (history_.persisted_taa.outline_history_tx &&
          history_.persisted_taa.outline_history_tx->is_valid())
      {
        draw::Texture::swap(taa_outline_history_tx_, *history_.persisted_taa.outline_history_tx);
        taa_outline_history_restored_ = true;
      }
      taa_prev_jitter_ = history_.persisted_taa.prev_jitter;
      taa_history_restored_ = true;
    }
    history_.persisted_taa.reset();
  }

  /* Defer restoring 3D volume history until VolumeModule::end_sync() ensures its 3D textures. */
  pending_volume_history_.reset();
  if (history_.persisted_volume.valid && history_.persisted_volume.scatter_tx &&
      history_.persisted_volume.extinction_tx)
  {
    const bool keep_vol = seq_active && !sequence_cut_detected_ && !sequence_unbiased_final() &&
                          history_.persisted_volume.scatter_tx->is_valid() &&
                          history_.persisted_volume.extinction_tx->is_valid();
    if (keep_vol) {
      pending_volume_history_ = std::move(history_.persisted_volume);
    }
    history_.persisted_volume.reset();
  }

  if (seq_active && !sequence_unbiased_final()) {
    const SceneEEVEE &eevee = inst_.scene->eevee;
    const bool need_warmup = !history_.nrd_session_started || sequence_cut_detected_;
    const int warmup = need_warmup ? std::clamp(eevee.pathtracing_seq_warmup, 0, 32) : 0;
    const int cold = std::clamp(eevee.pathtracing_seq_discard_first, 0, 64);
    inst_.sampling.set_discard_count(uint64_t(warmup + cold));
  }
}

void PathTracingModule::consume_pending_volume_history(VolumeModule &volume)
{
  if (!pending_volume_history_.valid) {
    return;
  }
  VolumePersistentHistory vh = std::move(pending_volume_history_);
  pending_volume_history_.reset();
  if (vh.scatter_tx && vh.extinction_tx && vh.scatter_tx->is_valid() &&
      vh.extinction_tx->is_valid())
  {
    volume.restore_sequence_history(*vh.scatter_tx,
                                    *vh.extinction_tx,
                                    vh.tex_size,
                                    vh.history_viewmat,
                                    vh.history_winmat_stable,
                                    vh.history_depth_near,
                                    vh.history_depth_far,
                                    vh.history_depth_distribution,
                                    vh.history_frame_count,
                                    vh.history_camera_is_perspective);
  }
}

void PathTracingModule::complete_render_frame()
{
  pending_volume_history_.reset();
  if (animation_slot_) {
    const float4x4 curr_o2w = current_target_camera_o2w(inst_);
    history_.prev_cam_viewinv = curr_o2w;
    history_.prev_cam_pos = curr_o2w.location();
    const float3 fwd_raw = -float3(curr_o2w.z_axis());
    history_.prev_cam_forward = math::length_squared(fwd_raw) > 1e-12f ?
                                    math::normalize(fwd_raw) :
                                    float3(0.0f, 0.0f, -1.0f);
    history_.has_cam_pose = true;
    if (sharc_buf_ && sharc_buf_initialized_ &&
        (!sequence_render_active() ||
         (!sequence_unbiased_final() &&
          inst_.scene->eevee.pathtracing_seq_sharc_policy !=
              PATHTRACING_EEVEE_SEQ_SHARC_DISABLED)))
    {
      history_.persisted_sharc_buf = std::move(sharc_buf_);
    }
    if (rpte_res_prev_buf_ && rpte_temporal_buf_ && prev_use_restir_gi_ && rpte_px_size_ > 4u &&
        size_t(rpte_res_prev_buf_->size()) == rpte_px_size_ &&
        size_t(rpte_temporal_buf_->size()) == rpte_px_size_ && !sequence_unbiased_final())
    {
      history_.persisted_rpte.prev_reservoirs = std::move(rpte_res_prev_buf_);
      history_.persisted_rpte.prev_geometry = std::move(rpte_temporal_buf_);
      history_.persisted_rpte.px_size = rpte_px_size_;
      history_.persisted_rpte.valid = true;
      rpte_px_size_ = 0;
    }
    /* Restore pristine main-layer components texture before saving history if a refraction
     * layer swapped into refr_components_tx_. */
    if (has_saved_main_components_ && refr_components_tx_.is_valid() &&
        inst_.render_buffers.pt_components_tx.is_valid())
    {
      draw::Texture::swap(inst_.render_buffers.pt_components_tx, refr_components_tx_);
      has_saved_main_components_ = false;
    }
    if (!sequence_unbiased_final() && components_history_valid_ &&
        ((frame_cache_.valid && frame_cache_.comp_tx.is_valid()) ||
         inst_.render_buffers.pt_components_tx.is_valid()))
    {
      auto saved = std::make_unique<draw::Texture>("PathTracingPersistedComponents");
      if (frame_cache_.valid && frame_cache_.comp_tx.is_valid()) {
        draw::Texture::swap(frame_cache_.comp_tx, *saved);
      }
      else {
        draw::Texture::swap(inst_.render_buffers.pt_components_tx, *saved);
      }
      history_.persisted_components.prev_components_tx = std::move(saved);
      history_.persisted_components.extent = frame_cache_.valid ?
                                                 frame_cache_.extent :
                                                 inst_.render_buffers.extent_get();
      history_.persisted_components.valid = true;
    }
    else {
      has_saved_main_components_ = false;
      history_.persisted_components.reset();
    }
    frame_cache_.valid = false;
    /* Save 3D volume history across consecutive frames in sequence render mode. */
    if (sequence_render_active() && !sequence_unbiased_final()) {
      VolumePersistentHistory vh;
      if (inst_.volume.export_sequence_history(vh.scatter_tx,
                                               vh.extinction_tx,
                                               vh.tex_size,
                                               vh.history_viewmat,
                                               vh.history_winmat_stable,
                                               vh.history_depth_near,
                                               vh.history_depth_far,
                                               vh.history_depth_distribution,
                                               vh.history_frame_count,
                                               vh.history_camera_is_perspective))
      {
        vh.valid = true;
        history_.persisted_volume = std::move(vh);
      }
      else {
        history_.persisted_volume.reset();
      }
    }
    else {
      history_.persisted_volume.reset();
    }
    if (sequence_render_active() && !sequence_unbiased_final() && taa_frame_valid_ &&
        taa_history_tx_.is_valid())
    {
      auto saved_taa = std::make_unique<draw::Texture>("PathTracingPersistedTaa");
      draw::Texture::swap(taa_history_tx_, *saved_taa);
      history_.persisted_taa.history_tx = std::move(saved_taa);
      if (taa_outline_frame_valid_ && taa_outline_history_tx_.is_valid()) {
        auto saved_outline = std::make_unique<draw::Texture>("PathTracingPersistedTaaOutline");
        draw::Texture::swap(taa_outline_history_tx_, *saved_outline);
        history_.persisted_taa.outline_history_tx = std::move(saved_outline);
      }
      history_.persisted_taa.extent = inst_.render_buffers.extent_get();
      history_.persisted_taa.prev_jitter = taa_prev_jitter_;
      history_.persisted_taa.valid = true;
    }
    else {
      history_.persisted_taa.reset();
    }
    history_.last_render_frame = inst_.render->re->r.cfra;
    *animation_slot_ = std::move(history_);
  }
}

}  // namespace blender::eevee
