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
#include "eevee_sequence_render.hh"

namespace blender::eevee {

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
    if ((!use_reconstruction() || balance_rr_strata) &&
        !inst_.sampling.is_decoupled_coverage_active() && count > 1 && index >= 0 &&
        index < count)
    {
      return SequenceRenderModule::balanced_jitter_get(
          index, count, per_step, native_scale, true);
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
      (inst_.sampling.kept_sample_count() >= 8 || inst_.sampling.is_decoupled_coverage_active()) &&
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

void PathTracingModule::begin_render_frame(const char * /*view_name*/)
{
  /* Always reset animation_slot_ first so switching away from PT can never leave a dangling slot. */
  animation_slot_ = nullptr;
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
  animation_slot_ = inst_.sequence.acquire_pt_history_slot();
  if (animation_slot_ != nullptr) {
    const Render &render = *inst_.render->re;
    const uint32_t camera_uid = inst_.camera_orig_object ?
                                    inst_.camera_orig_object->id.session_uid :
                                    0;
    const int2 extent = inst_.film.film_extent_get();
    const int2 offset = inst_.film.film_offset_get();
    PathTracingHistory &previous = *animation_slot_;
    if (inst_.sequence.history_continuous() && !inst_.sequence.cut_detected() &&
        previous.nrd_session_started && previous.last_render_frame + 1 == render.r.cfra &&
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

  /* Mirror shared camera hard-cut detection result for PT history/denoiser resets
   * (applies to both sequence renders and ordinary F12 animations, M04). */
  if (inst_.sequence.cut_detected()) {
    sequence_cut_detected_ = true;
    invalidate_all_temporal_history();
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

  /* SequenceTAA and Volume history restoration are managed by SequenceRenderModule. */
}

void PathTracingModule::complete_render_frame()
{
  if (animation_slot_) {
    const float4x4 curr_o2w = (inst_.camera_eval_object != nullptr) ?
                                  inst_.camera_eval_object->object_to_world() :
                                  ((inst_.camera_orig_object != nullptr && inst_.depsgraph != nullptr) ?
                                       (DEG_get_evaluated(inst_.depsgraph, inst_.camera_orig_object) ?
                                            DEG_get_evaluated(inst_.depsgraph, inst_.camera_orig_object)->object_to_world() :
                                            inst_.camera.data_get().viewinv) :
                                       inst_.camera.data_get().viewinv);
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
    history_.last_render_frame = inst_.render->re->r.cfra;
    *animation_slot_ = std::move(history_);
    animation_slot_ = nullptr;
  }
}

}  // namespace blender::eevee
