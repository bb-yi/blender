/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spnode
 */

#include "DNA_screen_types.h"
#include "DNA_workspace_types.h"

#include "BLI_listbase.hh"

#include "GPU_capabilities.hh"

#include "IMB_imbuf.hh"

#include "BKE_callbacks.hh"
#include "BKE_compositor.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_scene.hh"
#include "BKE_scene_runtime.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_debug.hh"
#include "DEG_depsgraph_query.hh"

#include "RE_compositor.hh"

#include "NOD_eval_log.hh"

#include "ED_image.hh"
#include "ED_node.hh"
#include "ED_screen.hh"

#include "COM_context.hh"

namespace blender {

struct CompositorJob {
  wmWindowManager *window_manager;
  Main *bmain;
  Scene *scene;
  ViewLayer *view_layer;
  Render *render;
  compositor::SideEffectOutputTypes needed_side_effect_outputs;
  /* Identifies if the compositor is executing due to the user making a modification or if it is
   * executing due to playback or rendering. */
  bool triggered_by_user = false;
};

/* Suspend or resume animation playback if animation is playing. */
static void set_animation_playback(wmWindowManager *window_manager, const bool enabled)
{
  wmWindow *animation_playback_window = ED_window_animation_playing_no_scrub(window_manager);
  if (animation_playback_window) {
    bScreen *screen = WM_window_get_active_screen(animation_playback_window);
    WM_event_timer_sleep(window_manager, animation_playback_window, screen->animtimer, !enabled);
  }
}

static void compositor_job_init(void *compositor_job_data)
{
  CompositorJob *compositor_job = static_cast<CompositorJob *>(compositor_job_data);

  Main *bmain = compositor_job->bmain;
  Scene *scene = compositor_job->scene;
  ViewLayer *view_layer = compositor_job->view_layer;

  bke::CompositorRuntime &compositor_runtime = scene->runtime->compositor;

  if (!compositor_runtime.preview_depsgraph) {
    compositor_runtime.preview_depsgraph = DEG_graph_new(
        bmain, scene, view_layer, DAG_EVAL_RENDER);
    DEG_debug_name_set(compositor_runtime.preview_depsgraph, "COMPOSITOR");
  }

  /* Update the viewer layer of the compositor if it changed since the depsgraph was created. */
  if (DEG_get_input_view_layer(compositor_runtime.preview_depsgraph) != view_layer) {
    DEG_graph_replace_owners(compositor_runtime.preview_depsgraph, bmain, scene, view_layer);
    DEG_graph_tag_relations_update(compositor_runtime.preview_depsgraph);
  }

  DEG_graph_build_for_compositor_preview(compositor_runtime.preview_depsgraph);

  /* NOTE: Don't update animation to preserve unkeyed changes, this means can not use
   * evaluate_on_framechange. */
  DEG_evaluate_on_refresh(compositor_runtime.preview_depsgraph);

  compositor_job->render = RE_NewInteractiveCompositorRender(scene);
  if (scene->r.compositor_device == SCE_COMPOSITOR_DEVICE_GPU) {
    RE_display_ensure_gpu_context(compositor_job->render);
    IMB_ensure_gpu_context();
  }

  /* Suspend animation playback (if any) until the compositor is done to allow frames to be fully
   * processed. */
  set_animation_playback(compositor_job->window_manager, false);
}

static void compositor_job_start(void *compositor_job_data, wmJobWorkerStatus *worker_status)
{
  CompositorJob *compositor_job = static_cast<CompositorJob *>(compositor_job_data);

  RE_test_break_cb(compositor_job->render, &worker_status->stop, [](void *should_stop) -> bool {
    return *static_cast<bool *>(should_stop) || G.is_break;
  });

  BKE_callback_exec_id(
      compositor_job->bmain, &compositor_job->scene->id, BKE_CB_EVT_COMPOSITE_PRE);

  bke::CompositorRuntime &compositor_runtime = compositor_job->scene->runtime->compositor;
  Scene *evaluated_scene = DEG_get_evaluated_scene(compositor_runtime.preview_depsgraph);
  render::CompositorInputData input_data(*compositor_job->render,
                                         *compositor_job->bmain,
                                         *evaluated_scene,
                                         evaluated_scene->r,
                                         "",
                                         nullptr,
                                         compositor_job->needed_side_effect_outputs,
                                         compositor_job->triggered_by_user);
  if (!(evaluated_scene->r.scemode & R_MULTIVIEW)) {
    RE_compositor_execute(input_data);
  }
  else {
    for (SceneRenderView &scene_render_view : evaluated_scene->r.views) {
      if (!BKE_scene_multiview_is_render_view_active(&evaluated_scene->r, &scene_render_view)) {
        continue;
      }
      input_data.view_name = scene_render_view.name;
      RE_compositor_execute(input_data);
    }
  }
}

static void compositor_job_complete(void *compositor_job_data)
{
  CompositorJob *compositor_job = static_cast<CompositorJob *>(compositor_job_data);

  Scene *scene = compositor_job->scene;
  BKE_callback_exec_id(compositor_job->bmain, &scene->id, BKE_CB_EVT_COMPOSITE_POST);

  Scene *evaluated_scene = DEG_get_evaluated_scene(scene->runtime->compositor.preview_depsgraph);
  scene->runtime->compositor.nodes_evaluation_log = std::move(
      evaluated_scene->runtime->compositor.nodes_evaluation_log);

  WM_main_add_notifier(NC_SCENE | ND_COMPO_RESULT, nullptr);

  /* Resume animation playback (if any) after the compositor is done. */
  set_animation_playback(compositor_job->window_manager, true);
}

static void compositor_job_cancel(void *compositor_job_data)
{
  CompositorJob *compositor_job = static_cast<CompositorJob *>(compositor_job_data);

  Scene *scene = compositor_job->scene;
  BKE_callback_exec_id(compositor_job->bmain, &scene->id, BKE_CB_EVT_COMPOSITE_CANCEL);

  /* Resume animation playback (if any) after the compositor is done. */
  set_animation_playback(compositor_job->window_manager, true);
}

static void compositor_job_free(void *compositor_job_data)
{
  MEM_delete(static_cast<CompositorJob *>(compositor_job_data));
}

static bool is_compositing_possible(const Scene *scene)
{
  if (G.background) {
    return false;
  }

  if (G.is_rendering) {
    return false;
  }

  if (!bke::compositor::is_enabled(*scene, bke::compositor::ExecutionMode::Preview)) {
    return false;
  }

  /* CPU compositor can always run. */
  if (scene->r.compositor_device != SCE_COMPOSITOR_DEVICE_GPU) {
    return true;
  }

  /* The render size exceeds what can be allocated as a GPU texture. */
  int width, height;
  BKE_render_resolution(&scene->r, false, &width, &height);
  if (width > 8192 || height > 8192) {
    WM_global_report(RPT_ERROR, "Render size too large for GPU, use CPU compositor instead");
    return false;
  }

  return true;
}

static bool area_contains_region(const ScrArea &area, const ARegion *region)
{
  return region != nullptr && BLI_findindex(&area.regionbase, region) != -1;
}

struct InteractivePlaybackState {
  bool is_playing = false;
  bool is_scrubbing = false;
  int redraws_flag = 0;
  const ARegion *anim_region = nullptr;
  const ARegion *scrub_region = nullptr;

