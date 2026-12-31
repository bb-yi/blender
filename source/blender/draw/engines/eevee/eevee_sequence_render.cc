/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>

#include "BLI_math_base.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "DEG_depsgraph_query.hh"
#include "GPU_context.hh"
#include "GPU_dlss_rr.hh"
#include "GPU_nrd.hh"
#include "RE_engine.h"
#include "RE_pipeline.h"
#include "render_types.h"

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"
#include "eevee_raytrace.hh"
#include "eevee_sequence_render.hh"
#include "eevee_velocity.hh"
#include "eevee_volume.hh"

namespace blender::eevee {

void sequence_destroy_pt_denoiser_state(PathTracingHistory *pt_history)
{
  if (pt_history == nullptr) {
    return;
  }
#ifdef WITH_VULKAN_BACKEND
  gpu::dlss_rr_destroy_viewport(pt_history);
  gpu::oidn3_destroy_viewport(pt_history);
  gpu::nrd_destroy_viewport(pt_history);
#endif
}

SequenceViewHistory::SequenceViewHistory() = default;
SequenceViewHistory::~SequenceViewHistory()
{
  if (path_tracing) {
    sequence_destroy_pt_denoiser_state(path_tracing.get());
  }
}

namespace {

static constexpr size_t kMaxSequenceViewsPerContext = 16;

struct SequenceContextSession {
  uint64_t sequence_id = 0;
  uint64_t access_tick = 0;
  /* Use std::map so node addresses (and unique_ptr<PathTracingHistory> targets) stay stable. */
  std::map<SequenceViewKey, SequenceViewHistory> views;

  void clear()
  {
    views.clear();
  }

