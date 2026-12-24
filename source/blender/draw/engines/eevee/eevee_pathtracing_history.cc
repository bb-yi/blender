/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** ile
 * ingroup eevee
 */

#include <map>
#include <mutex>
#include <tuple>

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

bool PathTracingModule::needs_vector_pass() const
{
  if (!enabled_) {
    return false;
  }
  if (inst_.is_viewport()) {
    return true;
  }
  return inst_.render != nullptr && inst_.render->re != nullptr &&
         inst_.render->re->animation_sequence_id != 0;
}

void PathTracingModule::begin_render_frame(const char *view_name)
{
  if (!enabled_ || !inst_.render || !inst_.render->re->animation_sequence_id) {
    return;
  }
  const Render &render = *inst_.render->re;
  GPUContext *context = GPU_context_active_get();
  const Scene *scene = DEG_get_input_scene(inst_.depsgraph);
  const uint32_t camera_uid = inst_.camera_orig_object ? inst_.camera_orig_object->id.session_uid : 0;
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
  previous = {};
  history_.camera_uid = camera_uid;
  history_.film_extent = extent;
  history_.film_offset = offset;
}

void PathTracingModule::complete_render_frame()
{
  if (animation_slot_) {
    history_.last_render_frame = inst_.render->re->r.cfra;
    *animation_slot_ = std::move(history_);
  }
}

}  // namespace blender::eevee