  bool is_active() const
  {
    return is_playing || is_scrubbing;
  }
};

static InteractivePlaybackState get_interactive_playback_state(
    const wmWindowManager *window_manager, const Scene &scene)
{
  InteractivePlaybackState state;
  if (!window_manager) {
    return state;
  }

  for (wmWindow &window : window_manager->windows) {
    const bScreen *screen = WM_window_get_active_screen(&window);
    if (!screen) {
      continue;
    }

    if (screen->animtimer) {
      const ScreenAnimData *sad = static_cast<const ScreenAnimData *>(
          screen->animtimer->customdata);
      if (sad && sad->scene == &scene) {
        state.is_playing = true;
        state.redraws_flag |= screen->redraws_flag;
        state.anim_region = sad->region;
      }
    }

    if (screen->scrubbing) {
      const WorkSpace *workspace = WM_window_get_active_workspace(&window);
      const bool matches_scene = (WM_window_get_active_scene(&window) == &scene) ||
                                 (workspace && workspace->sequencer_scene == &scene);
      if (matches_scene) {
        state.is_scrubbing = true;
        state.redraws_flag |= screen->redraws_flag;
        state.scrub_region = screen->active_region;
      }
    }
  }

  return state;
}

/* Returns the compositor outputs that need to be computed because their result is visible to the
 * user or required by the render pipeline. */
static compositor::SideEffectOutputTypes get_needed_side_effect_outputs(
    const wmWindowManager *window_manager,
    const Scene &scene,
    const InteractivePlaybackState *playback_state)
{
  if (G.background || !window_manager) {
    return compositor::SideEffectOutputTypes::None;
  }

  compositor::SideEffectOutputTypes needed_side_effect_outputs =
      compositor::SideEffectOutputTypes::None;

  for (wmWindow &window : window_manager->windows) {
    if (WM_window_get_active_scene(&window) != &scene) {
      continue;
    }
    bScreen *screen = WM_window_get_active_screen(&window);
    if (!screen) {
      continue;
    }
    const int effective_redraws = playback_state ?
                                      (playback_state->redraws_flag | screen->redraws_flag) :
                                      0;

    for (ScrArea &area : screen->areabase) {
      SpaceLink *space_link = area.spacedata.first();
      if (!space_link || !ELEM(space_link->spacetype, SPACE_NODE, SPACE_IMAGE)) {
        continue;
      }
      if (space_link->spacetype == SPACE_NODE) {
        const SpaceNode *space_node = reinterpret_cast<const SpaceNode *>(space_link);
        if (!ED_node_is_compositor(space_node) ||
            space_node->node_tree_sub_type != SNODE_COMPOSITOR_SCENE)
        {
          continue;
        }
        if (playback_state && playback_state->is_active()) {
          const bool allow_during_playback =
              ((effective_redraws & TIME_NODES) != 0) ||
              area_contains_region(area, playback_state->anim_region) ||
              area_contains_region(area, playback_state->scrub_region);
          if (!allow_during_playback) {
            continue;
          }
        }
        if (space_node->flag & SNODE_BACKDRAW) {
          needed_side_effect_outputs |= compositor::SideEffectOutputTypes::ViewerNode;
        }
        if (space_node->overlay.flag & SN_OVERLAY_SHOW_PREVIEWS) {
          needed_side_effect_outputs |= compositor::SideEffectOutputTypes::NodePreviews;
        }
      }
      else if (space_link->spacetype == SPACE_IMAGE) {
        if (playback_state && playback_state->is_active()) {
          const bool allow_during_playback =
              ((effective_redraws & TIME_ALL_IMAGE_WIN) != 0) ||
              area_contains_region(area, playback_state->anim_region) ||
              area_contains_region(area, playback_state->scrub_region);
          if (!allow_during_playback) {
            continue;
          }
        }
        const SpaceImage *space_image = reinterpret_cast<const SpaceImage *>(space_link);
        Image *image = ED_space_image(space_image);
        if (image && image->source == IMA_SRC_VIEWER && image->type == IMA_TYPE_COMPOSITE) {
          needed_side_effect_outputs |= compositor::SideEffectOutputTypes::ViewerNode;
        }
        if (bke::compositor::should_compute_compositor_render_result(area, scene)) {
          needed_side_effect_outputs |= compositor::SideEffectOutputTypes::PreviewOutput;
        }
      }

      /* All possible outputs are already needed, return early. */
      if (needed_side_effect_outputs == (compositor::SideEffectOutputTypes::PreviewOutput |
                                         compositor::SideEffectOutputTypes::ViewerNode |
                                         compositor::SideEffectOutputTypes::NodePreviews))
      {
        return needed_side_effect_outputs;
      }
    }
  }

  /* None of the outputs are needed except node previews but they are a secondary output that needs
   * another output to be computed with, so this is practically none. */
  if (needed_side_effect_outputs == compositor::SideEffectOutputTypes::NodePreviews) {
    return compositor::SideEffectOutputTypes::None;
  }

  return needed_side_effect_outputs;
}

static eWM_JobFlag get_job_flags(const bool triggered_by_user)
{
  /* Of the job is triggered by the user, report progress. */
  if (triggered_by_user) {
    return WM_JOB_EXCL_RENDER | WM_JOB_PROGRESS;
  }

  return WM_JOB_EXCL_RENDER;
}

void ED_node_compositor_job(Main *bmain,
                            Scene *scene,
                            ViewLayer *view_layer,
                            const bool triggered_by_user)
{
  if (!is_compositing_possible(scene)) {
    scene->runtime->compositor.nodes_evaluation_log.reset();
    scene->runtime->compositor.needs_playback_end_refresh = false;
    return;
  }

  wmWindowManager *window_manager = bmain->wm.first();
  const compositor::SideEffectOutputTypes all_needed_outputs = get_needed_side_effect_outputs(
      window_manager, *scene, nullptr);
  if (all_needed_outputs == compositor::SideEffectOutputTypes::None) {
    scene->runtime->compositor.nodes_evaluation_log.reset();
    scene->runtime->compositor.needs_playback_end_refresh = false;
    return;
  }

  compositor::SideEffectOutputTypes needed_side_effect_outputs = all_needed_outputs;
  if (!triggered_by_user) {
    const InteractivePlaybackState playback_state = get_interactive_playback_state(
        window_manager, *scene);
    if (playback_state.is_active()) {
      needed_side_effect_outputs = get_needed_side_effect_outputs(
          window_manager, *scene, &playback_state);
      scene->runtime->compositor.needs_playback_end_refresh = (needed_side_effect_outputs !=
                                                               all_needed_outputs);
      if (needed_side_effect_outputs == compositor::SideEffectOutputTypes::None) {
        return;
      }
    }
    else {
      scene->runtime->compositor.needs_playback_end_refresh = false;
    }
  }
  else {
    scene->runtime->compositor.needs_playback_end_refresh = false;
  }

  /* Avoid displaying stale warnings/errors of the previously assigned node group. */
  scene->runtime->compositor.nodes_evaluation_log.reset();

  Image *render_result_image = BKE_image_ensure_viewer(bmain, IMA_TYPE_R_RESULT, "Render Result");
  BKE_image_backup_render(scene, render_result_image, false);

  wmWindow *window = window_manager->runtime->winactive ? window_manager->runtime->winactive :
                                                          window_manager->windows.first();
  wmJob *job = WM_jobs_get(window_manager,
                           window,
                           scene,
                           "Compositing...",
                           get_job_flags(triggered_by_user),
                           WM_JOB_TYPE_COMPOSITE);

  CompositorJob *compositor_job = MEM_new<CompositorJob>("Compositor Job");
  compositor_job->window_manager = window_manager;
  compositor_job->bmain = bmain;
  compositor_job->scene = scene;
  compositor_job->view_layer = view_layer;
  compositor_job->needed_side_effect_outputs = needed_side_effect_outputs;
  compositor_job->triggered_by_user = triggered_by_user;

  WM_jobs_customdata_set(job, compositor_job, compositor_job_free);
  WM_jobs_timer(job, 0.1, 0, 0);
  WM_jobs_callbacks_ex(job,
                       compositor_job_start,
                       compositor_job_init,
                       nullptr,
                       nullptr,
                       compositor_job_complete,
                       compositor_job_cancel);

  G.is_break = false;
  WM_jobs_start(window_manager, job);
}

void ED_node_compositor_playback_stop_refresh(Main *bmain, Scene *scene, ViewLayer *view_layer)
{
  if (!bmain || !scene || !view_layer) {
    return;
  }
  if (!scene->runtime->compositor.needs_playback_end_refresh) {
    return;
  }
  wmWindowManager *window_manager = bmain->wm.first();
  if (!window_manager || get_interactive_playback_state(window_manager, *scene).is_active()) {
    return;
  }

  scene->runtime->compositor.needs_playback_end_refresh = false;
  ED_node_compositor_job(bmain, scene, view_layer, /*triggered_by_user=*/false);
}

}  // namespace blender