  void evict_if_needed(const SequenceViewKey &keep_key)
  {
    if (views.size() < kMaxSequenceViewsPerContext) {
      return;
    }
    if (views.find(keep_key) != views.end()) {
      return;
    }
    auto victim = views.end();
    for (auto it = views.begin(); it != views.end(); ++it) {
      if (it->second.in_use) {
        continue;
      }
      if (victim == views.end() || it->second.last_used_tick < victim->second.last_used_tick) {
        victim = it;
      }
    }
    if (victim != views.end()) {
      views.erase(victim);
    }
  }
};

static std::mutex g_session_mutex;
static std::map<GPUContext *, SequenceContextSession> g_sessions;

static void free_sequence_session(void *user_data)
{
  std::map<SequenceViewKey, SequenceViewHistory> to_free;
  {
    std::lock_guard lock(g_session_mutex);
    auto it = g_sessions.find(static_cast<GPUContext *>(user_data));
    if (it != g_sessions.end()) {
      to_free = std::move(it->second.views);
      g_sessions.erase(it);
    }
  }
  to_free.clear();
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

static bool copy_texture_to_owned(gpu::Texture *src,
                                  std::unique_ptr<draw::Texture> &dst,
                                  const char *name,
                                  eGPUTextureUsage usage)
{
  if (src == nullptr) {
    dst.reset();
    return false;
  }
  const int w = GPU_texture_width(src);
  const int h = GPU_texture_height(src);
  if (w <= 0 || h <= 0) {
    dst.reset();
    return false;
  }
  const gpu::TextureFormat fmt = GPU_texture_format(src);
  if (!dst) {
    dst = std::make_unique<draw::Texture>(name);
  }
  dst->ensure_2d(fmt, int2(w, h), usage);
  if (!dst->is_valid()) {
    dst.reset();
    return false;
  }
  GPU_texture_copy(*dst, src);
  return true;
}

static bool copy_texture_array_to_owned(gpu::Texture *src,
                                        std::unique_ptr<draw::Texture> &dst,
                                        const char *name,
                                        eGPUTextureUsage usage)
{
  if (src == nullptr) {
    dst.reset();
    return false;
  }
  const int w = GPU_texture_width(src);
  const int h = GPU_texture_height(src);
  const int layers = GPU_texture_depth(src);
  if (w <= 0 || h <= 0 || layers <= 0) {
    dst.reset();
    return false;
  }
  const gpu::TextureFormat fmt = GPU_texture_format(src);
  if (!dst) {
    dst = std::make_unique<draw::Texture>(name);
  }
  dst->ensure_2d_array(fmt, int2(w, h), layers, usage);
  if (!dst->is_valid()) {
    dst.reset();
    return false;
  }
  GPU_texture_copy(*dst, src);
  return true;
}

}  // namespace

SequenceRenderModule::SequenceRenderModule(Instance &inst) : inst_(inst) {}
SequenceRenderModule::~SequenceRenderModule()
{
  abort_frame();
}

float4x4 SequenceRenderModule::current_cam_o2w() const
{
  if (inst_.camera_eval_object != nullptr) {
    return inst_.camera_eval_object->object_to_world();
  }
  if (inst_.camera_orig_object != nullptr && inst_.depsgraph != nullptr) {
    if (const Object *eval_cam = DEG_get_evaluated(inst_.depsgraph, inst_.camera_orig_object)) {
      return eval_cam->object_to_world();
    }
  }
  return inst_.camera.data_get().viewinv;
}

void SequenceRenderModule::init()
{
  const Scene *scene = inst_.scene;
  const bool offline_image = !inst_.is_viewport() && inst_.is_image_render &&
                             !inst_.is_dlss_guide_render && !inst_.is_baking() &&
                             !inst_.is_color_bake && scene != nullptr;
  const bool use_rt = offline_image && ((scene->eevee.flag & SCE_EEVEE_SSR_ENABLED) != 0);

  if (inst_.path_tracing.enabled()) {
    backend_ = SequenceBackend::PathTracing;
  }
  else if (scene != nullptr &&
           scene->eevee.ray_tracing_method == RAYTRACE_EEVEE_METHOD_PROBE)
  {
    backend_ = SequenceBackend::Probe;
  }
  else {
    backend_ = SequenceBackend::Screen;
  }

  pt_seq_active_ = offline_image && inst_.path_tracing.enabled() &&
                   scene->eevee.pathtracing_seq_enable != 0;
  pt_seq_unbiased_ = pt_seq_active_ &&
                     scene->eevee.pathtracing_seq_mode == PATHTRACING_EEVEE_SEQ_UNBIASED_FINAL;
  screen_seq_active_ = use_rt && !inst_.path_tracing.enabled() &&
                       !inst_.path_tracing.pipeline_pending() &&
                       scene->eevee.raytracing_seq_enable != 0 &&
                       ELEM(backend_, SequenceBackend::Screen, SequenceBackend::Probe);
  has_anim_sequence_ = offline_image && inst_.render != nullptr && inst_.render->re != nullptr &&
                       inst_.render->re->animation_sequence_id != 0;
}

void SequenceRenderModule::begin_frame(const char *view_name)
{
  pending_volume_history_.reset();
  pending_screen_history_.reset();
  history_continuous_ = false;
  cut_detected_ = false;
  screen_cross_frame_imported_ = false;
  depth_captured_this_frame_ = false;
  fast_gi_captured_this_frame_ = false;
  screen_closures_captured_this_frame_ = false;
  volume_captured_this_frame_ = false;
  sequence_sample_offset_ = 0;
  taa_history_valid_ = false;
  taa_outline_history_valid_ = false;
  taa_has_prev_ = false;
  frame_active_ = true;
  frame_committed_ = false;
  slot_ = nullptr;

  if (!has_anim_sequence_) {
    /* Non-animation single-frame F12 still honors warm-up / cold discard for active sequences. */
    if (pt_seq_active_ && !pt_seq_unbiased_) {
      const SceneEEVEE &eevee = inst_.scene->eevee;
      const int warmup = std::clamp(eevee.pathtracing_seq_warmup, 0, 32);
      const int cold = std::clamp(eevee.pathtracing_seq_discard_first, 0, 64);
      inst_.sampling.set_discard_count(uint64_t(warmup + cold));
    }
    else if (screen_seq_active_) {
      const SceneEEVEE &eevee = inst_.scene->eevee;
      const int warmup = std::clamp(eevee.raytracing_seq_warmup, 0, 32);
      const int cold = std::clamp(eevee.raytracing_seq_discard_first, 0, 64);
      inst_.sampling.set_discard_count(uint64_t(warmup + cold));
    }
    inst_.sampling.set_sequence_sample_offset(0);
    return;
  }

  const Render &render = *inst_.render->re;
  const Scene *input_scene = DEG_get_input_scene(inst_.depsgraph);
  const uint32_t scene_uid = input_scene ? input_scene->id.session_uid : 0;
  const uint32_t camera_uid = inst_.camera_orig_object ?
                                  inst_.camera_orig_object->id.session_uid :
                                  0;
  const int2 display_extent = inst_.film.display_extent_get();
  const int2 film_extent = inst_.film.film_extent_get();
  const int2 film_offset = inst_.film.film_offset_get();
  const int2 render_extent = inst_.film.render_extent_get();
  const int camera_type = int(inst_.camera.data_get().type);
  const bool has_mblur = inst_.motion_blur.is_requested();

  current_frame_.sequence_id = render.animation_sequence_id;
  current_frame_.frame = render.r.cfra;
  current_frame_.subframe = inst_.scene ? inst_.scene->r.subframe : 0.0f;
  current_frame_.camera_uid = camera_uid;
  current_frame_.camera_type = camera_type;
  current_frame_.backend = backend_;
  current_frame_.display_extent = display_extent;
  current_frame_.film_extent = film_extent;
  current_frame_.film_offset = film_offset;
  current_frame_.render_extent = render_extent;
  current_frame_.motion_blur = has_mblur;
  current_frame_.seq_active = any_sequence_active();

  GPUContext *context = GPU_context_active_get();
  if (context == nullptr) {
    return;
  }

  const SequenceViewKey key{
      scene_uid,
      inst_.view_layer ? std::string(inst_.view_layer->name) : std::string(),
      view_name ? std::string(view_name) : std::string(),
  };

  std::map<SequenceViewKey, SequenceViewHistory> retired_views;
  {
    std::lock_guard lock(g_session_mutex);
    auto [it, inserted] = g_sessions.try_emplace(context);
    if (inserted) {
      GPU_context_free_callback_add(free_sequence_session, context);
    }
    SequenceContextSession &session = it->second;
    if (session.sequence_id != render.animation_sequence_id) {
      /* Move only non-borrowed slots out so destructors never run under g_session_mutex
       * and re-entrant borrows are never invalidated. */
      for (auto vit = session.views.begin(); vit != session.views.end();) {
        if (!vit->second.in_use) {
          auto nh = session.views.extract(vit++);
          retired_views.insert(std::move(nh));
        }
        else {
          ++vit;
        }
      }
      session.sequence_id = render.animation_sequence_id;
    }
    session.evict_if_needed(key);
    SequenceViewHistory &entry = session.views[key];
    if (entry.in_use) {
      /* Guard against overlapping re-entrant borrows on the same GPUContext + key. */
      return;
    }
    entry.last_used_tick = ++session.access_tick;
    entry.in_use = true;
    slot_ = &entry;
  }
  retired_views.clear();

  SequenceViewHistory &prev = *slot_;
  const bool backend_changed = prev.last_frame.backend != backend_;
  if (backend_changed && prev.path_tracing) {
    sequence_destroy_pt_denoiser_state(prev.path_tracing.get());
    prev.path_tracing.reset();
  }
  const bool continuous = prev.committed && prev.last_frame.frame + 1 == render.r.cfra &&
                          prev.last_frame.camera_uid == camera_uid &&
                          prev.last_frame.camera_type == camera_type &&
                          prev.last_frame.backend == backend_ &&
                          prev.last_frame.seq_active == current_frame_.seq_active &&
                          prev.last_frame.motion_blur == has_mblur &&
                          prev.last_frame.display_extent == display_extent &&
                          prev.last_frame.film_extent == film_extent &&
                          prev.last_frame.film_offset == film_offset &&
                          prev.last_frame.render_extent == render_extent;
  /* Invalidate immediately on acquisition so aborted/failed frames never leave stale state. */
  prev.committed = false;

  if (!continuous) {
    prev.has_cam_pose = false;
    prev.has_last_camera_data = false;
    prev.sequence_sample_counter = 0;
    prev.volume.reset();
    prev.screen.reset();
    prev.taa.reset();
    prev.velocity.reset();
  }
  else {
    history_continuous_ = true;
  }

  /* Camera hard-cut detection across consecutive animation frames (including non-sequence F12, M04). */
  if (history_continuous_ && prev.has_cam_pose) {
    const SceneEEVEE &eevee = inst_.scene->eevee;
    const float4x4 curr_o2w = current_cam_o2w();
    const float3 cam_pos = curr_o2w.location();
    const float3x3 r_prev = orthonormal_rot3(prev.prev_cam_viewinv);
    const float3x3 r_curr = orthonormal_rot3(curr_o2w);
    const float3x3 r_rel = math::transpose(r_prev) * r_curr;
    const float trace_r = r_rel[0][0] + r_rel[1][1] + r_rel[2][2];
    const float cos_ang = std::clamp(0.5f * (trace_r - 1.0f), -1.0f, 1.0f);
    const float ang_deg = acosf(cos_ang) * (180.0f / float(M_PI));
    const float dist = math::distance(cam_pos, prev.prev_cam_pos);
    const float cut_dist = any_sequence_active() ?
                               (pt_seq_active_ ? eevee.pathtracing_seq_cut_distance :
                                                 eevee.raytracing_seq_cut_distance) :
                               (eevee.pathtracing_seq_cut_distance > 0.0f ?
                                    eevee.pathtracing_seq_cut_distance :
                                    10.0f);
    const float cut_ang = any_sequence_active() ?
                              (pt_seq_active_ ? eevee.pathtracing_seq_cut_angle :
                                                eevee.raytracing_seq_cut_angle) :
                              (eevee.pathtracing_seq_cut_angle > 0.0f ?
                                   eevee.pathtracing_seq_cut_angle :
                                   90.0f);
    if ((cut_dist > 0.0f && dist > cut_dist) || (cut_ang > 0.0f && ang_deg > cut_ang)) {
      cut_detected_ = true;
      history_continuous_ = false;
      prev.has_last_camera_data = false;
      prev.sequence_sample_counter = 0;
      prev.volume.reset();
      prev.screen.reset();
      prev.taa.reset();
      prev.velocity.reset();
    }
  }

  /* Advance progressive sequence sample offset strictly for active Screen sequences. */
  if (screen_seq_active_ && history_continuous_ && !cut_detected_) {
    sequence_sample_offset_ = prev.sequence_sample_counter;
  }
  else {
    sequence_sample_offset_ = 0;
  }
  inst_.sampling.set_sequence_sample_offset(sequence_sample_offset_);

  /* Stage persistent 3D volume history if compatible. */
  if (prev.volume && prev.volume->valid && volume_history_enabled() && history_continuous_ &&
      !cut_detected_)
  {
    pending_volume_history_ = std::move(prev.volume);
  }
  else {
    prev.volume.reset();
  }

  /* Stage persistent Screen Tracing Opaque history (non-panoramic, non-mblur). */
  if (screen_seq_active_ && prev.screen && prev.screen->valid && history_continuous_ &&
      !cut_detected_ && !has_mblur && !inst_.camera.is_panoramic() &&
      prev.screen->extent == render_extent)
  {
    pending_screen_history_ = std::move(prev.screen);
    screen_cross_frame_imported_ = true;
  }
  else {
    prev.screen.reset();
  }

  /* Stage persistent post-composite SequenceTAA history across continuous frames. */
  if (any_sequence_active() && !pt_seq_unbiased_ && prev.taa && prev.taa->valid &&
      history_continuous_ && !cut_detected_ && !inst_.camera.is_panoramic() &&
      prev.taa->extent == render_extent && prev.taa->history_tx &&
      prev.taa->history_tx->is_valid())
  {
    draw::Texture::swap(taa_history_tx_, *prev.taa->history_tx);
    taa_history_valid_ = true;
    if (prev.taa->outline_history_tx && prev.taa->outline_history_tx->is_valid()) {
      draw::Texture::swap(taa_outline_history_tx_, *prev.taa->outline_history_tx);
      taa_outline_history_valid_ = true;
    }
    taa_prev_jitter_ = prev.taa->prev_jitter;
    taa_prev_world_to_view_ = prev.taa->prev_world_to_view;
    taa_prev_view_to_clip_ = prev.taa->prev_view_to_clip;
    taa_has_prev_ = prev.taa->has_prev;
  }
  prev.taa.reset();

  /* Configure per-frame warm-up / cold-sample discard budget. */
  if (pt_seq_active_ && !pt_seq_unbiased_) {
    const SceneEEVEE &eevee = inst_.scene->eevee;
    const bool need_warmup = !history_continuous_ || cut_detected_;
    const int warmup = need_warmup ? std::clamp(eevee.pathtracing_seq_warmup, 0, 32) : 0;
    const int cold = std::clamp(eevee.pathtracing_seq_discard_first, 0, 64);
    inst_.sampling.set_discard_count(uint64_t(warmup + cold));
  }
  else if (screen_seq_active_) {
    const SceneEEVEE &eevee = inst_.scene->eevee;
    const bool need_warmup = !history_continuous_ || cut_detected_;
    const int warmup = need_warmup ? std::clamp(eevee.raytracing_seq_warmup, 0, 32) : 0;
    const int cold = std::clamp(eevee.raytracing_seq_discard_first, 0, 64);
    inst_.sampling.set_discard_count(uint64_t(warmup + cold));
  }
}

void SequenceRenderModule::restart_current_frame_attempt()
{
  /* Same-frame retry (e.g. DLSS SR fallback to native): discard partial working histories
   * without committing or advancing sequence counters. */
  pending_volume_history_.reset();
  pending_screen_history_.reset();
  screen_cross_frame_imported_ = false;
  history_continuous_ = false;
  sequence_sample_offset_ = 0;
  taa_history_valid_ = false;
  taa_outline_history_valid_ = false;
  taa_has_prev_ = false;
  if (slot_) {
    slot_->volume.reset();
    slot_->screen.reset();
    slot_->taa.reset();
    slot_->velocity.reset();
  }
  inst_.main_view.opaque_rt_buffer().invalidate_history();
  inst_.sampling.set_sequence_sample_offset(0);
}

void SequenceRenderModule::refresh_after_native_retry()
{
  current_frame_.display_extent = inst_.film.display_extent_get();
  current_frame_.film_extent = inst_.film.film_extent_get();
  current_frame_.film_offset = inst_.film.film_offset_get();
  current_frame_.render_extent = inst_.film.render_extent_get();
  current_frame_.camera_type = int(inst_.camera.data_get().type);
  current_frame_.motion_blur = inst_.motion_blur.is_requested();
  current_frame_.seq_active = any_sequence_active();
  sequence_sample_offset_ = 0;
  inst_.sampling.set_sequence_sample_offset(0);
  if (screen_seq_active_ && inst_.scene != nullptr) {
    const SceneEEVEE &eevee = inst_.scene->eevee;
    const int warmup = std::clamp(eevee.raytracing_seq_warmup, 0, 32);
    const int cold = std::clamp(eevee.raytracing_seq_discard_first, 0, 64);
    inst_.sampling.set_discard_count(uint64_t(warmup + cold));
  }
}

void SequenceRenderModule::invalidate_taa_history()
{
  taa_history_valid_ = false;
  taa_outline_history_valid_ = false;
  taa_has_prev_ = false;
}

PathTracingHistory *SequenceRenderModule::acquire_pt_history_slot()
{
  if (slot_ == nullptr) {
    return nullptr;
  }
  if (!slot_->path_tracing) {
    slot_->path_tracing = std::make_unique<PathTracingHistory>();
  }
  return slot_->path_tracing.get();
}

void SequenceRenderModule::release_pt_history_slot()
{
  /* Slot remains owned by SequenceRenderSession until evicted or context freed. */
}

void SequenceRenderModule::commit_frame()
{
  pending_volume_history_.reset();
  pending_screen_history_.reset();

  if (!frame_active_ || frame_committed_) {
    return;
  }
  frame_committed_ = true;
  frame_active_ = false;

  if (slot_ == nullptr) {
    return;
  }

  /* Save camera pose for next frame's hard-cut check. */
  const float4x4 curr_o2w = current_cam_o2w();
  slot_->prev_cam_viewinv = curr_o2w;
  slot_->prev_cam_pos = curr_o2w.location();
  const float3 fwd_raw = -float3(curr_o2w.z_axis());
  slot_->prev_cam_forward = math::length_squared(fwd_raw) > 1e-12f ?
                                math::normalize(fwd_raw) :
                                float3(0.0f, 0.0f, -1.0f);
  slot_->has_cam_pose = true;
  if (!inst_.camera.is_panoramic() && !current_frame_.motion_blur && inst_.scene != nullptr) {
    slot_->last_camera_data = inst_.camera.data_get();
    slot_->last_camera_time = inst_.scene->r.cfra + inst_.scene->r.subframe;
    slot_->has_last_camera_data = slot_->last_camera_data.initialized;
  }
  else {
    slot_->has_last_camera_data = false;
  }
  if (screen_seq_active_) {
    slot_->sequence_sample_counter = sequence_sample_offset_ + inst_.sampling.sample_index();
  }
  else {
    slot_->sequence_sample_counter = 0;
  }

  /* Let PathTracingModule and DlssSrModule persist their own state when enabled. */
  if (inst_.path_tracing.enabled()) {
    inst_.path_tracing.complete_render_frame();
  }
  inst_.dlss_sr.complete_offline_frame();

  /* Export 3D froxel volume history for both PT and Screen/Probe sequences (H-11: only if updated). */
  if (volume_history_enabled() && volume_captured_this_frame_) {
    auto vh = std::make_unique<VolumePersistentHistory>();
    if (inst_.volume.export_sequence_history(vh->scatter_tx,
                                             vh->extinction_tx,
                                             vh->tex_size,
                                             vh->history_viewmat,
                                             vh->history_winmat_stable,
                                             vh->history_depth_near,
                                             vh->history_depth_far,
                                             vh->history_depth_distribution,
                                             vh->history_frame_count,
                                             vh->history_camera_is_perspective))
    {
      vh->valid = true;
      slot_->volume = std::move(vh);
    }
    else {
      slot_->volume.reset();
    }
  }
  else {
    slot_->volume.reset();
  }

  /* Export Screen Tracing Opaque history (non-panoramic, non-mblur). */
  if (screen_seq_active_ && !inst_.camera.is_panoramic() && !current_frame_.motion_blur) {
    RayTraceBuffer &rt_buf = inst_.main_view.opaque_rt_buffer();
    const int2 extent = current_frame_.render_extent;
    auto sh = std::make_unique<ScreenTracingHistory>();
    sh->extent = extent;
    sh->feedback_persmat = rt_buf.history_persmat;
    sh->prev_jitter = inst_.main_view.last_render_jitter();

    const eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ |
                                     GPU_TEXTURE_USAGE_SHADER_WRITE;

    bool any_exported = false;
    if (screen_closures_captured_this_frame_ && rt_buf.radiance_feedback_tx.is_valid() &&
        rt_buf.radiance_feedback_tx.size().xy() == extent)
    {
      sh->radiance_feedback_tx = std::make_unique<draw::Texture>("SeqScreenFeedback");
      draw::Texture::swap(rt_buf.radiance_feedback_tx, *sh->radiance_feedback_tx);
      any_exported = true;
    }

    if (depth_captured_this_frame_ && rt_buf.prev_depth_tx.is_valid() &&
        rt_buf.prev_depth_tx.size().xy() == extent)
    {
      sh->prev_depth_tx = std::make_unique<draw::Texture>("SeqScreenPrevDepth");
      draw::Texture::swap(rt_buf.prev_depth_tx, *sh->prev_depth_tx);
    }

    if (fast_gi_captured_this_frame_ && rt_buf.fast_gi_history_valid &&
        rt_buf.fast_gi_history_extent.x > 0 && rt_buf.fast_gi_history_extent.y > 0)
    {
      bool all_fg_valid = true;
      for (int i = 0; i < 4; i++) {
        all_fg_valid &= (rt_buf.fast_gi_history_tx[i].is_valid() &&
                         rt_buf.fast_gi_history_tx[i].size().xy() ==
                             rt_buf.fast_gi_history_extent);
      }
      if (all_fg_valid) {
        for (int i = 0; i < 4; i++) {
          sh->fast_gi_history_tx[i] = std::make_unique<draw::Texture>("SeqScreenFastGiHist");
          draw::Texture::swap(rt_buf.fast_gi_history_tx[i], *sh->fast_gi_history_tx[i]);
        }
        sh->fast_gi_extent = rt_buf.fast_gi_history_extent;
        sh->fast_gi_bias = rt_buf.fast_gi_history_bias;
        sh->fast_gi_persmat = rt_buf.fast_gi_history_persmat;
        sh->fast_gi_viewinv = rt_buf.fast_gi_history_viewinv;
        sh->fast_gi_valid = true;
        any_exported = true;
      }
    }

    for (int i = 0; i < 3; i++) {
      if (!screen_closures_captured_this_frame_) {
        continue;
      }
      RayTraceBuffer::DenoiseBuffer &src = rt_buf.closures[i];
      ScreenDenoiseHistory &dst = sh->closures[i];
      dst.history_persmat = src.history_persmat;
      if (!src.valid_history || !src.radiance_history_tx.is_valid() ||
          !src.tilemask_history_tx.is_valid())
      {
        continue;
      }
      if (GPU_texture_width(src.radiance_history_tx) != extent.x ||
          GPU_texture_height(src.radiance_history_tx) != extent.y)
      {
        continue;
      }
      bool ok = copy_texture_to_owned(
          src.radiance_history_tx, dst.radiance_history_tx, "SeqScreenRadHist", usage_rw);
      ok &= copy_texture_array_to_owned(
          src.tilemask_history_tx, dst.tilemask_history_tx, "SeqScreenTileHist", usage_rw);
      if (ok) {
        if (src.variance_history_tx.is_valid() &&
            GPU_texture_width(src.variance_history_tx) == extent.x &&
            GPU_texture_height(src.variance_history_tx) == extent.y)
        {
          dst.has_variance = copy_texture_to_owned(
              src.variance_history_tx, dst.variance_history_tx, "SeqScreenVarHist", usage_rw);
        }
        if (src.signature_history_tx.is_valid() &&
            GPU_texture_width(src.signature_history_tx) == extent.x &&
            GPU_texture_height(src.signature_history_tx) == extent.y)
        {
          dst.has_signature = copy_texture_to_owned(
              src.signature_history_tx, dst.signature_history_tx, "SeqScreenSigHist", usage_rw);
        }
        dst.valid_history = true;
        any_exported = true;
      }
      else {
        dst.reset();
      }
    }

    if (any_exported) {
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
      sh->valid = true;
      slot_->screen = std::move(sh);
    }
    else {
      slot_->screen.reset();
    }
  }
  else {
    slot_->screen.reset();
  }

  /* Export persistent post-composite SequenceTAA history. */
  if (any_sequence_active() && !pt_seq_unbiased_ && taa_history_valid_ &&
      taa_history_tx_.is_valid() && taa_history_tx_.size().xy() == current_frame_.render_extent)
  {
    auto th = std::make_unique<SequenceTaaHistory>();
    th->history_tx = std::make_unique<draw::Texture>("SeqTaaPersisted");
    draw::Texture::swap(taa_history_tx_, *th->history_tx);
    if (taa_outline_history_valid_ && taa_outline_history_tx_.is_valid() &&
        taa_outline_history_tx_.size().xy() == current_frame_.render_extent)
    {
      th->outline_history_tx = std::make_unique<draw::Texture>("SeqTaaOutlinePersisted");
      draw::Texture::swap(taa_outline_history_tx_, *th->outline_history_tx);
    }
    th->extent = current_frame_.render_extent;
    th->prev_jitter = taa_prev_jitter_;
    th->prev_world_to_view = taa_prev_world_to_view_;
    th->prev_view_to_clip = taa_prev_view_to_clip_;
    th->has_prev = taa_has_prev_;
    th->valid = true;
    slot_->taa = std::move(th);
  }
  else {
    slot_->taa.reset();
  }

  /* Export Velocity STEP_CURRENT for next frame's STEP_PREVIOUS reuse (S1). */
  if (screen_seq_active_ && !current_frame_.motion_blur && !inst_.camera.is_panoramic() &&
      std::getenv("EEVEE_SCREEN_SEQ_NO_VEL_REUSE") == nullptr)
  {
    auto vp = std::make_unique<VelocityPersistentStep>();
    if (inst_.velocity.export_current_step_for_sequence(*vp)) {
      slot_->velocity = std::move(vp);
    }
    else {
      slot_->velocity.reset();
    }
  }
  else {
    slot_->velocity.reset();
  }

  slot_->last_frame = current_frame_;
  slot_->committed = true;
  {
    std::lock_guard lock(g_session_mutex);
    slot_->in_use = false;
  }
  slot_ = nullptr;
}

void SequenceRenderModule::abort_frame()
{
  pending_volume_history_.reset();
  pending_screen_history_.reset();
  screen_cross_frame_imported_ = false;
  depth_captured_this_frame_ = false;
  fast_gi_captured_this_frame_ = false;
  screen_closures_captured_this_frame_ = false;
  volume_captured_this_frame_ = false;
  if (!frame_active_ || frame_committed_) {
    return;
  }
  frame_active_ = false;
  if (slot_ != nullptr) {
    /* Reset PT denoiser session state tied to this slot so next frame starts clean. */
    if (slot_->path_tracing) {
      sequence_destroy_pt_denoiser_state(slot_->path_tracing.get());
      slot_->path_tracing->nrd_session_started = false;
      slot_->path_tracing->persisted_sharc_buf.reset();
      slot_->path_tracing->persisted_rpte.reset();
      slot_->path_tracing->persisted_components.reset();
      slot_->path_tracing->has_prev = false;
    }
    slot_->volume.reset();
    slot_->screen.reset();
    slot_->taa.reset();
    slot_->velocity.reset();
    slot_->has_last_camera_data = false;
    slot_->committed = false;
    {
      std::lock_guard lock(g_session_mutex);
      slot_->in_use = false;
    }
    slot_ = nullptr;
  }
}

bool SequenceRenderModule::should_discard_film_sample() const
{
  if (!any_sequence_active() || inst_.sampling.discard_count() == 0) {
    return false;
  }
  return inst_.sampling.sample_index() <= inst_.sampling.discard_count();
}

bool SequenceRenderModule::is_first_kept_sequence_sample() const
{
  if (!any_sequence_active()) {
    return false;
  }
  return inst_.sampling.sample_index() == inst_.sampling.discard_count() + 1;
}

bool SequenceRenderModule::should_capture_final_history() const
{
  if (!any_sequence_active()) {
    return true;
  }
  const uint64_t total = inst_.sampling.kept_sample_count() + inst_.sampling.discard_count();
  return inst_.sampling.sample_index() >= total || inst_.sampling.finished();
}

bool SequenceRenderModule::try_restore_prev_camera_for_sequence(CameraData &r_prev_cam,
                                                                float &r_prev_time,
                                                                float initial_time) const
{
  if (!has_anim_sequence_ || !history_continuous_ || cut_detected_ || slot_ == nullptr ||
      !slot_->has_last_camera_data || !slot_->last_camera_data.initialized)
  {
    return false;
  }
  if (fabsf(initial_time - (slot_->last_camera_time + 1.0f)) >= 1e-4f) {
    return false;
  }
  r_prev_cam = slot_->last_camera_data;
  r_prev_time = slot_->last_camera_time;
  return true;
}

bool SequenceRenderModule::volume_reuse_active() const
{
  return screen_seq_active_ && inst_.scene != nullptr &&
         inst_.scene->eevee.raytracing_seq_reuse_volume != 0 && !inst_.camera.is_panoramic() &&
         inst_.sampling.kept_sample_count() > 1;
}

bool SequenceRenderModule::screen_sequence_taa_active() const
{
  return screen_seq_active_ && inst_.sampling.kept_sample_count() <= 1 &&
         !inst_.dlss_sr.active() && !inst_.camera.is_panoramic() &&
         !inst_.motion_blur.is_requested() && std::getenv("EEVEE_SEQ_NO_TAA") == nullptr;
}

bool SequenceRenderModule::try_restore_velocity_step(VelocityModule &velocity, float initial_time)
{
  if (!screen_seq_active_ || !has_anim_sequence_ || inst_.motion_blur.is_requested() ||
      inst_.camera.is_panoramic() || std::getenv("EEVEE_SCREEN_SEQ_NO_VEL_REUSE") != nullptr)
  {
    return false;
  }
  GPUContext *context = GPU_context_active_get();
  if (context == nullptr || inst_.render == nullptr || inst_.render->re == nullptr) {
    return false;
  }
  Render &render = *inst_.render->re;
  const Scene *input_scene = DEG_get_input_scene(inst_.depsgraph);
  const uint32_t scene_uid = input_scene ? input_scene->id.session_uid : 0;
  const uint32_t camera_uid = inst_.camera_orig_object ?
                                  inst_.camera_orig_object->id.session_uid :
                                  0;
  const char *view_name = RE_GetActiveRenderView(&render);
  const SequenceViewKey key{
      scene_uid,
      inst_.view_layer ? std::string(inst_.view_layer->name) : std::string(),
      view_name ? std::string(view_name) : std::string(),
  };
  std::unique_ptr<VelocityPersistentStep> restored;
  {
    std::lock_guard lock(g_session_mutex);
    auto sess_it = g_sessions.find(context);
    if (sess_it == g_sessions.end() || sess_it->second.sequence_id != render.animation_sequence_id)
    {
      return false;
    }
    auto view_it = sess_it->second.views.find(key);
    if (view_it == sess_it->second.views.end()) {
      return false;
    }
    SequenceViewHistory &prev = view_it->second;
    if (!prev.committed || prev.last_frame.frame + 1 != render.r.cfra ||
        prev.last_frame.camera_uid != camera_uid || prev.last_frame.backend != backend_ ||
        !prev.last_frame.seq_active || prev.last_frame.motion_blur || !prev.velocity ||
        !prev.velocity->valid || fabsf(initial_time - (prev.velocity->step_time + 1.0f)) >= 1e-4f)
    {
      return false;
    }
    restored = std::move(prev.velocity);
  }
  return restored && velocity.import_previous_step_from_sequence(*restored);
}

bool SequenceRenderModule::volume_history_enabled() const
{
  if (inst_.scene == nullptr || inst_.camera.is_panoramic() || !inst_.is_image_render ||
      inst_.is_viewport())
  {
    return false;
  }
  if (pt_seq_active_ && !pt_seq_unbiased_) {
    return true;
  }
  return screen_seq_active_ && inst_.scene->eevee.raytracing_seq_reuse_volume != 0;
}

bool SequenceRenderModule::can_reuse_volume_compute() const
{
  if (!screen_seq_active_ || inst_.scene == nullptr ||
      inst_.scene->eevee.raytracing_seq_reuse_volume == 0 || inst_.camera.is_panoramic())
  {
    return false;
  }
  /* Reuse the first kept sample's volume scatter/integration across intra-frame coverage samples. */
  return inst_.sampling.kept_sample_count() > 1 && !should_discard_film_sample() &&
         !is_first_kept_sequence_sample();
}

void SequenceRenderModule::consume_pending_volume_history(VolumeModule &volume)
{
  if (!pending_volume_history_ || !pending_volume_history_->valid) {
    pending_volume_history_.reset();
    return;
  }
  std::unique_ptr<VolumePersistentHistory> vh = std::move(pending_volume_history_);
  pending_volume_history_.reset();
  if (vh->scatter_tx && vh->extinction_tx && vh->scatter_tx->is_valid() &&
      vh->extinction_tx->is_valid())
  {
    volume.restore_sequence_history(*vh->scatter_tx,
                                    *vh->extinction_tx,
                                    vh->tex_size,
                                    vh->history_viewmat,
                                    vh->history_winmat_stable,
                                    vh->history_depth_near,
                                    vh->history_depth_far,
                                    vh->history_depth_distribution,
                                    vh->history_frame_count,
                                    vh->history_camera_is_perspective);
  }
}

bool SequenceRenderModule::screen_cross_frame_sample_active() const
{
  return screen_seq_active_ && screen_cross_frame_imported_ && history_continuous_ &&
         !cut_detected_ && !current_frame_.motion_blur && !inst_.camera.is_panoramic() &&
         inst_.sampling.sample_index() == 1;
}

void SequenceRenderModule::render_sequence_taa(draw::View &render_view,
                                               const draw::View &main_view,
                                               const float2 &curr_jitter,
                                               gpu::Texture *outline_tx,
                                               gpu::Texture *outline_depth_tx,
                                               gpu::Texture *outline_velocity_tx)
{
  const bool pt_taa = pt_seq_active_ && !pt_seq_unbiased_ &&
                      inst_.path_tracing.denoise_enabled() &&
                      inst_.sampling.kept_sample_count() <= 1 &&
                      !inst_.path_tracing.debug_view_active() && !inst_.camera.is_panoramic() &&
                      std::getenv("EEVEE_PT_NO_TAA") == nullptr &&
                      std::getenv("EEVEE_SEQ_NO_TAA") == nullptr;
  const bool screen_taa = screen_sequence_taa_active();
  if (!pt_taa && !screen_taa) {
    taa_history_valid_ = false;
    taa_outline_history_valid_ = false;
    return;
  }

  RenderBuffers &rb = inst_.render_buffers;
  const int2 extent = rb.extent_get();
  if (extent.x <= 0 || extent.y <= 0 || !rb.combined_tx.is_valid()) {
    return;
  }

  const GPUSamplerState linear_filter = {GPU_SAMPLER_FILTERING_LINEAR};
  const eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  const bool resized_hist = taa_history_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, extent, usage_rw);
  taa_scratch_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, usage_rw);
  if (!taa_history_tx_.is_valid() || !taa_scratch_tx_.is_valid()) {
    taa_history_valid_ = false;
    taa_outline_history_valid_ = false;
    return;
  }

