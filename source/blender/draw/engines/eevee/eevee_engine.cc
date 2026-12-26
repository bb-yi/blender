/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "BLI_rect.hh"
#include "BLI_time.hh"
#include "DEG_depsgraph_query.hh"
#include "GPU_context.hh"
#include "GPU_framebuffer.hh"
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "BKE_scene_runtime.hh"

#include "ED_screen.hh"
#include "ED_view3d.hh"

#include "DRW_render.hh"

#include "RE_engine.h"
#include "RE_pipeline.h"
#include "render_types.h"

#include "eevee_engine.h" /* Own include. */

#include "draw_view_data.hh"

#include "eevee_bake.hh"
#include "eevee_instance.hh"

namespace blender {

namespace eevee {

DrawEngine *Engine::create_instance()
{
  return new Instance(telemetry_source);
}

void Engine::free_static()
{
  Dlss5D3D12Session::free_runtime();
  ShaderModule::module_free();
}

}  // namespace eevee

using namespace blender::eevee;

namespace {

struct PersistentRenderInstance {
  uint64_t sequence_id = 0;
  uint32_t scene_uid = 0;
  std::string view_layer_name;
  std::string view_name;
  int2 size = int2(0);
  rcti rect = {};
  std::unique_ptr<Instance> instance;
};

static constexpr size_t kMaxPersistentViewsPerContext = 8;
static std::mutex persistent_instances_mutex;
static std::map<GPUContext *, std::vector<PersistentRenderInstance>> persistent_instances;

static void free_persistent_render_instances(void *user_data)
{
  std::vector<PersistentRenderInstance> to_free;
  {
    std::lock_guard lock(persistent_instances_mutex);
    auto it = persistent_instances.find(static_cast<GPUContext *>(user_data));
    if (it != persistent_instances.end()) {
      to_free = std::move(it->second);
      persistent_instances.erase(it);
    }
  }
  to_free.clear();
}

static bool rect_equal(const rcti &a, const rcti &b)
{
  return a.xmin == b.xmin && a.xmax == b.xmax && a.ymin == b.ymin && a.ymax == b.ymax;
}

}  // namespace

static void eevee_render(RenderEngine *engine, Depsgraph *depsgraph)
{
  Scene *scene = RE_GetScene(engine->re);
  if (scene != nullptr && scene->runtime != nullptr &&
      (scene->eevee.flag & SCE_EEVEE_PERFORMANCE_PROFILER) != 0 &&
      (engine->flag & RE_ENGINE_PREVIEW) == 0)
  {
    scene->runtime->eevee_performance.final_render_session_begin(engine->render_run_id);
  }

  Render *render = engine->re;
  const Scene *input_scene = DEG_get_input_scene(depsgraph);
  const Scene *eval_scene = DEG_get_evaluated_scene(depsgraph);
  const ViewLayer *eval_vl = DEG_get_evaluated_view_layer(depsgraph);
  const bool is_pt_scene =
      (eval_scene != nullptr) &&
      ((eval_scene->eevee.flag & SCE_EEVEE_SSR_ENABLED) != 0) &&
      (eval_scene->eevee.ray_tracing_method == RAYTRACE_EEVEE_METHOD_PATH_TRACING);
  const bool has_mblur = (eval_scene != nullptr) && ((eval_scene->r.mode & R_MBLUR) != 0);
  const bool allow_persist =
      (render != nullptr) && (render->animation_sequence_id != 0) &&
      ((engine->flag & RE_ENGINE_PREVIEW) == 0) && is_pt_scene && !has_mblur;

  std::unique_ptr<Instance> transient_instance;
  Instance *active_instance = nullptr;
  GPUContext *active_ctx = nullptr;
  bool render_succeeded = false;
  bool used_persistent = false;

  auto eevee_render_to_image = [&](RenderEngine *engine, RenderLayer *layer, const rcti /*rect*/) {
    Object *camera_original_ob = RE_GetCamera(engine->re);
    const char *viewname = RE_GetActiveRenderView(engine->re);
    int size[2] = {engine->resolution_x, engine->resolution_y};
    const int2 out_size(size[0], size[1]);

    rctf view_rect;
    rcti rect;
    RE_GetViewPlane(render, &view_rect, &rect);
    rcti visible_rect = rect;

    const uint32_t scene_uid = input_scene ? input_scene->id.session_uid : 0;
    const std::string vl_name = eval_vl ? eval_vl->name : "";
    const std::string v_name = viewname ? viewname : "";

    /* Avoid leaking in the case of multiview. (see #145743) */
    if (transient_instance) {
      ScopedEeveeEngineTiming cleanup(*render, bke::EeveeEngineStage::Cleanup);
      transient_instance.reset();
    }

    active_ctx = GPU_context_active_get();
    used_persistent = false;
    active_instance = nullptr;

    if (allow_persist && active_ctx != nullptr) {
      std::vector<std::unique_ptr<Instance>> stale_instances;
      {
        std::lock_guard lock(persistent_instances_mutex);
        auto [it, inserted] = persistent_instances.try_emplace(active_ctx);
        if (inserted) {
          GPU_context_free_callback_add(free_persistent_render_instances, active_ctx);
        }
        std::vector<PersistentRenderInstance> &slots = it->second;
        for (auto slot_it = slots.begin(); slot_it != slots.end();) {
          const bool session_matches = slot_it->sequence_id == render->animation_sequence_id &&
                                       slot_it->scene_uid == scene_uid &&
                                       slot_it->view_layer_name == vl_name;
          if (!session_matches) {
            if (slot_it->instance) {
              stale_instances.push_back(std::move(slot_it->instance));
            }
            slot_it = slots.erase(slot_it);
            continue;
          }
          if (slot_it->view_name == v_name) {
            if (slot_it->instance != nullptr && slot_it->size == out_size &&
                rect_equal(slot_it->rect, rect))
            {
              active_instance = slot_it->instance.get();
              used_persistent = true;
            }
            else if (slot_it->instance) {
              stale_instances.push_back(std::move(slot_it->instance));
              slot_it = slots.erase(slot_it);
              continue;
            }
          }
          ++slot_it;
        }
      }
      if (!stale_instances.empty()) {
        ScopedEeveeEngineTiming cleanup(*render, bke::EeveeEngineStage::Cleanup);
        stale_instances.clear();
      }
    }
    else if (active_ctx != nullptr) {
      std::vector<PersistentRenderInstance> stale_slots;
      {
        std::lock_guard lock(persistent_instances_mutex);
        auto it = persistent_instances.find(active_ctx);
        if (it != persistent_instances.end()) {
          stale_slots = std::move(it->second);
        }
      }
      if (!stale_slots.empty()) {
        ScopedEeveeEngineTiming cleanup(*render, bke::EeveeEngineStage::Cleanup);
        stale_slots.clear();
      }
    }

    /* WORKAROUND: Fails if created in the parent scope. Must be because of lack of active
     * `DRWContext`. To be revisited. */
    const double init_start = (scene && (scene->eevee.flag & SCE_EEVEE_PERFORMANCE_PROFILER)) ?
                                  BLI_time_now_seconds() : 0.0;
    if (active_instance == nullptr) {
      auto new_instance = std::make_unique<Instance>();
      if (allow_persist && active_ctx != nullptr) {
        std::unique_ptr<Instance> evicted;
        {
          std::lock_guard lock(persistent_instances_mutex);
          std::vector<PersistentRenderInstance> &slots = persistent_instances[active_ctx];
          if (slots.size() >= kMaxPersistentViewsPerContext) {
            evicted = std::move(slots.front().instance);
            slots.erase(slots.begin());
          }
          PersistentRenderInstance entry;
          entry.sequence_id = render->animation_sequence_id;
          entry.scene_uid = scene_uid;
          entry.view_layer_name = vl_name;
          entry.view_name = v_name;
          entry.size = out_size;
          entry.rect = rect;
          entry.instance = std::move(new_instance);
          active_instance = entry.instance.get();
          slots.push_back(std::move(entry));
          used_persistent = true;
        }
        if (evicted) {
          ScopedEeveeEngineTiming cleanup(*render, bke::EeveeEngineStage::Cleanup);
          evicted.reset();
        }
      }
      else {
        transient_instance = std::move(new_instance);
        active_instance = transient_instance.get();
      }
    }

    active_instance->init(
        size, &rect, &visible_rect, engine, depsgraph, camera_original_ob, layer);
    if (init_start) {
      active_instance->telemetry.instance_init_ms = (BLI_time_now_seconds() - init_start) * 1000.0;
    }
    render_succeeded = active_instance->render_frame(engine, layer, viewname);
    if (!render_succeeded) {
      return;
    }
    RE_engine_update_progress(engine, 1.0f);
  };

  auto eevee_store_metadata = [&](RenderResult *render_result) {
    if (active_instance != nullptr) {
      active_instance->store_metadata(render_result);
    }
  };

  DRW_render_to_image(engine, depsgraph, eevee_render_to_image, eevee_store_metadata);

  const bool release_persistent =
      used_persistent && active_ctx != nullptr &&
      (!render_succeeded || RE_engine_test_break(engine) ||
       (render != nullptr && render->r.cfra >= render->r.efra));
  if (release_persistent) {
    std::vector<PersistentRenderInstance> to_free;
    {
      std::lock_guard lock(persistent_instances_mutex);
      auto it = persistent_instances.find(active_ctx);
      if (it != persistent_instances.end()) {
        to_free = std::move(it->second);
      }
    }
    if (!to_free.empty()) {
      ScopedEeveeEngineTiming cleanup(*engine->re, bke::EeveeEngineStage::Cleanup);
      to_free.clear();
    }
  }

  if (transient_instance) {
    ScopedEeveeEngineTiming cleanup(*engine->re, bke::EeveeEngineStage::Cleanup);
    transient_instance.reset();
  }
}

static void eevee_render_update_passes(RenderEngine *engine, Scene *scene, ViewLayer *view_layer)
{
  Instance::update_passes(engine, scene, view_layer);
}

RenderEngineType DRW_engine_viewport_eevee_type = {
    /*next*/ nullptr,
    /*prev*/ nullptr,
    /*idname*/ "BLENDER_EEVEE",
    /*name*/ N_("EEVEE"),
    /*flag*/ RE_INTERNAL | RE_USE_PREVIEW | RE_USE_STEREO_VIEWPORT | RE_USE_GPU_CONTEXT,
    /*update*/ nullptr,
    /*render*/ &eevee_render,
    /*render_frame_finish*/ nullptr,
    /*draw*/ nullptr,
    /*bake*/ &eevee_bake,
    /*view_update*/ nullptr,
    /*view_draw*/ nullptr,
    /*view_pause*/ nullptr,
    /*view_resume*/ nullptr,
    /*update_script_node*/ nullptr,
    /*update_render_passes*/ &eevee_render_update_passes,
    /*update_custom_camera*/ nullptr,
    /*rna_ext*/
    {
        /*data*/ nullptr,
        /*srna*/ nullptr,
        /*call*/ nullptr,
    },
};

}  // namespace blender