  const bool cut_first_taa = cut_detected_ && (inst_.sampling.sample_index() <= 1);
  const bool valid_history = !resized_hist && taa_history_valid_ && taa_has_prev_ &&
                             !cut_first_taa;
  const float2 jitter_delta = valid_history ? (taa_prev_jitter_ - curr_jitter) : float2(0.0f);
  const float min_blend = 0.10f;

  const float4x4 curr_viewmat = main_view.viewmat();
  const float4x4 curr_winmat = main_view.winmat();
  taa_data_buf_.curr_world_to_view = curr_viewmat;
  taa_data_buf_.curr_view_to_clip = curr_winmat;
  taa_data_buf_.prev_world_to_view = taa_has_prev_ ? taa_prev_world_to_view_ : curr_viewmat;
  taa_data_buf_.prev_view_to_clip = taa_has_prev_ ? taa_prev_view_to_clip_ : curr_winmat;
  taa_data_buf_.push_update();

  /* Apply cross-frame deform MV only on the first physical sample consuming previous frame's
   * history (prevents double-applying frame motion after warmup samples). */
  const bool screen_cross_mv = screen_taa && inst_.sampling.sample_index() == 1 &&
                               history_continuous_ && !cut_detected_;
  const float2 velocity_scale = pt_taa ? inst_.path_tracing.taa_velocity_scale() :
                                         (screen_cross_mv ? float2(1.0f, 0.0f) : float2(0.0f));
  const bool use_deform_mv = pt_taa ? inst_.path_tracing.taa_use_deform_mv() :
                                      (screen_cross_mv && inst_.scene != nullptr &&
                                       inst_.scene->eevee.raytracing_seq_use_deform_mv != 0);

  taa_pass_.init();
  taa_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_TAA));
  taa_pass_.bind_ubo("taa_data", &taa_data_buf_);
  taa_pass_.bind_texture("in_color_tx", &rb.combined_tx);
  taa_pass_.bind_texture("in_history_tx", &taa_history_tx_, linear_filter);
  taa_pass_.bind_texture("in_depth_tx", &rb.depth_tx);
  taa_pass_.bind_texture("in_vector_tx", &rb.vector_tx);
  taa_pass_.bind_image("out_color_img", &taa_scratch_tx_);
  taa_pass_.push_constant("history_valid", valid_history);
  taa_pass_.push_constant("jitter_delta", jitter_delta);
  taa_pass_.push_constant("min_blend", min_blend);
  taa_pass_.push_constant("velocity_scale", velocity_scale);
  taa_pass_.push_constant("use_deform_mv", use_deform_mv);
  taa_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                    GPU_BARRIER_FRAMEBUFFER);
  taa_pass_.dispatch(int3((extent.x + 7) / 8, (extent.y + 7) / 8, 1));
  taa_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                    GPU_BARRIER_TEXTURE_UPDATE);
  inst_.manager->submit(taa_pass_, render_view);

  GPU_texture_copy(rb.combined_tx, taa_scratch_tx_);
  draw::Texture::swap(taa_history_tx_, taa_scratch_tx_);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_FRAMEBUFFER);

  if (outline_tx != nullptr && GPU_texture_width(outline_tx) == extent.x &&
      GPU_texture_height(outline_tx) == extent.y &&
      GPU_texture_format(outline_tx) == gpu::TextureFormat::SFLOAT_16_16_16_16)
  {
    const bool resized_outline = taa_outline_history_tx_.ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, usage_rw);
    if (!taa_outline_history_tx_.is_valid()) {
      taa_outline_history_valid_ = false;
    }
    else {
      const bool valid_outline_history = !resized_outline && taa_outline_history_valid_ &&
                                         taa_has_prev_ && !cut_first_taa;
      const float2 outline_jitter_delta = valid_outline_history ? (taa_prev_jitter_ - curr_jitter) :
                                                                  float2(0.0f);
      gpu::Texture *out_depth = (outline_depth_tx != nullptr &&
                                 GPU_texture_width(outline_depth_tx) == extent.x &&
                                 GPU_texture_height(outline_depth_tx) == extent.y) ?
                                    outline_depth_tx :
                                    rb.depth_tx.gpu_texture();
      gpu::Texture *out_vel = (outline_velocity_tx != nullptr &&
                               GPU_texture_width(outline_velocity_tx) == extent.x &&
                               GPU_texture_height(outline_velocity_tx) == extent.y) ?
                                  outline_velocity_tx :
                                  rb.vector_tx.gpu_texture();

      taa_outline_pass_.init();
      taa_outline_pass_.shader_set(inst_.shaders.static_shader_get(PATHTRACING_TAA));
      taa_outline_pass_.bind_ubo("taa_data", &taa_data_buf_);
      taa_outline_pass_.bind_texture("in_color_tx", outline_tx);
      taa_outline_pass_.bind_texture("in_history_tx", &taa_outline_history_tx_, linear_filter);
      taa_outline_pass_.bind_texture("in_depth_tx", out_depth);
      taa_outline_pass_.bind_texture("in_vector_tx", out_vel);
      taa_outline_pass_.bind_image("out_color_img", &taa_scratch_tx_);
      taa_outline_pass_.push_constant("history_valid", valid_outline_history);
      taa_outline_pass_.push_constant("jitter_delta", outline_jitter_delta);
      taa_outline_pass_.push_constant("min_blend", min_blend);
      taa_outline_pass_.push_constant("velocity_scale", velocity_scale);
      taa_outline_pass_.push_constant("use_deform_mv", use_deform_mv);
      taa_outline_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                                GPU_BARRIER_FRAMEBUFFER);
      taa_outline_pass_.dispatch(int3((extent.x + 7) / 8, (extent.y + 7) / 8, 1));
      taa_outline_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                                GPU_BARRIER_TEXTURE_UPDATE);
      inst_.manager->submit(taa_outline_pass_, render_view);

      GPU_texture_copy(outline_tx, taa_scratch_tx_);
      draw::Texture::swap(taa_outline_history_tx_, taa_scratch_tx_);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                         GPU_BARRIER_FRAMEBUFFER);
      taa_outline_history_valid_ = true;
    }
  }
  else {
    taa_outline_history_valid_ = false;
  }

  taa_prev_jitter_ = curr_jitter;
  taa_prev_world_to_view_ = curr_viewmat;
  taa_prev_view_to_clip_ = curr_winmat;
  taa_has_prev_ = true;
  taa_history_valid_ = true;
}

MotionRequirement SequenceRenderModule::motion_requirement() const
{
  if (inst_.path_tracing.needs_vector_pass()) {
    return MotionRequirement::Previous;
  }
  if (screen_seq_active_ && !inst_.camera.is_panoramic() &&
      ((inst_.scene != nullptr && inst_.scene->eevee.raytracing_seq_use_deform_mv != 0) ||
       inst_.dlss_sr.active()))
  {
    return MotionRequirement::Previous;
  }
  return MotionRequirement::None;
}

float2 SequenceRenderModule::balanced_jitter_get(const int index,
                                                   const int count,
                                                   const int per_step,
                                                   const bool native_scale,
                                                   const bool allow_tables)
{
  const int group_size = (per_step == 1) ? count : per_step;
  if (allow_tables && count > 1 && index >= 0 && index < count) {
    if (count == 4 && native_scale) {
      static constexpr float2 rgss4[4] = {
          {-0.375f, 0.125f},
          {0.375f, -0.125f},
          {-0.125f, -0.375f},
          {0.125f, 0.375f},
      };
      return rgss4[index];
    }
    if (count == 8 && native_scale) {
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
  return float2(0.0f);
}

}  // namespace blender::eevee
