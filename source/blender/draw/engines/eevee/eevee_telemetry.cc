/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>

#include <fmt/format.h>

#include "BLI_listbase.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "BLI_threads.hh"

#include "DEG_depsgraph_query.hh"

#include "BKE_scene_runtime.hh"

#include "DNA_scene_types.h"

#include "GPU_compile_telemetry.hh"
#include "GPU_context.hh"
#include "GPU_state.hh"

#include "RE_engine.h"

#include "WM_api.hh"

#include "eevee_instance.hh"

#include "eevee_telemetry.hh"

namespace blender::eevee {

static constexpr int stage_count = int(TelemetryStageId::Count);
static constexpr int shadow_context_count = int(TelemetryShadowContext::Count);
static constexpr int pass_readback_type_count = int(TelemetryPassReadbackType::Count);
static constexpr int material_hotspot_report_limit = 8;
static constexpr int material_hotspot_tracking_limit = 32;
static constexpr int pass_readback_name_limit = 8;
static std::atomic<uint64_t> next_telemetry_source_id{1};

uint64_t telemetry_source_id_generate()
{
  return next_telemetry_source_id.fetch_add(1, std::memory_order_relaxed);
}

static bke::SceneEeveePerformanceRuntime *scene_eevee_performance_runtime(Scene *scene)
{
  return (scene != nullptr && scene->runtime != nullptr) ? &scene->runtime->eevee_performance :
                                                           nullptr;
}

static const bke::SceneEeveePerformanceRuntime *scene_eevee_performance_runtime(const Scene *scene)
{
  return (scene != nullptr && scene->runtime != nullptr) ? &scene->runtime->eevee_performance :
                                                           nullptr;
}

static std::string sample_progress_string(const TelemetryFrameRecord &record)
{
  const uint64_t current = (record.sample_count >= 0xFFFFFFu) ? uint64_t(record.sample_index) :
                                                             min_uu(uint64_t(record.sample_index),
                                                                    record.sample_count);
  if (record.sample_count >= 0xFFFFFFu) {
    return fmt::format("{}/Continuous", current);
  }
  return fmt::format("{}/{}", current, record.sample_count);
}

static const char *sample_status_string(const TelemetryFrameRecord &record)
{
  if (record.runtime_mode == TelemetryRuntimeMode::FinalRender && record.sampling_finished &&
      uint64_t(record.sample_index) < record.sample_count) {
    return "Complete (Time Limit)";
  }
  if (record.sample_count >= 0xFFFFFFu) {
    return "Continuous";
  }
  return (uint64_t(record.sample_index) >= record.sample_count) ? "Complete" : "In Progress";
}

static Vector<std::string> split_overlay_text(const std::string &text)
{
  Vector<std::string> lines;
  std::stringstream stream(text);
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty()) {
      lines.append(line);
    }
  }
  return lines;
}

static int scope_node_find_or_add(TelemetryFrameRecord &record,
                                  const int parent_index,
                                  const TelemetryStageId stage)
{
  for (const int child_index : record.scope_nodes[parent_index].children) {
    if (record.scope_nodes[child_index].stage == stage) {
      return child_index;
    }
  }

  TelemetryScopeNode node;
  node.stage = stage;
  const int node_index = record.scope_nodes.size();
  record.scope_nodes.append(std::move(node));
  record.scope_nodes[parent_index].children.append(node_index);
  return node_index;
}

static void scope_node_add_sample(TelemetryFrameRecord &record,
                                  const int parent_index,
                                  const TelemetryStageId stage,
                                  const double cpu_ms)
{
  const int node_index = scope_node_find_or_add(record, parent_index, stage);
  TelemetryScopeNode &node = record.scope_nodes[node_index];
  node.cpu_ms += cpu_ms;
  node.call_count += 1;
}

using ScopePath = Vector<std::pair<TelemetryStageId, std::string_view>>;

static const TelemetryScopeNode *scope_node_find_path(
    const TelemetryFrameRecord &record, const ScopePath &path)
{
  if (record.scope_nodes.is_empty()) {
    return nullptr;
  }

  int parent_index = 0;
  for (const auto &[stage, subject] : path) {
    int matching_child_index = -1;
    for (const int child_index : record.scope_nodes[parent_index].children) {
      if (record.scope_nodes[child_index].stage == stage && record.scope_nodes[child_index].subject == subject) {
        matching_child_index = child_index;
        break;
      }
    }
    if (matching_child_index < 0) {
      return nullptr;
    }
    parent_index = matching_child_index;
  }
  return &record.scope_nodes[parent_index];
}

static void scope_node_averages_update(TelemetryFrameRecord &record,
                                       const Vector<TelemetryFrameRecord> &history,
                                       const int average_count,
                                       const int node_index,
                                       ScopePath &path)
{
  TelemetryScopeNode &node = record.scope_nodes[node_index];
  path.append({node.stage, node.subject});

  double total_cpu_ms = 0.0;
  double total_gpu_ms = 0.0;
  int gpu_frame_count = 0;
  /* Keep the window denominator stable: an absent path contributes zero for that frame. */
  for (int offset = 0; offset < average_count; offset++) {
    const TelemetryFrameRecord &history_record = history[history.size() - 1 - offset];
    if (const TelemetryScopeNode *history_node = scope_node_find_path(history_record, path)) {
      total_cpu_ms += history_node->cpu_ms;
      if (history_node->gpu_calls > 0) {
        total_gpu_ms += history_node->gpu_ms;
        gpu_frame_count++;
      }
    }
  }
  node.average_cpu_ms = (average_count > 0) ?
                            total_cpu_ms / double(average_count) :
                            0.0;
  if (node.average_gpu_ms == 0.0 && gpu_frame_count > 0) {
    node.average_gpu_ms = total_gpu_ms / double(gpu_frame_count);
  }

  for (const int child_index : node.children) {
    scope_node_averages_update(record, history, average_count, child_index, path);
  }
  path.pop_last();
}

static void scope_node_reparent_from_root(TelemetryFrameRecord &record,
                                          const TelemetryStageId stage,
                                          const int new_parent_index)
{
  int child_index = -1;
  for (const int root_child_index : record.scope_nodes[0].children) {
    if (record.scope_nodes[root_child_index].stage == stage) {
      child_index = root_child_index;
      break;
    }
  }
  if (child_index < 0) {
    return;
  }

  for (int index = 0; index < record.scope_nodes[0].children.size(); index++) {
    if (record.scope_nodes[0].children[index] == child_index) {
      record.scope_nodes[0].children.remove(index);
      break;
    }
  }
  record.scope_nodes[new_parent_index].children.append(child_index);
}

static int scope_node_clone_subtree(const TelemetryFrameRecord &src,
                                    const int src_index,
                                    TelemetryFrameRecord &dst,
                                    const int dst_parent_index)
{
  TelemetryScopeNode copy = src.scope_nodes[src_index];
  copy.children.clear();
  const int dst_index = dst.scope_nodes.size();
  dst.scope_nodes.append(std::move(copy));
  dst.scope_nodes[dst_parent_index].children.append(dst_index);
  for (const int src_child : src.scope_nodes[src_index].children) {
    scope_node_clone_subtree(src, src_child, dst, dst_index);
  }
  return dst_index;
}

static const char *telemetry_mode_label(const TelemetryRuntimeMode mode)
{
  switch (mode) {
    case TelemetryRuntimeMode::Viewport:
      return "VIEWPORT";
    case TelemetryRuntimeMode::ViewportImageRender:
      return "VIEWPORT_RENDER";
    case TelemetryRuntimeMode::FinalRender:
      return "FINAL_RENDER";
    case TelemetryRuntimeMode::Bake:
      return "BAKE";
    case TelemetryRuntimeMode::Count:
      break;
  }
  return "UNKNOWN";
}

static bke::SceneEeveePerformanceNode snapshot_scope_node(
    const TelemetryFrameRecord &record,
    const int node_index,
    const std::string &parent_id)
{
  const TelemetryScopeNode &source = record.scope_nodes[node_index];
  const TelemetryStageInfo &info = TelemetryModule::stage_info(source.stage);
  bke::SceneEeveePerformanceNode result;
  result.id = parent_id + "/stage-" + std::to_string(int(source.stage)) + source.subject;
  result.kind = (source.stage >= TelemetryStageId::DrawSyncShared &&
                 source.stage <= TelemetryStageId::DrawSubmissionFramebufferRestore) ? "phase" : "stage";
  result.label = source.subject.empty() ? info.label : std::string(info.label) + ": " + source.subject;
  result.gpu_ms = source.gpu_ms;
  result.gpu_calls = source.gpu_calls;
  result.current_ms = source.cpu_ms;
  result.average_ms = source.average_cpu_ms;
  result.calls = source.call_count;
  result.active = source.call_count > 0;
  double children_ms = 0.0;
  double children_gpu_ms = 0.0;
  for (const int child_index : source.children) {
    bke::SceneEeveePerformanceNode child = snapshot_scope_node(record, child_index, result.id);
    children_ms += child.current_ms;
    children_gpu_ms += child.gpu_ms;
    result.children.push_back(std::move(child));
  }
  result.self_ms = std::max(0.0, result.current_ms - children_ms);
  result.average_gpu_ms = source.average_gpu_ms;
  result.self_gpu_ms = (result.gpu_calls > 0) ? std::max(0.0, result.gpu_ms - children_gpu_ms) :
                                                0.0;
  return result;
}

static constexpr std::array<TelemetryStageInfo, stage_count> telemetry_stage_info = {{
    {TelemetryStageId::SyncBegin, "Sync.Begin", "Sync/Begin"},
    {TelemetryStageId::SyncObjects, "Sync.Objects", "Sync/Objects"},
    {TelemetryStageId::SyncEnd, "Sync.End", "Sync/End"},
    {TelemetryStageId::SyncBeginWorld, "Sync.Begin.World", "Sync/Begin/World"},
    {TelemetryStageId::SyncBeginSceneModules,
     "Sync.Begin.SceneModules",
     "Sync/Begin/Scene Modules"},
    {TelemetryStageId::SyncBeginViewEffects,
     "Sync.Begin.ViewEffects",
     "Sync/Begin/View Effects"},
    {TelemetryStageId::SyncBeginNPRPost, "Sync.Begin.NPRPost", "Sync/Begin/NPR Post"},
    {TelemetryStageId::SyncEndShaderReadiness,
     "Sync.End.ShaderReadiness",
     "Sync/End/Shader Readiness"},
    {TelemetryStageId::SyncEndMaterialsVelocity,
     "Sync.End.MaterialsVelocity",
     "Sync/End/Materials + Velocity"},
    {TelemetryStageId::SyncEndVolumeShadowsLights,
     "Sync.End.VolumeShadowsLights",
     "Sync/End/Volume + Shadows + Lights"},
    {TelemetryStageId::SyncEndFrameState,
     "Sync.End.FrameState",
     "Sync/End/Frame State"},
    {TelemetryStageId::SyncEndNPRPost, "Sync.End.NPRPost", "Sync/End/NPR Post"},
    {TelemetryStageId::SyncEndProbesUniforms,
     "Sync.End.ProbesUniforms",
     "Sync/End/Probes + Uniforms"},
    {TelemetryStageId::CaptureWorld, "Capture.World", "Capture/World"},
    {TelemetryStageId::CaptureProbes, "Capture.Probes", "Capture/Probes"},
    {TelemetryStageId::RenderTextures, "RenderTextures", "Render Textures"},
    {TelemetryStageId::MainView, "MainView", "Main View"},
    {TelemetryStageId::MainUpdateView, "MainView.Update", "Main View/Update"},
    {TelemetryStageId::MainRenderBuffersAcquire,
     "MainView.RenderBuffers",
     "Main View/Render Buffers"},
    {TelemetryStageId::MainPlanarProbesSetView,
     "MainView.PlanarProbes",
     "Main View/Planar Probes"},
    {TelemetryStageId::MainLightsSetView, "MainView.Lights", "Main View/Lights"},
    {TelemetryStageId::MainGBufferAcquire, "MainView.GBuffer", "Main View/GBuffer"},
    {TelemetryStageId::MainBackground, "Background", "Main View/Background"},
    {TelemetryStageId::MainVolumePrepass, "Volume.Prepass", "Main View/Volume Prepass"},
    {TelemetryStageId::MainDeferred, "Deferred", "Main View/Deferred"},
    {TelemetryStageId::MainDeferredPrepass, "Deferred.Prepass", "Main View/Deferred/Prepass"},
    {TelemetryStageId::MainDeferredHiZUpdate,
     "Deferred.HiZUpdate",
     "Main View/Deferred/HiZ Update"},
    {TelemetryStageId::MainDeferredProbeSetup,
     "Deferred.ProbeSetup",
     "Main View/Deferred/Probe Setup"},
    {TelemetryStageId::MainDeferredShadowSetup,
     "Deferred.ShadowSetup",
     "Main View/Deferred/Shadow Setup"},
    {TelemetryStageId::MainDeferredGBufferPass,
     "Deferred.GBufferPass",
     "Main View/Deferred/GBuffer Pass"},
    {TelemetryStageId::MainDeferredOpaque, "Deferred.Opaque", "Main View/Deferred/Opaque"},
    {TelemetryStageId::MainDeferredRefract, "Deferred.Refract", "Main View/Deferred/Refract"},
    {TelemetryStageId::MainDeferredRaytrace, "Deferred.Raytrace", "Main View/Deferred/Raytrace"},
    {TelemetryStageId::MainDeferredEvalLight,
     "Deferred.EvalLight",
     "Main View/Deferred/Eval Light"},
    {TelemetryStageId::MainDeferredSubsurface,
     "Deferred.Subsurface",
     "Main View/Deferred/Subsurface"},
    {TelemetryStageId::MainDeferredCombine, "Deferred.Combine", "Main View/Deferred/Combine"},
    {TelemetryStageId::MainDeferredShadowFilter,
     "Deferred.ShadowFilter",
     "Main View/Deferred/Shadow Filter"},
    {TelemetryStageId::MainDeferredNPR, "Deferred.NPR", "Main View/Deferred/NPR"},
    {TelemetryStageId::MainFilterBeforeVolumeFog,
     "Filter.BeforeVolumeFog",
     "Main View/Filter Before Volume Fog"},
    {TelemetryStageId::MainVolumeCompute, "Volume.Compute", "Main View/Volume Compute"},
    {TelemetryStageId::MainVolumeComputeSetup,
     "Volume.ComputeSetup",
     "Main View/Volume Compute/Setup"},
    {TelemetryStageId::MainVolumeScatter, "Volume.Scatter", "Main View/Volume Compute/Scatter"},
    {TelemetryStageId::MainVolumeIntegration,
     "Volume.Integration",
     "Main View/Volume Compute/Integration"},
    {TelemetryStageId::MainVolumeResolve, "Volume.Resolve", "Main View/Volume Resolve"},
    {TelemetryStageId::MainVolumeResolveHiZUpdate,
     "Volume.Resolve.HiZ",
     "Main View/Volume Resolve/HiZ Update"},
    {TelemetryStageId::MainVolumeResolveComposite,
     "Volume.Resolve.Composite",
     "Main View/Volume Resolve/Composite"},
    {TelemetryStageId::MainAmbientOcclusion,
     "AmbientOcclusion",
     "Main View/Ambient Occlusion"},
    {TelemetryStageId::MainForward, "Forward", "Main View/Forward"},
    {TelemetryStageId::MainForwardHiZUpdate,
     "Forward.HiZUpdate",
     "Main View/Forward/HiZ Update"},
    {TelemetryStageId::MainForwardProbeSetup,
     "Forward.ProbeSetup",
     "Main View/Forward/Probe Setup"},
    {TelemetryStageId::MainForwardShadowSetup,
     "Forward.ShadowSetup",
     "Main View/Forward/Shadow Setup"},
    {TelemetryStageId::MainForwardTransparencySetup,
     "Forward.TransparencySetup",
     "Main View/Forward/Transparency Setup"},
    {TelemetryStageId::MainForwardPrepass, "Forward.Prepass", "Main View/Forward/Prepass"},
    {TelemetryStageId::MainForwardOpaque, "Forward.Opaque", "Main View/Forward/Opaque"},
    {TelemetryStageId::MainForwardTransparent,
     "Forward.Transparent",
     "Main View/Forward/Transparent"},
    {TelemetryStageId::MainForwardResolve, "Forward.Resolve", "Main View/Forward/Resolve"},
    {TelemetryStageId::MainFilterBeforePostFX,
     "Filter.BeforePostFX",
     "Main View/Filter Before PostFX"},
    {TelemetryStageId::PostMotionBlur, "MotionBlur", "Main View/Motion Blur"},
    {TelemetryStageId::PostFilterBeforeDepthOfField,
     "Filter.BeforeDepthOfField",
     "Main View/Filter Before DOF"},
    {TelemetryStageId::PostDepthOfField, "DepthOfField", "Main View/Depth of Field"},
    {TelemetryStageId::DOFSetup, "DOF.Setup", "Main View/Depth of Field/Setup"},
    {TelemetryStageId::DOFTilePrepare, "DOF.TilePrepare", "Main View/Depth of Field/Tile Prepare"},
    {TelemetryStageId::DOFBackgroundConvolution,
     "DOF.Background",
     "Main View/Depth of Field/Background"},
    {TelemetryStageId::DOFForegroundConvolution,
     "DOF.Foreground",
     "Main View/Depth of Field/Foreground"},
    {TelemetryStageId::DOFHoleFill, "DOF.HoleFill", "Main View/Depth of Field/Hole Fill"},
    {TelemetryStageId::DOFResolve, "DOF.Resolve", "Main View/Depth of Field/Resolve"},
    {TelemetryStageId::PostFilterBeforeComposite,
     "Filter.BeforeComposite",
     "Main View/Filter Before Composite"},
    {TelemetryStageId::MainFilmAccumulate, "Film.Accumulate", "Main View/Film Accumulate"},
    {TelemetryStageId::Lookdev, "Lookdev", "Lookdev"},
    {TelemetryStageId::ReadResult, "ReadResult", "Read Result"},
    {TelemetryStageId::ShadowTilemapSetup,
     "Shadow.TilemapSetup",
     "Shadow/Tilemap Setup"},
    {TelemetryStageId::ShadowCasterUpdate,
     "Shadow.CasterUpdate",
     "Shadow/Caster Update"},
    {TelemetryStageId::ShadowTransparentCasterUpdate,
     "Shadow.TransparentCasterUpdate",
     "Shadow/Transparent Caster Update"},
    {TelemetryStageId::ShadowUsageMarking,
     "Shadow.UsageMarking",
     "Shadow/Usage Marking"},
    {TelemetryStageId::ShadowTilemapUpdate,
     "Shadow.TilemapUpdate",
     "Shadow/Tilemap Update"},
    {TelemetryStageId::ShadowUpdateFinish,
     "Shadow.UpdateFinish",
     "Shadow/Update Finish"},
    {TelemetryStageId::ShadowSurface, "Shadow.Surface", "Shadow/Surface"},
    {TelemetryStageId::DrawSyncShared, "Draw.Sync.Shared", "Draw Sync (Shared)"},
    {TelemetryStageId::DrawSyncEngineSetup,
     "Draw.Sync.EngineSetup",
     "Draw Sync (Shared)/Engine Setup"},
    {TelemetryStageId::DrawSyncEngineInit, "Draw.Sync.EngineInit", "Draw Sync (Shared)/Engine Init"},
    {TelemetryStageId::DrawSyncManagerBegin,
     "Draw.Sync.ManagerBegin",
     "Draw Sync (Shared)/Manager Begin"},
    {TelemetryStageId::DrawSyncEngineBegin,
     "Draw.Sync.EngineBegin",
     "Draw Sync (Shared)/Engine Begin Sync"},
    {TelemetryStageId::DrawSyncModulesBegin,
     "Draw.Sync.ModulesBegin",
     "Draw Sync (Shared)/Modules Begin"},
    {TelemetryStageId::DrawSyncObjectIteration,
     "Draw.Sync.ObjectIteration",
     "Draw Sync (Shared)/Object Iteration"},
    {TelemetryStageId::DrawSyncDupliExtraction,
     "Draw.Sync.DupliExtraction",
     "Draw Sync (Shared)/Dupli Extraction"},
    {TelemetryStageId::DrawSyncDelayedExtraction,
     "Draw.Sync.DelayedExtraction",
     "Draw Sync (Shared)/Delayed Extraction"},
    {TelemetryStageId::DrawSyncExtractionWait,
     "Draw.Sync.ExtractionWait",
     "Draw Sync (Shared)/Extraction Wait"},
    {TelemetryStageId::DrawSyncCurvesUpdate,
     "Draw.Sync.CurvesUpdate",
     "Draw Sync (Shared)/Curves Update"},
    {TelemetryStageId::DrawSyncEngineEnd,
     "Draw.Sync.EngineEnd",
     "Draw Sync (Shared)/Engine End Sync"},
    {TelemetryStageId::DrawSyncManagerEnd,
     "Draw.Sync.ManagerEnd",
     "Draw Sync (Shared)/Manager End"},
    {TelemetryStageId::DrawSubmissionShared,
     "Draw.Submission.Shared",
     "Draw/Submission (Shared)"},
    {TelemetryStageId::DrawSubmissionFramebuffer,
     "Draw.Submission.Framebuffer",
     "Draw/Submission (Shared)/Framebuffer"},
    {TelemetryStageId::DrawSubmissionCallbacksPre,
     "Draw.Submission.CallbacksPre",
     "Draw/Submission (Shared)/Pre Callbacks"},
    {TelemetryStageId::DrawSubmissionEngineDraw,
     "Draw.Submission.EngineDraw",
     "Draw/Submission (Shared)/Engine Draw"},
    {TelemetryStageId::DrawSubmissionCallbacksPost,
     "Draw.Submission.CallbacksPost",
     "Draw/Submission (Shared)/Post Callbacks"},
    {TelemetryStageId::DrawSubmissionFramebufferRestore,
     "Draw.Submission.FramebufferRestore",
     "Draw/Submission (Shared)/Framebuffer Restore"},
    {TelemetryStageId::ShaderWait, "Shader.Wait", "Shader Wait"},
    {TelemetryStageId::SampleWork, "Sample.Work", "Sample Work"},
    {TelemetryStageId::ShadowReadback, "Shadow.StatisticsReadback", "Shadow/Statistics Readback"},
    {TelemetryStageId::PlanarCapture, "Planar.Capture", "Main View/Planar Probes/Capture"},
    {TelemetryStageId::GeometryLines, "GeometryLines", "Main View/Geometry Lines"},
    {TelemetryStageId::ScreenOutline, "ScreenOutline", "Main View/Screen Outline"},
    {TelemetryStageId::ShadowRender, "Shadow.Render", "Shadow/Render"},
    {TelemetryStageId::SampleQueueWait, "Sample.QueueWait", "Sample/GPU Queue Wait"},
    {TelemetryStageId::SampleSubmit, "Sample.Submit", "Sample/Submit"},
    {TelemetryStageId::PassReadback, "Pass.Readback", "Read Result/Pass Readback"},
    {TelemetryStageId::ScreenDisplace, "Deferred.ScreenDisplace", "Main View/Deferred/Screen Displace"},
    {TelemetryStageId::Decals, "Deferred.Decals", "Main View/Deferred/Decals"},
    {TelemetryStageId::DecalsFinalColor,
     "Deferred.DecalsFinalColor",
     "Main View/Deferred/Decals Final Color"},
    {TelemetryStageId::NPRGraph, "Deferred.NPRGraph", "Main View/Deferred/NPR Graph"},
    {TelemetryStageId::NPRGraphWork, "NPR.Graph", "Main View/Deferred/NPR Graph/Work"},
    {TelemetryStageId::MainDeferredHardwareShadows,
     "Deferred.HardwareShadows",
     "Main View/Deferred/Hardware Shadows"},
    {TelemetryStageId::MainDeferredPathTracing,
     "Deferred.PathTracing",
     "Main View/Deferred/Path Tracing"},
    {TelemetryStageId::PTSyncBegin, "PT.Sync", "Sync/Path Tracing"},
    {TelemetryStageId::PTSyncBLAS, "PT.Sync.BLAS", "Sync/Path Tracing/BLAS"},
    {TelemetryStageId::PTSyncTLAS, "PT.Sync.TLAS", "Sync/Path Tracing/TLAS"},
    {TelemetryStageId::PTSyncCompact, "PT.Sync.Compact", "Sync/Path Tracing/Compact"},
    {TelemetryStageId::PTSyncUpload, "PT.Sync.Upload", "Sync/Path Tracing/Upload"},
    {TelemetryStageId::PTSyncMaterialsLights,
     "PT.Sync.MaterialsLights",
     "Sync/Path Tracing/Materials & Lights"},
    {TelemetryStageId::PTSyncVolumes, "PT.Sync.Volumes", "Sync/Path Tracing/Volumes"},
    {TelemetryStageId::PTSurfaceEval, "PT.SurfaceEval", "Main View/Deferred/Path Tracing/Surface Eval"},
    {TelemetryStageId::PTLightShaders, "PT.LightShaders", "Main View/Deferred/Path Tracing/Light Shaders"},
    {TelemetryStageId::PTCaustics, "PT.Caustics", "Main View/Deferred/Path Tracing/Caustics"},
    {TelemetryStageId::PTGBufferUnpack, "PT.GBufferUnpack", "Main View/Deferred/Path Tracing/GBuffer Unpack"},
    {TelemetryStageId::PTReGIR, "PT.ReGIR", "Main View/Deferred/Path Tracing/ReGIR"},
    {TelemetryStageId::PTNEEAT, "PT.NEEAT", "Main View/Deferred/Path Tracing/NEEAT"},
    {TelemetryStageId::PTSharcTrain, "PT.SHaRC.Train", "Main View/Deferred/Path Tracing/SHaRC Train"},
    {TelemetryStageId::PTSharcResolve, "PT.SHaRC.Resolve", "Main View/Deferred/Path Tracing/SHaRC Resolve"},
    {TelemetryStageId::PTTrace, "PT.Trace", "Main View/Deferred/Path Tracing/Trace"},
    {TelemetryStageId::PTRPTE, "PT.RPTE", "Main View/Deferred/Path Tracing/RPTE"},
    {TelemetryStageId::PTDenoiseDLSSRR, "PT.Denoise.DLSS_RR", "Main View/Deferred/Path Tracing/DLSS-RR"},
    {TelemetryStageId::PTDenoiseOIDN3, "PT.Denoise.OIDN3", "Main View/Deferred/Path Tracing/OIDN3"},
    {TelemetryStageId::PTDenoiseNRD, "PT.Denoise.NRD", "Main View/Deferred/Path Tracing/NRD"},
    {TelemetryStageId::PTResolveComponents,
     "PT.ResolveComponents",
     "Main View/Deferred/Path Tracing/Resolve Components"},
    {TelemetryStageId::PTComposite, "PT.Composite", "Main View/Deferred/Path Tracing/Composite"},
    {TelemetryStageId::PTRefractionLayer,
     "PT.RefractionLayer",
     "Main View/Deferred/Path Tracing/Refraction Layer"},
    {TelemetryStageId::PostDLSSSR, "Post.DLSS_SR", "Main View/Post/DLSS-SR"},
    {TelemetryStageId::PostDLSS5, "Post.DLSS5", "Main View/Post/DLSS 5"},
}};

bool TelemetryModule::enabled() const
{
  if (inst_.scene == nullptr ||
      (inst_.scene->eevee.flag & SCE_EEVEE_PERFORMANCE_PROFILER) == 0)
  {
    return false;
  }
  /* Material/thumbnail previews use the same EEVEE render callback but are not the user's final
   * render. Do not let them clear or publish into the final-render performance registry. */
  return inst_.render == nullptr || (inst_.render->flag & RE_ENGINE_PREVIEW) == 0;
}

void TelemetryModule::source_deactivate()
{
  if (!source_state_ || source_state_->closed) {
    return;
  }

  reset();
  source_state_->pending_gpu_frames.clear();
  source_state_->closed = true;

  /* Profiler disable is a live transition, so the Instance's Scene pointer is still valid and a
   * closed snapshot can be published immediately. */
  if (inst_.scene == nullptr) {
    return;
  }
  const TelemetryFrameRecord *record = last_viewport_record();
  if (record != nullptr) {
    this->publish_viewport_snapshot(*record, viewport_summary_line(), viewport_report());
  }
  if (BLI_thread_is_main()) {
    Scene *notify_scene = DEG_get_original(inst_.scene);
    if (notify_scene == nullptr) {
      notify_scene = inst_.scene;
    }
    WM_main_add_notifier(NC_SPACE | ND_SPACE_OUTLINER | NA_EDITED, notify_scene);
  }
}

bool TelemetryModule::epoch_inputs_update(const bool profiler_enabled,
                                          const int extent_x,
                                          const int extent_y,
                                          const int output_offset_x,
                                          const int output_offset_y,
                                          const int output_extent_x,
                                          const int output_extent_y)
{
  if (!source_state_->profiler_inputs_initialized) {
    const bool reactivating = source_state_->closed && profiler_enabled;
    source_state_->profiler_inputs_initialized = true;
    source_state_->profiler_enabled = profiler_enabled;
    source_state_->extent_x = extent_x;
    source_state_->extent_y = extent_y;
    source_state_->output_offset_x = output_offset_x;
    source_state_->output_offset_y = output_offset_y;
    source_state_->output_extent_x = output_extent_x;
    source_state_->output_extent_y = output_extent_y;
    if (reactivating) {
      reset_epoch(true);
      source_state_->closed = false;
    }
    return reactivating;
  }
  const bool changed = source_state_->profiler_enabled != profiler_enabled ||
                       source_state_->extent_x != extent_x ||
                       source_state_->extent_y != extent_y ||
                       source_state_->output_offset_x != output_offset_x ||
                       source_state_->output_offset_y != output_offset_y ||
                       source_state_->output_extent_x != output_extent_x ||
                       source_state_->output_extent_y != output_extent_y;
  if (changed) {
    const bool profiler_disabled = source_state_->profiler_enabled && !profiler_enabled;
    const bool profiler_changed = source_state_->profiler_enabled != profiler_enabled;
    if (profiler_disabled) {
      this->source_deactivate();
    }
    source_state_->profiler_enabled = profiler_enabled;
    source_state_->extent_x = extent_x;
    source_state_->extent_y = extent_y;
    source_state_->output_offset_x = output_offset_x;
    source_state_->output_offset_y = output_offset_y;
    source_state_->output_extent_x = output_extent_x;
    source_state_->output_extent_y = output_extent_y;
    /* Toggling the profiler starts a fresh source session. Geometry changes start a fresh epoch
     * as well, because timing histories from different render borders are not comparable. */
    reset_epoch(profiler_changed);
    if (profiler_enabled) {
      source_state_->closed = false;
    }
  }
  return changed;
}

bool TelemetryModule::source_binding_update(const uint32_t scene_session_uid,
                                            const char *view_layer_name)
{
  const std::string layer_name = view_layer_name ? view_layer_name : "";
  const bool was_closed = source_state_->closed;
  /* The previous state identifies an instance teardown, while the current flag distinguishes it
   * from a source that is still closed because the profiler is disabled. */
  const bool reactivating = was_closed && source_state_->profiler_enabled && enabled();
  if (!source_state_->binding_initialized) {
    source_state_->binding_initialized = true;
    source_state_->scene_session_uid = scene_session_uid;
    source_state_->view_layer_name = layer_name;
    if (reactivating) {
      reset_epoch(true);
      source_state_->closed = false;
    }
    return reactivating;
  }
  const bool changed = source_state_->scene_session_uid != scene_session_uid ||
                       source_state_->view_layer_name != layer_name;
  if (changed || reactivating) {
    reset_epoch(true);
  }
  if (changed) {
    source_state_->scene_session_uid = scene_session_uid;
    source_state_->view_layer_name = layer_name;
  }
  if (reactivating) {
    source_state_->closed = false;
  }
  return changed || reactivating;
}

void TelemetryModule::render_view_name_set(const char *render_view_name)
{
  source_state_->render_view_name = render_view_name ? render_view_name : "";
}

void TelemetryModule::render_run_id_set(const uint64_t render_run_id)
{
  source_state_->render_run_id = render_run_id;
}

uint64_t TelemetryModule::source_id()
{
  return source_state_->source_id;
}

TelemetryRuntimeMode TelemetryModule::runtime_mode() const
{
  if (inst_.is_baking()) {
    return TelemetryRuntimeMode::Bake;
  }
  if (inst_.is_viewport_image_render) {
    return TelemetryRuntimeMode::ViewportImageRender;
  }
  if (inst_.is_viewport()) {
    return TelemetryRuntimeMode::Viewport;
  }
  return TelemetryRuntimeMode::FinalRender;
}

int TelemetryModule::average_window() const
{
  if (inst_.scene == nullptr) {
    return 8;
  }
  const int value = inst_.scene->eevee.performance_profiler_average_window;
  return (value > 0) ? value : 8;
}

bool TelemetryModule::use_time_sort() const
{
  return inst_.scene != nullptr &&
         (inst_.scene->eevee.flag & SCE_EEVEE_PERFORMANCE_PROFILER_SORT_BY_TIME) != 0;
}

bool TelemetryModule::gpu_timings_enabled() const
{
  return inst_.scene != nullptr &&
         (inst_.scene->eevee.performance_profiler_viewport_pause & 2) == 0 &&
         GPU_backend_get_type() == GPU_BACKEND_VULKAN && GPU_context_active_get() != nullptr;
}

bool TelemetryModule::gpu_strict_enabled() const
{
  return inst_.scene != nullptr &&
         (inst_.scene->eevee.performance_profiler_viewport_pause & 4) != 0;
}

bool TelemetryModule::viewport_publish_paused() const
{
  return inst_.scene != nullptr && (inst_.scene->eevee.performance_profiler_viewport_pause & 1);
}

void TelemetryModule::frame_begin(const TelemetryRuntimeMode mode)
{
  if (!enabled()) {
    return;
  }

  profiler_accounting_start_time_ = 0.0;
  current_frame_ = {};
  scope_stack_.clear();
  TelemetryScopeNode root;
  root.stage = TelemetryStageId::Count;
  current_frame_.scope_nodes.append(std::move(root));
  inst_.light_probes.probe_costs_reset();
  current_frame_.runtime_mode = mode;
  current_frame_.source_id = source_id();
  current_frame_.epoch = source_state_->epoch;
  current_frame_.scene_session_uid = source_state_->scene_session_uid;
  current_frame_.render_run_id = source_state_->render_run_id;
  current_frame_.view_layer_name = source_state_->view_layer_name;
  current_frame_.render_view_name = source_state_->render_view_name;
  const int2 frame_extent = inst_.film.display_extent_get();
  current_frame_.resolution_x = frame_extent.x;
  current_frame_.resolution_y = frame_extent.y;
  current_frame_.is_playback = (mode == TelemetryRuntimeMode::Viewport) && inst_.is_playback;
  current_frame_.frame = (inst_.scene != nullptr) ? inst_.scene->r.cfra : 0;
  current_frame_.sample_index = ELEM(mode,
                                     TelemetryRuntimeMode::Viewport,
                                     TelemetryRuntimeMode::ViewportImageRender,
                                     TelemetryRuntimeMode::Bake) ?
                                    int(inst_.sampling.viewport_sample_index()) :
                                    int(inst_.sampling.sample_index());
  current_frame_.sample_count = inst_.sampling.sample_count();
  frame_start_time_ = BLI_time_now_seconds();
  gpu_strict_ = gpu_strict_enabled();
  if (gpu_timings_enabled() &&
      (mode == TelemetryRuntimeMode::FinalRender ||
       (ELEM(mode, TelemetryRuntimeMode::Viewport, TelemetryRuntimeMode::ViewportImageRender) &&
        !viewport_publish_paused())))
  {
    gpu_queries_ = gpu::TimestampPool::create();
    gpu_frame_begin_ = gpu_queries_ ? gpu_queries_->timestamp_write(gpu_strict_) : -1;
  }
  frame_active_ = true;
}

void TelemetryModule::snapshot_features()
{
  if (inst_.scene == nullptr) {
    return;
  }

  TelemetryFeatureSnapshot &features = current_frame_.features;
  features.has_ao = (inst_.scene->eevee.flag & SCE_EEVEE_GTAO_ENABLED) != 0;
  features.has_dof = inst_.depth_of_field.postfx_enabled();
  features.has_motion_blur = inst_.motion_blur.postfx_enabled();
  features.has_volume = inst_.volume.enabled();
  features.has_raytracing = inst_.raytracing.use_raytracing();
  features.path_tracing = inst_.path_tracing.enabled();
  features.path_tracing_compiling = inst_.path_tracing.pipeline_pending();
  features.filter_material_count = inst_.filter_materials.material_count();
  features.render_texture_count = BLI_listbase_count(&inst_.scene->eevee.render_textures);
  features.light_count = inst_.lights.light_count();
  features.probe_count = inst_.light_probes.probe_count();
  features.npr_material_count = inst_.materials.npr_material_count();
  features.raycast_material_count = inst_.materials.raycast_material_count();
  features.glsl_function_material_count = inst_.materials.glsl_function_material_count();
}

void TelemetryModule::object_update_add(const int recalc)
{
  if (!enabled() || !frame_active_) {
    return;
  }
  const int relevant = recalc & (ID_RECALC_TRANSFORM | ID_RECALC_GEOMETRY | ID_RECALC_SHADING);
  if (relevant) {
    const int index = relevant == ID_RECALC_TRANSFORM ? 0 :
                      relevant == ID_RECALC_GEOMETRY  ? 1 :
                      relevant == ID_RECALC_SHADING   ? 2 :
                                                        3;
    current_frame_.object_updates[index]++;
  }
}

bool TelemetryModule::frame_has_stage_samples(const TelemetryFrameRecord &record) const
{
  for (const TelemetryStageSample &stage : record.stages) {
    if (stage.call_count > 0) {
      return true;
    }
  }
  return false;
}

void TelemetryModule::frame_end()
{
  if (!enabled() || !frame_active_) {
    return;
  }

  const bool measure_profiler_accounting = current_frame_.has_shared_draw_timing;
  const double profiler_accounting_start = measure_profiler_accounting ?
                                               (profiler_accounting_start_time_ > 0.0 ?
                                                    profiler_accounting_start_time_ :
                                                    BLI_time_now_seconds()) :
                                               0.0;

  current_frame_.sample_index = ELEM(current_frame_.runtime_mode,
                                     TelemetryRuntimeMode::Viewport,
                                     TelemetryRuntimeMode::ViewportImageRender,
                                     TelemetryRuntimeMode::Bake) ?
                                    int(inst_.sampling.viewport_sample_index()) :
                                    int(inst_.sampling.sample_index());
  current_frame_.sample_count = inst_.sampling.sample_count();
  const double frame_end_time = BLI_time_now_seconds();
  current_frame_.sampling_finished = current_frame_.runtime_mode == TelemetryRuntimeMode::FinalRender && inst_.sampling.finished();
  if (!current_frame_.has_shared_draw_timing) {
    current_frame_.total_cpu_ms = (frame_end_time - frame_start_time_) * 1000.0;
  }
  snapshot_features();
  if (current_frame_.features.path_tracing && inst_.scene != nullptr) {
    const int user_pt_spp = (inst_.path_tracing.realtime_1spp() ||
                             inst_.scene->eevee.pathtracing_debug_view != 0 ||
                             inst_.scene->eevee.pathtracing_samples_initialized == 0) ?
                                1 :
                                std::clamp(inst_.scene->eevee.pathtracing_samples_per_pixel, 1, 16);
    current_frame_.pt_spp = (user_pt_spp > 1) ? user_pt_spp :
                                                std::max(1, inst_.sampling.auto_pt_spp());
    if (Scene *orig_scene = DEG_get_original(inst_.scene);
        orig_scene != nullptr && orig_scene->runtime != nullptr)
    {
      const auto &rt = orig_scene->runtime->eevee_performance;
      current_frame_.pt_backend = rt.pt_active_tracing_backend_get();
      current_frame_.pt_denoiser = rt.pt_active_denoiser_backend_get();
      current_frame_.pt_res_scale = rt.pt_active_res_scale_get();
    }
  }
  current_frame_.gpu_timings_strict = gpu_strict_;

  auto build_scope_paths = [](const TelemetryFrameRecord &rec) {
    Vector<std::string> paths(rec.scope_nodes.size());
    if (rec.scope_nodes.is_empty()) {
      return paths;
    }
    paths[0] = "root";
    Vector<int> stack;
    stack.append(0);
    while (!stack.is_empty()) {
      const int idx = stack.pop_last();
      const TelemetryScopeNode &node = rec.scope_nodes[idx];
      for (const int child_idx : node.children) {
        if (child_idx < 0 || child_idx >= rec.scope_nodes.size()) {
          continue;
        }
        const TelemetryScopeNode &child = rec.scope_nodes[child_idx];
        paths[child_idx] = paths[idx] + "/" + std::to_string(int(child.stage)) + ":" +
                           child.subject;
        stack.append(child_idx);
      }
    }
    return paths;
  };

  const bool is_viewport_mode = ELEM(current_frame_.runtime_mode,
                                     TelemetryRuntimeMode::Viewport,
                                     TelemetryRuntimeMode::ViewportImageRender);
  const bool has_main_view =
      current_frame_.stages[int(TelemetryStageId::MainView)].call_count > 0;
  const bool is_converged_cached_redraw =
      is_viewport_mode && !has_main_view && inst_.sampling.finished_viewport() &&
      source_state_->has_last_rendered_viewport_record;

  if (gpu_queries_) {
    if (gpu_frame_begin_ >= 0) {
      gpu_end(0, gpu_frame_begin_);
      gpu_frame_begin_ = -1;
    }
    if (current_frame_.runtime_mode == TelemetryRuntimeMode::FinalRender) {
      gpu_queries_->timestamp_resolve(true);
      for (const GpuInterval &interval : gpu_intervals_) {
        double ms = 0.0;
        if (interval.node >= 0 && interval.node < current_frame_.scope_nodes.size() &&
            gpu_queries_->timestamp_duration(interval.begin, interval.end, ms))
        {
          TelemetryScopeNode &node = current_frame_.scope_nodes[interval.node];
          node.gpu_ms += ms;
          node.gpu_calls++;
        }
      }
      if (!current_frame_.scope_nodes.is_empty() && current_frame_.scope_nodes[0].gpu_calls > 0) {
        current_frame_.total_gpu_ms = current_frame_.scope_nodes[0].gpu_ms;
        current_frame_.has_gpu_timings = true;
      }
      else {
        for (const TelemetryScopeNode &node : current_frame_.scope_nodes) {
          if (node.gpu_calls > 0) {
            current_frame_.has_gpu_timings = true;
            break;
          }
        }
      }
    }
    else if (!is_converged_cached_redraw) {
      /* Viewport / ViewportImageRender: zero-stall async ring-buffer (NO GPU_finish()). */
      const Vector<std::string> paths = build_scope_paths(current_frame_);
      TelemetrySourceState::PendingGpuFrame pf;
      pf.pool = std::move(gpu_queries_);
      pf.epoch = source_state_->epoch;
      pf.strict = gpu_strict_;
      pf.intervals.reserve(gpu_intervals_.size());
      for (const GpuInterval &interval : gpu_intervals_) {
        if (interval.node >= 0 && interval.node < paths.size()) {
          pf.intervals.append({paths[interval.node], interval.begin, interval.end});
        }
      }
      source_state_->pending_gpu_frames.append(std::move(pf));
      while (source_state_->pending_gpu_frames.size() > 4) {
        source_state_->pending_gpu_frames.remove(0);
      }
    }
    gpu_queries_.reset();
    gpu_frame_begin_ = -1;
    gpu_intervals_.clear();
  }

  /* Poll pending async viewport GPU timestamp pools without blocking. */
  bool resolved_new_gpu = false;
  if (is_viewport_mode) {
    const int max_win = std::max(1, average_window());
    for (int i = 0; i < source_state_->pending_gpu_frames.size();) {
      auto &pf = source_state_->pending_gpu_frames[i];
      if (pf.epoch != source_state_->epoch) {
        source_state_->pending_gpu_frames.remove(i);
        continue;
      }
      pf.pool->timestamp_resolve(false);
      const bool ready = pf.pool->timestamp_is_ready();
      if (ready || pf.age >= 2) {
        std::unordered_map<std::string, std::pair<double, int>> resolved;
        bool any_ok = false;
        for (const auto &iv : pf.intervals) {
          double ms = 0.0;
          if (pf.pool->timestamp_duration(iv.begin, iv.end, ms)) {
            auto &entry = resolved[iv.scope_path];
            entry.first += ms;
            entry.second += 1;
            any_ok = true;
          }
        }
        if (any_ok && (ready || pf.age >= 12)) {
          for (const auto &[path, val] : resolved) {
            source_state_->last_resolved_gpu[path] = val;
            Vector<double> &hist = source_state_->gpu_history[path];
            hist.append(val.first);
            while (hist.size() > max_win) {
              hist.remove(0);
            }
          }
          source_state_->last_gpu_strict = pf.strict;
          resolved_new_gpu = true;
          source_state_->pending_gpu_frames.remove(i);
          continue;
        }
      }
      pf.age++;
      if (pf.age > 12) {
        source_state_->pending_gpu_frames.remove(i);
        continue;
      }
      i++;
    }

    if (is_converged_cached_redraw) {
      TelemetryFrameRecord &last_rendered = source_state_->last_rendered_viewport_record;
      if (current_frame_.has_shared_draw_timing && last_rendered.has_shared_draw_timing &&
          !current_frame_.scope_nodes.is_empty() && !last_rendered.scope_nodes.is_empty())
      {
        for (int index = current_frame_.scope_nodes[0].children.size() - 1; index >= 0; index--) {
          const int child_idx = current_frame_.scope_nodes[0].children[index];
          if (current_frame_.scope_nodes[child_idx].stage == TelemetryStageId::DrawSubmissionShared)
          {
            current_frame_.scope_nodes[0].children.remove(index);
          }
        }
        for (const int src_child : last_rendered.scope_nodes[0].children) {
          if (last_rendered.scope_nodes[src_child].stage == TelemetryStageId::DrawSubmissionShared)
          {
            scope_node_clone_subtree(last_rendered, src_child, current_frame_, 0);
            break;
          }
        }
        current_frame_.draw_submission_ms = last_rendered.draw_submission_ms;
        current_frame_.total_cpu_ms = current_frame_.draw_sync_ms +
                                      current_frame_.draw_submission_ms;
      }
      else if (!current_frame_.scope_nodes.is_empty() && !last_rendered.scope_nodes.is_empty()) {
        for (const int src_child : last_rendered.scope_nodes[0].children) {
          const TelemetryStageId st = last_rendered.scope_nodes[src_child].stage;
          if (!ELEM(st,
                    TelemetryStageId::SyncBegin,
                    TelemetryStageId::SyncObjects,
                    TelemetryStageId::SyncEnd,
                    TelemetryStageId::DrawSyncShared))
          {
            scope_node_clone_subtree(last_rendered, src_child, current_frame_, 0);
          }
        }
        current_frame_.total_cpu_ms = last_rendered.total_cpu_ms;
      }

      for (int s = 0; s < stage_count; s++) {
        const bool is_submission_stage =
            (s >= int(TelemetryStageId::DrawSubmissionShared) &&
             s <= int(TelemetryStageId::DrawSubmissionFramebufferRestore));
        if (current_frame_.stages[s].call_count == 0 || is_submission_stage) {
          current_frame_.stages[s] = last_rendered.stages[s];
        }
      }

      current_frame_.average_total_cpu_ms = last_rendered.average_total_cpu_ms;
      current_frame_.average_stage_values = last_rendered.average_stage_values;
      current_frame_.total_gpu_ms = last_rendered.total_gpu_ms;
      current_frame_.has_gpu_timings = last_rendered.has_gpu_timings;
      current_frame_.gpu_timings_strict = last_rendered.gpu_timings_strict;
      if (!current_frame_.has_cross_engine_gpu && last_rendered.has_cross_engine_gpu) {
        current_frame_.has_cross_engine_gpu = true;
        current_frame_.gpu_total_viewport_ms = last_rendered.gpu_total_viewport_ms;
        current_frame_.gpu_eevee_ms = last_rendered.gpu_eevee_ms;
        current_frame_.gpu_overlay_ms = last_rendered.gpu_overlay_ms;
        current_frame_.gpu_compositor_ms = last_rendered.gpu_compositor_ms;
        current_frame_.gpu_gpencil_ms = last_rendered.gpu_gpencil_ms;
      }
      if (current_frame_.pt_backend.empty()) {
        current_frame_.pt_backend = last_rendered.pt_backend;
        current_frame_.pt_denoiser = last_rendered.pt_denoiser;
        current_frame_.pt_res_scale = last_rendered.pt_res_scale;
        current_frame_.pt_spp = last_rendered.pt_spp;
      }
      if (!current_frame_.scope_nodes.is_empty() && !last_rendered.scope_nodes.is_empty()) {
        current_frame_.scope_nodes[0].gpu_ms = last_rendered.scope_nodes[0].gpu_ms;
        current_frame_.scope_nodes[0].gpu_calls = last_rendered.scope_nodes[0].gpu_calls;
        current_frame_.scope_nodes[0].average_gpu_ms = last_rendered.scope_nodes[0].average_gpu_ms;
      }
    }

    auto apply_resolved_gpu = [&](TelemetryFrameRecord &rec) {
      if (source_state_->last_resolved_gpu.empty()) {
        return;
      }
      const Vector<std::string> paths = build_scope_paths(rec);
      for (int idx = 0; idx < rec.scope_nodes.size(); idx++) {
        const auto it = source_state_->last_resolved_gpu.find(paths[idx]);
        if (it != source_state_->last_resolved_gpu.end()) {
          TelemetryScopeNode &node = rec.scope_nodes[idx];
          node.gpu_ms = it->second.first;
          node.gpu_calls = it->second.second;
          rec.has_gpu_timings = true;
          const auto hit = source_state_->gpu_history.find(paths[idx]);
          if (hit != source_state_->gpu_history.end() && !hit->second.is_empty()) {
            double sum = 0.0;
            for (double v : hit->second) {
              sum += v;
            }
            node.average_gpu_ms = sum / double(hit->second.size());
          }
        }
      }
      if (!rec.scope_nodes.is_empty() && rec.scope_nodes[0].gpu_calls > 0) {
        rec.total_gpu_ms = rec.scope_nodes[0].gpu_ms;
      }
      rec.gpu_timings_strict = source_state_->last_gpu_strict;
    };

    apply_resolved_gpu(current_frame_);
    if (is_converged_cached_redraw && resolved_new_gpu) {
      apply_resolved_gpu(source_state_->last_rendered_viewport_record);
    }
  }
  {
    const auto &updates = current_frame_.object_updates;
    const auto &v = inst_.velocity.runtime_stats_get();
    current_frame_.sync_details = fmt::format(
        "  Object Updates: transform_only={} geometry_only={} shading_only={} mixed={}\n"
        "  Sync Analysis: materials={} material_hits={} skipped_slots={} lights={} light_hits={} "
        "attribute_sets={} attribute_hits={} mesh_requests={}\n"
        "  Velocity Buffers: snapshot_vertices={} copy_bytes={} geometry_reallocations={} "
        "geometry_shrinks={} indirection_reallocations={} indirection_shrinks={} upload_bytes={} "
        "geometry_capacity_bytes={} indirection_capacity_bytes={} copy_cpu_ms={:.3f}\n",
        updates[0],
        updates[1],
        updates[2],
        updates[3],
        inst_.materials.node_tree_info_count(),
        inst_.materials.node_tree_info_hits(),
        inst_.materials.skipped_material_slots(),
        inst_.lights.node_tree_info_count(),
        inst_.lights.node_tree_info_hits(),
        inst_.sync.object_attribute_request_count(),
        inst_.sync.object_attribute_request_hits(),
        inst_.sync.mesh_attribute_requests(),
        v.snapshot_vertices,
        v.snapshot_copy_bytes,
        v.geometry_reallocations,
        v.geometry_shrinks,
        v.indirection_reallocations,
        v.indirection_shrinks,
        v.upload_bytes,
        v.geometry_capacity_bytes,
        v.indirection_capacity_bytes,
        v.snapshot_cpu_ms);
    const DEGMaterialEvalStats eval = DEG_material_eval_profile_get(inst_.depsgraph);
    current_frame_.sync_details += fmt::format(
        "  Material Evaluation (last depsgraph evaluation): reused={} non_time={} "
        "unsupported_material={} driver_nla={} action_layout={} socket={} sequence={} "
        "external_id={} no_action={} value_changed={} generated_source={} referenced_object={} "
        "shader_pending={} no_gpu_cache={} state_cpu_ms={:.3f}\n",
        eval.reasons[0],
        eval.reasons[1],
        eval.reasons[2],
        eval.reasons[3],
        eval.reasons[4],
        eval.reasons[5],
        eval.reasons[6],
        eval.reasons[7],
        eval.reasons[8],
        eval.reasons[9],
        eval.reasons[10],
        eval.reasons[11],
        eval.reasons[12],
        eval.reasons[13],
        double(eval.state_nanoseconds) / 1e6);
  }
  current_frame_.shadow_light_costs.clear();
  for (const TelemetryShadowLightCost &cost : inst_.lights.shadow_light_costs()) {
    current_frame_.shadow_light_costs.append(cost);
  }
  current_frame_.probe_costs.clear();
  for (const TelemetryProbeCost &cost : inst_.light_probes.probe_costs()) {
    current_frame_.probe_costs.append(cost);
  }
  std::sort(current_frame_.probe_costs.begin(),
            current_frame_.probe_costs.end(),
            [](const TelemetryProbeCost &a, const TelemetryProbeCost &b) {
              return a.estimated_work > b.estimated_work;
            });
  double total_probe_work = 0.0;
  for (const TelemetryProbeCost &cost : current_frame_.probe_costs) {
    total_probe_work += cost.estimated_work;
  }
  if (total_probe_work > 0.0) {
    for (TelemetryProbeCost &cost : current_frame_.probe_costs) {
      const double share_percent = (cost.estimated_work / total_probe_work) * 100.0;
      cost.level = share_percent >= 50.0 ? "HIGH" :
                   share_percent >= 20.0 ? "MEDIUM" :
                                           "LOW";
    }
  }
  if (is_viewport_mode && !frame_has_stage_samples(current_frame_)) {
    frame_active_ = false;
    scope_stack_.clear();
    profiler_accounting_start_time_ = 0.0;
    return;
  }

  /* History averages only read scalar timings and the scope tree. Keep the potentially large
   * light/probe/material diagnostic vectors out of every retained history entry; otherwise the
   * profiler itself periodically copies and frees them while trying to explain a frame. */
  Vector<TelemetryShadowLightCost> shadow_light_costs =
      std::move(current_frame_.shadow_light_costs);
  Vector<TelemetryProbeCost> probe_costs = std::move(current_frame_.probe_costs);
  Vector<TelemetryMaterialHotspot> material_hotspots =
      std::move(current_frame_.material_hotspots);

  const int mode_index = int(current_frame_.runtime_mode);
  current_frame_.capture_seq = source_state_->capture_seq + 1;
  Vector<TelemetryFrameRecord> &history = source_state_->history[mode_index];
  if (!is_converged_cached_redraw) {
    history.append(current_frame_);
    if (history.size() > history_limit_) {
      history.remove(0);
    }
    const int average_count = min_ii(average_window(), history.size());
    if (average_count > 0) {
      double total_average = 0.0;
      std::array<double, stage_count> stage_average{};
      for (int offset = 0; offset < average_count; offset++) {
        const TelemetryFrameRecord &history_record =
            history[history.size() - 1 - offset];
        total_average += history_record.total_cpu_ms;
        for (int stage_index = 0; stage_index < stage_count; stage_index++) {
          stage_average[stage_index] += history_record.stages[stage_index].cpu_ms;
        }
      }
      current_frame_.average_total_cpu_ms = total_average / double(average_count);
      for (int stage_index = 0; stage_index < stage_count; stage_index++) {
        current_frame_.average_stage_values[stage_index] =
            stage_average[stage_index] / double(average_count);
      }
      ScopePath scope_path;
      for (const int child_index : current_frame_.scope_nodes[0].children) {
        scope_node_averages_update(
            current_frame_, history, average_count, child_index, scope_path);
      }
    }
    if (is_viewport_mode && has_main_view) {
      source_state_->last_rendered_viewport_record = current_frame_;
      source_state_->has_last_rendered_viewport_record = true;
    }
  }
  else if (!history.is_empty() && !current_frame_.scope_nodes.is_empty()) {
    const int average_count = min_ii(average_window(), history.size());
    ScopePath scope_path;
    for (const int child_index : current_frame_.scope_nodes[0].children) {
      if (current_frame_.scope_nodes[child_index].stage == TelemetryStageId::DrawSyncShared) {
        scope_node_averages_update(
            current_frame_, history, average_count, child_index, scope_path);
      }
    }
  }
  if (measure_profiler_accounting) {
    current_frame_.profiler_accounting_ms =
        (BLI_time_now_seconds() - profiler_accounting_start) * 1000.0;
  }
  current_frame_.shadow_light_costs = std::move(shadow_light_costs);
  current_frame_.probe_costs = std::move(probe_costs);
  current_frame_.material_hotspots = std::move(material_hotspots);
  source_state_->last_records[mode_index] = current_frame_;
  source_state_->has_last_record[mode_index] = true;
  source_state_->capture_seq++;

  if (inst_.scene != nullptr) {
    Scene *scene_orig = DEG_get_original(inst_.scene);
    Scene *notify_scene = (scene_orig != nullptr) ? scene_orig : inst_.scene;

    /* Publish every completed viewport sample. This keeps sample progress and short sync spikes
     * visible instead of merging several samples behind a wall-clock throttle. */
    if (is_viewport_mode) {
      maybe_publish_cached_viewport();
    }

    if (current_frame_.runtime_mode == TelemetryRuntimeMode::FinalRender) {
      const std::string render_summary = render_report();
      publish_render_snapshot(current_frame_, render_summary);
      if (BLI_thread_is_main()) {
        WM_main_add_notifier(NC_SPACE | ND_SPACE_OUTLINER | NA_EDITED, notify_scene);
      }
    }
  }

  frame_active_ = false;
  profiler_accounting_start_time_ = 0.0;
}

void TelemetryModule::maybe_begin_viewport_frame()
{
  if (!enabled() || frame_active_) {
    return;
  }
  if (inst_.draw_ctx == nullptr ||
      !ELEM(inst_.draw_ctx->mode, DRWContext::VIEWPORT, DRWContext::VIEWPORT_RENDER))
  {
    return;
  }
  if (ELEM(runtime_mode(), TelemetryRuntimeMode::Viewport, TelemetryRuntimeMode::ViewportImageRender))
  {
    frame_begin(runtime_mode());
  }
}

void TelemetryModule::maybe_end_viewport_frame()
{
  if (!enabled() || !frame_active_) {
    return;
  }
  if (inst_.draw_ctx == nullptr ||
      !ELEM(inst_.draw_ctx->mode, DRWContext::VIEWPORT, DRWContext::VIEWPORT_RENDER))
  {
    return;
  }
  if (ELEM(runtime_mode(), TelemetryRuntimeMode::Viewport, TelemetryRuntimeMode::ViewportImageRender))
  {
    frame_end();
  }
}

void TelemetryModule::maybe_begin_final_frame()
{
  if (!enabled() || frame_active_) {
    return;
  }
  if (runtime_mode() == TelemetryRuntimeMode::FinalRender) {
    frame_begin(TelemetryRuntimeMode::FinalRender);
  }
}

void TelemetryModule::maybe_end_final_frame()
{
  if (!enabled() || !frame_active_) {
    return;
  }
  if (runtime_mode() == TelemetryRuntimeMode::FinalRender) {
    frame_end();
  }
}

void TelemetryModule::cancel_frame()
{
  reset();
}

void TelemetryModule::maybe_publish_cached_viewport()
{
  if (!enabled() || inst_.scene == nullptr || viewport_publish_paused()) {
    return;
  }

  const TelemetryFrameRecord *record = last_viewport_record();
  if (record == nullptr) {
    return;
  }

  const std::string viewport_summary = viewport_summary_line();
  const std::string viewport_report = this->viewport_report();
  publish_viewport_snapshot(*record, viewport_summary, viewport_report);

  if (BLI_thread_is_main()) {
    Scene *notify_scene = DEG_get_original(inst_.scene);
    if (notify_scene == nullptr) {
      notify_scene = inst_.scene;
    }
    const double now = BLI_time_now_seconds();
    const bool sample_just_started = record->sample_index <= 1;
    const bool sample_complete = (record->sample_count < 0xFFFFFFu) &&
                                 (uint64_t(record->sample_index) >= record->sample_count);
    const bool elapsed = (source_state_->last_outliner_notify_time == 0.0) ||
                         ((now - source_state_->last_outliner_notify_time) >= 0.10);
    /* Throttle Outliner rebuilds to ~10 Hz during continuous sampling for responsive feedback. */
    if (sample_just_started || sample_complete || elapsed) {
      source_state_->last_outliner_notify_time = now;
      WM_main_add_notifier(NC_SPACE | ND_SPACE_OUTLINER | NA_EDITED, notify_scene);
    }
  }
}

void TelemetryModule::reset()
{
  gpu_queries_.reset();
  gpu_frame_begin_ = -1;
  gpu_intervals_.clear();
  frame_active_ = false;
  profiler_accounting_start_time_ = 0.0;
  scope_stack_.clear();
}

void TelemetryModule::reset_epoch(const bool clear_source_session)
{
  this->reset();
  current_frame_ = {};
  for (Vector<TelemetryFrameRecord> &history : source_state_->history) {
    history.clear();
  }
  for (bool &has_last_record : source_state_->has_last_record) {
    has_last_record = false;
  }
  source_state_->last_records = {};
  source_state_->has_last_rendered_viewport_record = false;
  source_state_->last_rendered_viewport_record = {};
  source_state_->epoch++;
  /* Always invalidate async GPU query pools and resolved timings across epoch changes so results
   * from a previous resolution or render border never leak into the new epoch. */
  source_state_->pending_gpu_frames.clear();
  source_state_->last_resolved_gpu.clear();
  source_state_->gpu_history.clear();
  source_state_->last_gpu_strict = false;
  source_state_->last_outliner_notify_time = 0.0;
  if (clear_source_session) {
    source_state_->last_published_viewport_summary.clear();
    source_state_->last_published_viewport_report.clear();
    /* Expire snapshots associated with the previous Scene, ViewLayer, or source session. The next
     * publish receives a fresh token and is therefore not mistaken for the old source. */
    source_state_->lifetime = std::make_shared<int>(0);
  }
}

void TelemetryModule::stage_add(const TelemetryStageId stage, const double elapsed_seconds)
{
  if (!enabled() || !frame_active_) {
    return;
  }
  TelemetryStageSample &sample = current_frame_.stages[int(stage)];
  sample.cpu_ms += elapsed_seconds * 1000.0;
  sample.call_count += 1;
}

void TelemetryModule::merge_draw_performance(const blender::DrawPerformanceMetrics &metrics)
{
  if (!enabled() || !frame_active_ || !metrics.valid || current_frame_.has_shared_draw_timing ||
      current_frame_.scope_nodes.is_empty())
  {
    return;
  }

  current_frame_.has_shared_draw_timing = true;
  current_frame_.has_last_evaluation = metrics.has_last_evaluation;
  current_frame_.last_evaluation_ms = metrics.last_evaluation_ms;
  current_frame_.depsgraph_eval_serial = metrics.depsgraph_eval_serial;
  current_frame_.draw_sync_ms = metrics.sync_total_ms;
  current_frame_.draw_submission_ms = metrics.submission_total_ms;
  current_frame_.total_cpu_ms = metrics.sync_total_ms + metrics.submission_total_ms;
  if (metrics.has_cross_engine_gpu) {
    current_frame_.has_cross_engine_gpu = true;
    current_frame_.gpu_total_viewport_ms = metrics.gpu_total_viewport_ms;
    current_frame_.gpu_eevee_ms = metrics.gpu_eevee_ms;
    current_frame_.gpu_overlay_ms = metrics.gpu_overlay_ms;
    current_frame_.gpu_compositor_ms = metrics.gpu_compositor_ms;
    current_frame_.gpu_gpencil_ms = metrics.gpu_gpencil_ms;
  }
  instance_cache_stats_set(metrics.instance_cache);

  auto add_flat_sample = [&](const TelemetryStageId stage, const double cpu_ms) {
    if (cpu_ms < 0.0) {
      return;
    }
    TelemetryStageSample &sample = current_frame_.stages[int(stage)];
    sample.cpu_ms += std::max(0.0, cpu_ms);
    sample.call_count += 1;
  };
  add_flat_sample(TelemetryStageId::DrawSyncShared, metrics.sync_total_ms);
  add_flat_sample(TelemetryStageId::DrawSyncEngineSetup, metrics.sync_engine_setup_ms);
  add_flat_sample(TelemetryStageId::DrawSyncEngineInit, metrics.sync_engine_init_ms);
  add_flat_sample(TelemetryStageId::DrawSyncManagerBegin, metrics.sync_manager_begin_ms);
  add_flat_sample(TelemetryStageId::DrawSyncEngineBegin, metrics.sync_engine_begin_ms);
  add_flat_sample(TelemetryStageId::DrawSyncModulesBegin, metrics.sync_modules_begin_ms);
  add_flat_sample(TelemetryStageId::DrawSyncObjectIteration, metrics.sync_object_iteration_ms);
  add_flat_sample(TelemetryStageId::DrawSyncDupliExtraction, metrics.sync_dupli_extraction_ms);
  add_flat_sample(TelemetryStageId::DrawSyncDelayedExtraction, metrics.sync_delayed_extraction_ms);
  add_flat_sample(TelemetryStageId::DrawSyncExtractionWait, metrics.sync_extraction_wait_ms);
  add_flat_sample(TelemetryStageId::DrawSyncCurvesUpdate, metrics.sync_curves_update_ms);
  add_flat_sample(TelemetryStageId::DrawSyncEngineEnd, metrics.sync_engine_end_ms);
  add_flat_sample(TelemetryStageId::DrawSyncManagerEnd, metrics.sync_manager_end_ms);
  add_flat_sample(TelemetryStageId::DrawSubmissionShared, metrics.submission_total_ms);
  add_flat_sample(TelemetryStageId::DrawSubmissionFramebuffer, metrics.submission_framebuffer_ms);
  add_flat_sample(TelemetryStageId::DrawSubmissionCallbacksPre,
                  metrics.submission_callbacks_pre_ms);
  add_flat_sample(TelemetryStageId::DrawSubmissionEngineDraw,
                  metrics.submission_engine_draw_ms);
  add_flat_sample(TelemetryStageId::DrawSubmissionCallbacksPost,
                  metrics.submission_callbacks_post_ms);
  add_flat_sample(TelemetryStageId::DrawSubmissionFramebufferRestore,
                  metrics.submission_framebuffer_restore_ms);

  const int sync_root = scope_node_find_or_add(
      current_frame_, 0, TelemetryStageId::DrawSyncShared);
  const int submission_root = scope_node_find_or_add(
      current_frame_, 0, TelemetryStageId::DrawSubmissionShared);
  current_frame_.scope_nodes[sync_root].cpu_ms += metrics.sync_total_ms;
  current_frame_.scope_nodes[sync_root].call_count += 1;
  current_frame_.scope_nodes[submission_root].cpu_ms += metrics.submission_total_ms;
  current_frame_.scope_nodes[submission_root].call_count += 1;

  auto add_scope_sample = [&](const int parent_index,
                              const TelemetryStageId stage,
                              const double cpu_ms) {
    if (cpu_ms >= 0.0) {
      scope_node_add_sample(current_frame_, parent_index, stage, std::max(0.0, cpu_ms));
    }
  };
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncEngineSetup, metrics.sync_engine_setup_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncEngineInit, metrics.sync_engine_init_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncManagerBegin, metrics.sync_manager_begin_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncEngineBegin, metrics.sync_engine_begin_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncModulesBegin, metrics.sync_modules_begin_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncObjectIteration, metrics.sync_object_iteration_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncDupliExtraction, metrics.sync_dupli_extraction_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncDelayedExtraction, metrics.sync_delayed_extraction_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncExtractionWait, metrics.sync_extraction_wait_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncCurvesUpdate, metrics.sync_curves_update_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncEngineEnd, metrics.sync_engine_end_ms);
  add_scope_sample(sync_root, TelemetryStageId::DrawSyncManagerEnd, metrics.sync_manager_end_ms);
  add_scope_sample(submission_root,
                   TelemetryStageId::DrawSubmissionFramebuffer,
                   metrics.submission_framebuffer_ms);
  add_scope_sample(submission_root,
                   TelemetryStageId::DrawSubmissionCallbacksPre,
                   metrics.submission_callbacks_pre_ms);
  add_scope_sample(submission_root,
                   TelemetryStageId::DrawSubmissionEngineDraw,
                   metrics.submission_engine_draw_ms);
  add_scope_sample(submission_root,
                   TelemetryStageId::DrawSubmissionCallbacksPost,
                   metrics.submission_callbacks_post_ms);
  add_scope_sample(submission_root,
                   TelemetryStageId::DrawSubmissionFramebufferRestore,
                   metrics.submission_framebuffer_restore_ms);

  const int sync_engine_begin = scope_node_find_or_add(
      current_frame_, sync_root, TelemetryStageId::DrawSyncEngineBegin);
  const int sync_object_iteration = scope_node_find_or_add(
      current_frame_, sync_root, TelemetryStageId::DrawSyncObjectIteration);
  const int sync_engine_end = scope_node_find_or_add(
      current_frame_, sync_root, TelemetryStageId::DrawSyncEngineEnd);
  scope_node_reparent_from_root(current_frame_, TelemetryStageId::SyncBegin, sync_engine_begin);
  scope_node_reparent_from_root(
      current_frame_, TelemetryStageId::SyncObjects, sync_object_iteration);
  scope_node_reparent_from_root(current_frame_, TelemetryStageId::SyncEnd, sync_engine_end);

  /* Engine draw owns the Eevee render scopes. Attach all scopes that were recorded directly below
   * the temporary tree root while retaining their original pipeline order. */
  const int submission_engine_draw = scope_node_find_or_add(
      current_frame_, submission_root, TelemetryStageId::DrawSubmissionEngineDraw);
  Vector<int> engine_draw_children;
  for (const int child_index : current_frame_.scope_nodes[0].children) {
    const TelemetryStageId stage = current_frame_.scope_nodes[child_index].stage;
    if (stage != TelemetryStageId::DrawSyncShared &&
        stage != TelemetryStageId::DrawSubmissionShared)
    {
      engine_draw_children.append(child_index);
    }
  }
  for (int index = current_frame_.scope_nodes[0].children.size() - 1; index >= 0; index--) {
    const int child_index = current_frame_.scope_nodes[0].children[index];
    const TelemetryStageId stage = current_frame_.scope_nodes[child_index].stage;
    if (stage == TelemetryStageId::DrawSyncShared ||
        stage == TelemetryStageId::DrawSubmissionShared)
    {
      continue;
    }
    current_frame_.scope_nodes[0].children.remove(index);
  }
  for (const int child_index : engine_draw_children) {
    current_frame_.scope_nodes[submission_engine_draw].children.append(child_index);
  }
}

void TelemetryModule::instance_cache_stats_set(const InstanceCacheStats &cache)
{
  current_frame_.instance_cache_report = fmt::format(
      "Instance Cache: hits={} cold={} instancer_rebuilds={} equivalent_outputs={} prototype_rebuilds={} "
      "unsupported={} visibility_fallbacks={} material_fallbacks={} device_fallbacks={} "
      "instances={} compact={} gpu_reused={} upload_bytes={} build_cpu={:.3f} ms\n",
      cache.hits,
      cache.cold_builds,
      cache.instancer_rebuilds,
      cache.equivalent_outputs,
      cache.prototype_rebuilds,
      cache.unsupported,
      cache.visibility_fallbacks,
      cache.material_fallbacks,
      cache.device_fallbacks,
      cache.instances,
      cache.compact_instances,
      cache.gpu_reused_instances,
      cache.gpu_upload_bytes,
      cache.build_ms);
}

void TelemetryModule::draw_performance_end(const blender::DrawPerformanceMetrics &metrics)
{
  if (!enabled() || !frame_active_ || !metrics.valid) {
    return;
  }
  profiler_accounting_start_time_ = BLI_time_now_seconds();
  this->merge_draw_performance(metrics);
  this->frame_end();
}

int TelemetryModule::gpu_begin(const TelemetryStageId stage)
{
  if (stage == TelemetryStageId::ReadResult && gpu_frame_begin_ >= 0) {
    gpu_end(0, gpu_frame_begin_);
    gpu_frame_begin_ = -1;
  }
  if (gpu_queries_ &&
      (ELEM(stage,
            TelemetryStageId::PlanarCapture,
            TelemetryStageId::ShadowSurface,
            TelemetryStageId::MainView,
            TelemetryStageId::MainBackground,
            TelemetryStageId::MainDeferred,
            TelemetryStageId::MainDeferredOpaque,
            TelemetryStageId::MainDeferredRefract,
            TelemetryStageId::MainDeferredRaytrace,
            TelemetryStageId::MainDeferredEvalLight,
            TelemetryStageId::MainDeferredSubsurface,
            TelemetryStageId::MainDeferredCombine) ||
       ELEM(stage,
            TelemetryStageId::MainAmbientOcclusion,
            TelemetryStageId::MainForward,
            TelemetryStageId::Decals,
            TelemetryStageId::DecalsFinalColor,
            TelemetryStageId::MainFilmAccumulate,
            TelemetryStageId::ScreenDisplace,
            TelemetryStageId::PostMotionBlur,
            TelemetryStageId::PostDepthOfField,
            TelemetryStageId::PostDLSSSR,
            TelemetryStageId::PostDLSS5) ||
       ELEM(stage,
            TelemetryStageId::MainVolumePrepass,
            TelemetryStageId::MainVolumeCompute,
            TelemetryStageId::MainVolumeComputeSetup,
            TelemetryStageId::MainVolumeScatter,
            TelemetryStageId::MainVolumeIntegration,
            TelemetryStageId::MainVolumeResolve,
            TelemetryStageId::MainDeferredHardwareShadows,
            TelemetryStageId::MainDeferredGBufferPass,
            TelemetryStageId::MainDeferredPathTracing,
            TelemetryStageId::NPRGraphWork) ||
       ELEM(stage,
            TelemetryStageId::NPRGraph,
            TelemetryStageId::MainDeferredNPR,
            TelemetryStageId::PTSyncBLAS,
            TelemetryStageId::PTSyncTLAS,
            TelemetryStageId::PTSyncUpload,
            TelemetryStageId::PTSurfaceEval,
            TelemetryStageId::PTLightShaders,
            TelemetryStageId::PTCaustics,
            TelemetryStageId::PTGBufferUnpack,
            TelemetryStageId::PTReGIR) ||
       ELEM(stage,
            TelemetryStageId::PTNEEAT,
            TelemetryStageId::PTSharcTrain,
            TelemetryStageId::PTSharcResolve,
            TelemetryStageId::PTTrace,
            TelemetryStageId::PTRPTE,
            TelemetryStageId::PTDenoiseDLSSRR,
            TelemetryStageId::PTDenoiseOIDN3,
            TelemetryStageId::PTDenoiseNRD,
            TelemetryStageId::PTResolveComponents,
            TelemetryStageId::PTComposite,
            TelemetryStageId::PTRefractionLayer)))
  {
    return gpu_queries_->timestamp_write(gpu_strict_);
  }
  return -1;
}

void TelemetryModule::gpu_end(int node, int begin)
{
  if (gpu_queries_ && begin >= 0 && node >= 0) {
    const int end = gpu_queries_->timestamp_write(gpu_strict_);
    if (end >= 0) {
      gpu_intervals_.append({node, begin, end});
    }
  }
}

int TelemetryModule::scope_begin(const TelemetryStageId stage, const char *subject)
{
  if (!enabled() || !frame_active_ || current_frame_.scope_nodes.is_empty()) {
    return -1;
  }

  const std::string_view subj = subject ? std::string_view(subject) : std::string_view();
  const int parent_index = scope_stack_.is_empty() ? 0 : scope_stack_.last();
  int node_index = -1;
  for (const int child_index : current_frame_.scope_nodes[parent_index].children) {
    const auto &child = current_frame_.scope_nodes[child_index];
    if (child.stage == stage && child.subject == subj) {
      node_index = child_index;
      break;
    }
  }
  if (node_index == -1) {
    TelemetryScopeNode node;
    node.stage = stage;
    if (subject) {
      node.subject = subject;
    }
    node_index = current_frame_.scope_nodes.size();
    current_frame_.scope_nodes.append(std::move(node));
    current_frame_.scope_nodes[parent_index].children.append(node_index);
  }
  scope_stack_.append(node_index);
  return node_index;
}

void TelemetryModule::scope_end(const int node_index, const double elapsed_seconds)
{
  if (node_index < 0 || !frame_active_ || scope_stack_.is_empty()) {
    return;
  }

  if (scope_stack_.last() != node_index) {
    /* A scope must be closed in LIFO order. Do not corrupt the rest of the capture if an
     * exceptional path violates that contract. */
    scope_stack_.clear();
    return;
  }

  TelemetryScopeNode &node = current_frame_.scope_nodes[node_index];
  node.cpu_ms += elapsed_seconds * 1000.0;
  node.call_count += 1;
  scope_stack_.pop_last();
}

void TelemetryModule::shadow_context_add(const TelemetryShadowContext context,
                                         const double elapsed_seconds,
                                         const int loop_count)
{
  if (!enabled() || !frame_active_ || context == TelemetryShadowContext::Count) {
    return;
  }
  TelemetryShadowContextSample &sample = current_frame_.shadow_contexts[int(context)];
  sample.cpu_ms += elapsed_seconds * 1000.0;
  sample.call_count += 1;
  sample.loop_count += loop_count;
}

void TelemetryModule::material_sync_add(const bool shader_queued,
                                        const bool optimize_queued,
                                        const bool fallback,
                                        const bool failed,
                                        const char *material_name)
{
  if (!enabled() || !frame_active_) {
    return;
  }
  const auto add_sample = [&](auto &sample) {
    sample.request_count += 1;
    sample.shader_queued_count += int64_t(shader_queued);
    sample.optimize_queued_count += int64_t(optimize_queued);
    sample.fallback_count += int64_t(fallback);
    sample.failed_count += int64_t(failed);
  };
  add_sample(current_frame_.material_sync);

  /* Name only requests with a concrete compilation/fallback problem. Successful material lookups
   * remain aggregate-only so normal object iteration does not pay for per-material string work. */
  if (!(shader_queued || optimize_queued || fallback || failed) || material_name == nullptr ||
      material_name[0] == '\0')
  {
    return;
  }
  for (TelemetryMaterialHotspot &hotspot : current_frame_.material_hotspots) {
    if (hotspot.name == material_name) {
      add_sample(hotspot);
      return;
    }
  }
  if (current_frame_.material_hotspots.size() >= material_hotspot_tracking_limit) {
    current_frame_.material_hotspot_untracked_count++;
    return;
  }
  TelemetryMaterialHotspot hotspot;
  hotspot.name = material_name;
  add_sample(hotspot);
  current_frame_.material_hotspots.append(std::move(hotspot));
}

void TelemetryModule::shader_wait_add(const int64_t queued_shaders,
                                      const int64_t queued_textures,
                                      const double elapsed_seconds)
{
  if (!enabled() || !frame_active_) {
    return;
  }

  TelemetryShaderWaitSample &sample = current_frame_.shader_waits;
  sample.wait_count += 1;
  sample.queued_shader_count += queued_shaders;
  sample.queued_texture_count += queued_textures;
  sample.cpu_ms += elapsed_seconds * 1000.0;
}

void TelemetryModule::pass_readback_add(const TelemetryPassReadbackType type,
                                        const char *name,
                                        const int width,
                                        const int height,
                                        const int channels,
                                        const double elapsed_seconds,
                                        const bool batched)
{
  if (!enabled() || !frame_active_ || type == TelemetryPassReadbackType::Count || width <= 0 ||
      height <= 0 || channels <= 0)
  {
    return;
  }

  TelemetryPassReadbackSample &sample = current_frame_.pass_readbacks[int(type)];
  if (current_frame_.runtime_mode == TelemetryRuntimeMode::FinalRender && name && name[0] &&
      (!batched || elapsed_seconds > 0.0))
  {
    const char *scope = batched ?
                            (type == TelemetryPassReadbackType::AOV ? "AOV Batch" :
                                                                      "Render Pass Batch") :
                            name;
    const int node = scope_begin(TelemetryStageId::PassReadback, scope);
    stage_add(TelemetryStageId::PassReadback, elapsed_seconds);
    scope_end(node, elapsed_seconds);
  }
  sample.pass_count += 1;
  sample.pixel_count += int64_t(width) * int64_t(height);
  sample.output_value_count += int64_t(width) * int64_t(height) * int64_t(channels);
  sample.cpu_ms += elapsed_seconds * 1000.0;
  if (name != nullptr && name[0] != '\0' && sample.pass_count <= pass_readback_name_limit) {
    if (!sample.names.empty()) {
      sample.names += ", ";
    }
    sample.names += name;
  }
}

const TelemetryFrameRecord *TelemetryModule::last_record(const TelemetryRuntimeMode mode) const
{
  const int mode_index = int(mode);
  return source_state_->has_last_record[mode_index] ?
             &source_state_->last_records[mode_index] :
             nullptr;
}

const TelemetryFrameRecord *TelemetryModule::last_viewport_record() const
{
  const TelemetryFrameRecord *viewport = last_record(TelemetryRuntimeMode::Viewport);
  const TelemetryFrameRecord *image_render = last_record(
      TelemetryRuntimeMode::ViewportImageRender);
  if (viewport == nullptr) {
    return image_render;
  }
  if (image_render == nullptr) {
    return viewport;
  }
  return (image_render->capture_seq > viewport->capture_seq) ? image_render : viewport;
}

double TelemetryModule::averaged_total_cpu_ms(const TelemetryRuntimeMode mode) const
{
  const Vector<TelemetryFrameRecord> &history = source_state_->history[int(mode)];
  if (history.is_empty()) {
    return 0.0;
  }

  const int window = min_ii(average_window(), history.size());
  double total = 0.0;
  for (int offset = 0; offset < window; offset++) {
    total += history[history.size() - 1 - offset].total_cpu_ms;
  }
  return total / double(window);
}

std::array<double, stage_count> TelemetryModule::averaged_stage_values(
    const TelemetryRuntimeMode mode) const
{
  std::array<double, stage_count> result{};
  const Vector<TelemetryFrameRecord> &history = source_state_->history[int(mode)];
  if (history.is_empty()) {
    return result;
  }

  const int window = min_ii(average_window(), history.size());
  for (int offset = 0; offset < window; offset++) {
    const TelemetryFrameRecord &record = history[history.size() - 1 - offset];
    for (int stage_index = 0; stage_index < stage_count; stage_index++) {
      result[stage_index] += record.stages[stage_index].cpu_ms;
    }
  }
  for (double &value : result) {
    value /= double(window);
  }
  return result;
}

std::shared_ptr<const bke::SceneEeveePerformanceSnapshot> TelemetryModule::build_snapshot(
    const TelemetryFrameRecord &record,
    const char *kind,
    const std::string &summary,
    const std::string &report,
    const uint64_t capture_seq) const
{
  auto snapshot = std::make_shared<bke::SceneEeveePerformanceSnapshot>();
  const auto &averages = record.average_stage_values;
  snapshot->id = fmt::format("{}-source-{}-epoch-{}", kind, record.source_id, record.epoch);
  if (std::strcmp(kind, "final_render") == 0) {
    snapshot->id = fmt::format("{}-scene-{}-run-{}-layer-{}-view-{}",
                               kind,
                               record.scene_session_uid,
                               record.render_run_id,
                               record.view_layer_name,
                               record.render_view_name.empty() ? "default" :
                                                                  record.render_view_name);
  }
  snapshot->kind = kind;
  snapshot->mode = telemetry_mode_label(record.runtime_mode);
  snapshot->status = record.is_playback ? "Playback Active" : sample_status_string(record);
  snapshot->source_label = snapshot->kind.rfind("viewport", 0) == 0 ?
                               fmt::format("Viewport {} ({}x{}, Samples {})",
                                           record.source_id,
                                           record.resolution_x,
                                           record.resolution_y,
                                           sample_progress_string(record)) :
                               (snapshot->kind == "final_render" ?
                                    fmt::format("Final Render scene {} run {} layer {} view {}",
                                                record.scene_session_uid,
                                                record.render_run_id,
                                                record.view_layer_name.empty() ? "<None>" :
                                                                                  record.view_layer_name,
                                                record.render_view_name.empty() ? "<default>" :
                                                                                   record.render_view_name) :
                                    fmt::format("{} scene {}",
                                                snapshot->mode,
                                                record.scene_session_uid));
  snapshot->source_id = record.source_id;
  snapshot->capture_seq = capture_seq;
  snapshot->epoch = record.epoch;
  snapshot->is_playback = record.is_playback;
  snapshot->scene_session_uid = record.scene_session_uid;
  snapshot->render_run_id = record.render_run_id;
  snapshot->view_layer_name = record.view_layer_name;
  snapshot->render_view_name = record.render_view_name;
  snapshot->frame = record.frame;
  snapshot->sample_index = record.sample_index;
  snapshot->sample_count = record.sample_count;
  snapshot->resolution_x = record.resolution_x;
  snapshot->resolution_y = record.resolution_y;
  snapshot->has_last_evaluation = record.has_last_evaluation;
  snapshot->last_evaluation_ms = record.last_evaluation_ms;
  snapshot->depsgraph_eval_serial = record.depsgraph_eval_serial;
  snapshot->total_cpu_ms = record.total_cpu_ms;
  snapshot->total_gpu_ms = record.total_gpu_ms;
  snapshot->has_gpu_timings = record.has_gpu_timings;
  snapshot->gpu_timings_strict = record.gpu_timings_strict;
  snapshot->pt_backend = record.pt_backend;
  snapshot->pt_denoiser = record.pt_denoiser;
  snapshot->pt_res_scale = record.pt_res_scale;
  snapshot->pt_spp = record.pt_spp;
  snapshot->instance_init_ms = instance_init_ms;
  for (const TelemetryPassReadbackSample &readback : record.pass_readbacks) {
    snapshot->readback_count += readback.pass_count;
    snapshot->readback_bytes += readback.output_value_count * sizeof(float);
  }
  snapshot->draw_sync_ms = record.draw_sync_ms;
  snapshot->draw_submission_ms = record.draw_submission_ms;
  snapshot->profiler_accounting_ms = record.profiler_accounting_ms;

  /* Merge window-level non-draw timings, swapchain wait/latency, and cross-engine GPU breakdown. */
  if (snapshot->kind.rfind("viewport", 0) == 0 && inst_.scene != nullptr) {
    Scene *scene_orig = DEG_get_original(inst_.scene);
    const bke::SceneEeveePerformanceRuntime *rt = scene_eevee_performance_runtime(
        scene_orig ? scene_orig : inst_.scene);
    if (rt != nullptr) {
      bke::ViewportFrameTiming ft = rt->window_timing_get();
      double pending_eval = 0.0, pending_py = 0.0;
      int pending_runs = 0;
      rt->scene_update_peek(pending_eval, pending_py, pending_runs);
      if (pending_eval > 0.0 || pending_py > 0.0) {
        ft.depsgraph_eval_ms = std::max(ft.depsgraph_eval_ms, pending_eval);
        ft.python_handlers_ms = std::max(ft.python_handlers_ms, pending_py);
        ft.python_handler_count = std::max(ft.python_handler_count, pending_runs);
      }
      ft.is_navigating = ft.is_navigating || inst_.is_navigating;

      if (record.has_cross_engine_gpu) {
        ft.has_cross_engine_gpu = true;
        ft.total_viewport_gpu_ms = record.gpu_total_viewport_ms;
        ft.eevee_gpu_ms = (record.gpu_eevee_ms > 0.0) ? record.gpu_eevee_ms : record.total_gpu_ms;
        ft.overlay_gpu_ms = record.gpu_overlay_ms;
        ft.compositor_gpu_ms = record.gpu_compositor_ms;
        ft.gpencil_gpu_ms = record.gpu_gpencil_ms;
      }
      else if (record.has_gpu_timings) {
        ft.total_viewport_gpu_ms = record.total_gpu_ms;
        ft.eevee_gpu_ms = record.total_gpu_ms;
      }

      int pending_comp = 0;
      double comp_wall_ms = 0.0;
      gpu::compile_telemetry::active_compile_summary(pending_comp, comp_wall_ms);

      const double cpu_total_ms = ft.input_ops_ms + ft.depsgraph_eval_ms + ft.python_handlers_ms +
                                  record.draw_sync_ms + ft.other_ui_cpu_ms;
      if (pending_comp > 0) {
        ft.bottleneck = "Compiling";
      }
      else if (ft.total_viewport_gpu_ms > std::max(cpu_total_ms, 16.7)) {
        ft.bottleneck = "GPU Bound";
      }
      else if (ft.python_handlers_ms >= 5.0 && ft.python_handlers_ms >= ft.depsgraph_eval_ms) {
        ft.bottleneck = "Addon Bound";
      }
      else if (ft.depsgraph_eval_ms >= record.draw_sync_ms && ft.depsgraph_eval_ms >= 5.0) {
        ft.bottleneck = "Eval Bound";
      }
      else if (record.draw_sync_ms >= 8.0) {
        ft.bottleneck = "Sync Bound";
      }
      else if (ft.other_ui_cpu_ms >= 8.0) {
        ft.bottleneck = "UI Bound";
      }
      else {
        ft.bottleneck = "Balanced";
      }
      snapshot->frame_timing = std::move(ft);
    }
  }

  snapshot->summary = summary;
  snapshot->report = report;
  snapshot->root.id = snapshot->kind + "/root";
  snapshot->root.kind = "root";
  snapshot->root.label = (record.runtime_mode == TelemetryRuntimeMode::FinalRender) ?
                            "Final Render" :
                            (record.runtime_mode == TelemetryRuntimeMode::Bake ? "Bake" :
                                                                                 "Viewport");
  snapshot->root.current_ms = record.total_cpu_ms;
  snapshot->root.average_ms = record.average_total_cpu_ms;
  snapshot->root.self_ms = record.total_cpu_ms;
  snapshot->root.calls = 1;
  snapshot->root.active = true;

  if (!record.scope_nodes.is_empty()) {
    snapshot->root.gpu_ms = record.scope_nodes[0].gpu_ms;
    snapshot->root.gpu_calls = record.scope_nodes[0].gpu_calls;
    double child_ms = 0.0;
    for (const int child_index : record.scope_nodes[0].children) {
      bke::SceneEeveePerformanceNode child = snapshot_scope_node(
          record, child_index, snapshot->root.id);
      child_ms += child.current_ms;
      snapshot->root.children.push_back(std::move(child));
    }
    snapshot->root.self_ms = std::max(0.0, record.total_cpu_ms - child_ms);
  }
  else {
    for (int stage_index = 0; stage_index < stage_count; stage_index++) {
      const TelemetryStageSample &stage = record.stages[stage_index];
      if (stage.call_count == 0) {
        continue;
      }
      bke::SceneEeveePerformanceNode child;
      child.id = snapshot->root.id + "/stage-" + std::to_string(stage_index);
      child.kind = "stage";
      child.label = stage_label(TelemetryStageId(stage_index));
      child.current_ms = stage.cpu_ms;
      child.average_ms = averages[stage_index];
      child.self_ms = stage.cpu_ms;
      child.calls = stage.call_count;
      child.active = true;
      snapshot->root.children.push_back(std::move(child));
    }
  }
  return snapshot;
}

void TelemetryModule::publish_viewport_snapshot(const TelemetryFrameRecord &record,
                                                const std::string &summary,
                                                const std::string &report)
{
  const uint64_t sequence = record.capture_seq;
  const auto latest = build_snapshot(record, "viewport_latest", summary, report, sequence);
  Scene *scene_publish = DEG_get_original(inst_.scene);
  if (scene_publish == nullptr) {
    scene_publish = inst_.scene;
  }
  bke::SceneEeveePerformanceRuntime *runtime = scene_eevee_performance_runtime(scene_publish);
  if (runtime == nullptr) {
    return;
  }

  bke::SceneEeveePerformanceViewportSource source;
  source.source_id = record.source_id;
  source.label = latest->source_label;
  source.lifetime = source_state_->lifetime;
  source.closed = source_state_->closed;
  source.latest = latest;
  runtime->viewport_source_publish(std::move(source), summary, report);
  if (latest->frame_timing.is_navigating) {
    runtime->nav_snapshot_publish(latest);
  }
  source_state_->last_published_viewport_summary = summary;
  source_state_->last_published_viewport_report = report;
}

void TelemetryModule::publish_render_snapshot(const TelemetryFrameRecord &record,
                                              const std::string &report)
{
  const auto snapshot = build_snapshot(record, "final_render", "", report, record.capture_seq);
  Scene *scene_publish = DEG_get_original(inst_.scene);
  if (scene_publish == nullptr) {
    scene_publish = inst_.scene;
  }
  if (bke::SceneEeveePerformanceRuntime *runtime =
          scene_eevee_performance_runtime(scene_publish))
  {
    runtime->final_render_publish(snapshot, report);
  }
}

const char *TelemetryModule::stage_label(const TelemetryStageId stage)
{
  return (stage == TelemetryStageId::Count) ? "Unknown" : stage_info(stage).label;
}

const char *TelemetryModule::shadow_context_label(const TelemetryShadowContext context)
{
  switch (context) {
    case TelemetryShadowContext::MainView:
      return "MainView";
    case TelemetryShadowContext::PlanarProbe:
      return "PlanarProbe";
    case TelemetryShadowContext::CaptureProbe:
      return "CaptureProbe";
    case TelemetryShadowContext::Bake:
      return "Bake";
    case TelemetryShadowContext::Other:
      return "Other";
    case TelemetryShadowContext::Count:
      break;
  }
  return "Unknown";
}

const char *TelemetryModule::pass_readback_type_label(const TelemetryPassReadbackType type)
{
  switch (type) {
    case TelemetryPassReadbackType::RenderPass:
      return "RenderPass";
    case TelemetryPassReadbackType::AOV:
      return "AOV";
    case TelemetryPassReadbackType::NativePostFX:
      return "NativePostFX";
    case TelemetryPassReadbackType::Count:
      break;
  }
  return "Unknown";
}

const TelemetryStageInfo &TelemetryModule::stage_info(const TelemetryStageId stage)
{
  return telemetry_stage_info[(stage == TelemetryStageId::Count) ? 0 : int(stage)];
}

Span<const TelemetryStageInfo> TelemetryModule::stage_infos()
{
  return Span<const TelemetryStageInfo>(telemetry_stage_info.data(), telemetry_stage_info.size());
}

std::string TelemetryModule::viewport_summary_line() const
{
  const TelemetryFrameRecord *record = last_viewport_record();
  if (record == nullptr) {
    return "";
  }

  bke::ViewportFrameTiming ft;
  if (inst_.scene != nullptr) {
    Scene *scene_orig = DEG_get_original(inst_.scene);
    if (const bke::SceneEeveePerformanceRuntime *rt = scene_eevee_performance_runtime(
            scene_orig ? scene_orig : inst_.scene))
    {
      ft = rt->window_timing_get();
      double pending_eval = 0.0, pending_py = 0.0;
      int pending_runs = 0;
      rt->scene_update_peek(pending_eval, pending_py, pending_runs);
      if (pending_eval > 0.0 || pending_py > 0.0) {
        ft.depsgraph_eval_ms = std::max(ft.depsgraph_eval_ms, pending_eval);
        ft.python_handlers_ms = std::max(ft.python_handlers_ms, pending_py);
        ft.python_handler_count = std::max(ft.python_handler_count, pending_runs);
      }
    }
  }
  const bool is_nav = ft.is_navigating || inst_.is_navigating;

  const double gpu_eevee = record->has_cross_engine_gpu && record->gpu_eevee_ms > 0.0 ?
                               record->gpu_eevee_ms :
                               record->total_gpu_ms;
  const double gpu_total = record->has_cross_engine_gpu ? record->gpu_total_viewport_ms :
                                                          record->total_gpu_ms;
  const bool has_gpu = record->has_cross_engine_gpu || record->has_gpu_timings;
  const double cpu_sync = record->draw_sync_ms;
  const double cpu_total = ft.input_ops_ms + ft.depsgraph_eval_ms + ft.python_handlers_ms +
                           cpu_sync + ft.other_ui_cpu_ms;

  int pending_comp = 0;
  double comp_wall_ms = 0.0;
  gpu::compile_telemetry::active_compile_summary(pending_comp, comp_wall_ms);

  std::string bottleneck = "Balanced";
  if (pending_comp > 0) {
    bottleneck = "Compiling";
  }
  else if (has_gpu && gpu_total > std::max(cpu_total, 16.7)) {
    bottleneck = "GPU Bound";
  }
  else if (ft.python_handlers_ms >= 5.0 && ft.python_handlers_ms >= ft.depsgraph_eval_ms) {
    bottleneck = "Addon Bound";
  }
  else if (ft.depsgraph_eval_ms >= cpu_sync && ft.depsgraph_eval_ms >= 5.0) {
    bottleneck = "Eval Bound";
  }
  else if (cpu_sync >= 8.0) {
    bottleneck = "Sync Bound";
  }
  else if (ft.other_ui_cpu_ms >= 8.0) {
    bottleneck = "UI Bound";
  }

  std::string line1;
  if (pending_comp > 0) {
    line1 = fmt::format("Compiling {} shaders ({:.0f} ms)", pending_comp, comp_wall_ms);
    if (ft.avg_frame_interval_ms > 0.01) {
      line1 += fmt::format(
          " | Frame {:.1f} ms ({:.1f} FPS)", ft.avg_frame_interval_ms, ft.real_fps);
    }
  }
  else {
    const std::string frame_part =
        (ft.avg_frame_interval_ms > 0.01) ?
            fmt::format("Frame {:.1f} ms ({:.1f} FPS | P95 {:.1f})",
                        ft.avg_frame_interval_ms,
                        ft.real_fps,
                        ft.p95_frame_interval_ms) :
            (has_gpu ? fmt::format("Frame ~{:.1f} ms (GPU)", gpu_total) :
                       fmt::format("Frame ~{:.1f} ms", cpu_total));
    const std::string hand_part =
        ft.has_hand_latency ?
            fmt::format("Hand {:.0f} ms (Q{})", ft.hand_latency_ms, ft.in_flight_frames) :
            fmt::format("Hand Idle (Q{})", ft.in_flight_frames);
    const std::string sample_part = fmt::format("S {}", sample_progress_string(*record));
    line1 = is_nav ?
                fmt::format("{} | {} | [{}] [{}] [Nav]", frame_part, hand_part, bottleneck, sample_part) :
                fmt::format("{} | {} | [{}] [{}]", frame_part, hand_part, bottleneck, sample_part);
  }

  std::string gpu_part;
  if (has_gpu) {
    std::string gpu_sub = fmt::format("EEVEE {:.1f}", gpu_eevee);
    if (record->has_cross_engine_gpu && record->gpu_overlay_ms >= 0.1) {
      gpu_sub += fmt::format(" + OVL {:.1f}", record->gpu_overlay_ms);
    }
    if (record->has_cross_engine_gpu && record->gpu_compositor_ms >= 0.1) {
      gpu_sub += fmt::format(" + Comp {:.1f}", record->gpu_compositor_ms);
    }
    if (record->has_cross_engine_gpu && record->gpu_gpencil_ms >= 0.1) {
      gpu_sub += fmt::format(" + GP {:.1f}", record->gpu_gpencil_ms);
    }
    gpu_part = fmt::format("GPU {:.1f} ms ({})", gpu_total, gpu_sub);
  }
  else {
    gpu_part = (GPU_backend_get_type() == GPU_BACKEND_VULKAN) ? "GPU Pending" :
                                                                 "GPU N/A (OpenGL)";
  }

  std::string cpu_sub;
  auto append_cpu = [&](const char *label, const double ms) {
    if (ms < 0.5) {
      return;
    }
    if (!cpu_sub.empty()) {
      cpu_sub += " + ";
    }
    cpu_sub += fmt::format("{} {:.1f}", label, ms);
  };
  append_cpu("Sync", cpu_sync);
  append_cpu("Eval", ft.depsgraph_eval_ms);
  append_cpu("Addons", ft.python_handlers_ms);
  append_cpu("UI", ft.other_ui_cpu_ms);
  append_cpu("Ops", ft.input_ops_ms);

  std::string line2 = cpu_sub.empty() ?
                          fmt::format("{} | CPU {:.1f} ms", gpu_part, cpu_total) :
                          fmt::format("{} | CPU {:.1f} ms ({})", gpu_part, cpu_total, cpu_sub);
  if (ft.has_swapchain_stats) {
    const double wait_ms = ft.fence_wait_ms + ft.acquire_wait_ms;
    line2 += fmt::format(" | Wait {:.1f} ms", wait_ms);
  }

  return line1 + "\n" + line2;
}

Vector<int> TelemetryModule::sorted_stage_indices(const TelemetryFrameRecord &record) const
{
  Vector<int> indices;
  indices.reserve(stage_count);
  for (int stage_index = 0; stage_index < stage_count; stage_index++) {
    indices.append(stage_index);
  }

  if (use_time_sort()) {
    std::sort(indices.begin(), indices.end(), [&](const int a, const int b) {
      return record.stages[a].cpu_ms > record.stages[b].cpu_ms;
    });
  }
  return indices;
}

std::string TelemetryModule::format_shadow_lights_report(const TelemetryFrameRecord &record) const
{
  static constexpr int shadow_light_report_limit = 16;
  if (record.shadow_light_costs.is_empty()) {
    return "";
  }

  std::string result = "  Shadow Lights:\n";
  const int light_count = min_ii(shadow_light_report_limit, record.shadow_light_costs.size());
  for (const int index : IndexRange(light_count)) {
    const TelemetryShadowLightCost &cost = record.shadow_light_costs[index];
    result += fmt::format(
        "    - {} type={} tilemaps={} estimated_views={} sync_dirty_tilemaps={} "
        "tilemap_view_share={:.1f}% level={}\n",
        cost.name,
        cost.type,
        cost.tilemaps,
        cost.estimated_views,
        cost.sync_dirty_tilemaps,
        cost.estimated_share_percent,
        cost.level);
  }
  if (record.shadow_light_costs.size() > shadow_light_report_limit) {
    result += fmt::format("    - ... {} more shadow lights\n",
                          record.shadow_light_costs.size() - shadow_light_report_limit);
  }
  return result;
}

std::string TelemetryModule::format_shadow_contexts_report(const TelemetryFrameRecord &record) const
{
  double total_context_cpu_ms = 0.0;
  int active_contexts = 0;
  for (const TelemetryShadowContextSample &sample : record.shadow_contexts) {
    total_context_cpu_ms += sample.cpu_ms;
    active_contexts += int(sample.call_count > 0);
  }
  if (active_contexts == 0) {
    return "";
  }

  std::string result = "  Shadow Contexts:\n";
  for (int context_index = 0; context_index < shadow_context_count; context_index++) {
    const TelemetryShadowContextSample &sample = record.shadow_contexts[context_index];
    const double ms_per_call = (sample.call_count > 0) ?
                                   sample.cpu_ms / double(sample.call_count) :
                                   0.0;
    const double ms_per_loop = (sample.loop_count > 0) ? sample.cpu_ms / double(sample.loop_count) :
                                                        0.0;
    const double share_percent = (total_context_cpu_ms > 0.0) ?
                                     (sample.cpu_ms / total_context_cpu_ms) * 100.0 :
                                     0.0;
    result += fmt::format(
        "    - {} cpu={:.3f} ms calls={} loops={} ms/call={:.3f} ms/loop={:.3f} share={:.1f}%\n",
        shadow_context_label(TelemetryShadowContext(context_index)),
        sample.cpu_ms,
        sample.call_count,
        sample.loop_count,
        ms_per_call,
        ms_per_loop,
        share_percent);
  }
  return result;
}

std::string TelemetryModule::format_shader_waits_report(const TelemetryFrameRecord &record) const
{
  const TelemetryShaderWaitSample &sample = record.shader_waits;
  if (sample.wait_count == 0) {
    return "";
  }

  const double frame_share = (record.total_cpu_ms > 0.0) ?
                                 (sample.cpu_ms / record.total_cpu_ms) * 100.0 :
                                 0.0;
  return fmt::format(
      "  Shader Waits:\n"
      "    - waits={} cpu={:.3f} ms frame_share={:.1f}% queued_shaders={} queued_textures={}\n",
      sample.wait_count,
      sample.cpu_ms,
      frame_share,
      sample.queued_shader_count,
      sample.queued_texture_count);
}

std::string TelemetryModule::format_pass_readbacks_report(const TelemetryFrameRecord &record) const
{
  int64_t total_passes = 0;
  int64_t total_pixels = 0;
  int64_t total_output_values = 0;
  double total_cpu_ms = 0.0;
  for (const TelemetryPassReadbackSample &sample : record.pass_readbacks) {
    total_passes += sample.pass_count;
    total_pixels += sample.pixel_count;
    total_output_values += sample.output_value_count;
    total_cpu_ms += sample.cpu_ms;
  }
  if (total_passes == 0) {
    return "";
  }

  std::string result = "  Pass Readback:\n";
  const double total_data_mb = double(total_output_values) * double(sizeof(float)) / 1000000.0;
  result += fmt::format(
      "    - Total passes={} pixels={:.3f}M values={:.3f}M data={:.3f}MB cpu={:.3f} ms\n",
      total_passes,
      double(total_pixels) / 1000000.0,
      double(total_output_values) / 1000000.0,
      total_data_mb,
      total_cpu_ms);
  for (int type_index = 0; type_index < pass_readback_type_count; type_index++) {
    const TelemetryPassReadbackSample &sample = record.pass_readbacks[type_index];
    if (sample.pass_count == 0) {
      continue;
    }
    const double share_percent = (total_cpu_ms > 0.0) ? (sample.cpu_ms / total_cpu_ms) * 100.0 :
                                                        0.0;
    const double pixels_m = double(sample.pixel_count) / 1000000.0;
    const double values_m = double(sample.output_value_count) / 1000000.0;
    const double data_mb = double(sample.output_value_count) * double(sizeof(float)) / 1000000.0;
    std::string names = sample.names;
    if (!names.empty() && sample.pass_count > pass_readback_name_limit) {
      names += fmt::format(", ... {} more", sample.pass_count - pass_readback_name_limit);
    }
    result += fmt::format(
        "    - {} passes={} cpu={:.3f} ms readback_share={:.1f}% pixels={:.3f}M values={:.3f}M data={:.3f}MB names=[{}]\n",
        pass_readback_type_label(TelemetryPassReadbackType(type_index)),
        sample.pass_count,
        sample.cpu_ms,
        share_percent,
        pixels_m,
        values_m,
        data_mb,
        names);
  }
  return result;
}

std::string TelemetryModule::format_material_sync_report(const TelemetryFrameRecord &record) const
{
  const TelemetryMaterialSyncSample &total = record.material_sync;
  const int64_t total_requests = total.request_count;
  if (total_requests == 0) {
    return "";
  }
  Vector<TelemetryMaterialHotspot> hotspots = record.material_hotspots;
  std::sort(hotspots.begin(),
            hotspots.end(),
            [](const TelemetryMaterialHotspot &a, const TelemetryMaterialHotspot &b) {
              const int64_t a_penalty = a.failed_count * 1000000 + a.fallback_count * 10000 +
                                        a.shader_queued_count * 100 + a.optimize_queued_count * 10;
              const int64_t b_penalty = b.failed_count * 1000000 + b.fallback_count * 10000 +
                                        b.shader_queued_count * 100 + b.optimize_queued_count * 10;
              if (a_penalty != b_penalty) {
                return a_penalty > b_penalty;
              }
              return a.request_count > b.request_count;
            });

  std::string result = "  Material Sync:\n";
  result += record.sync_details;
  const auto &prep = record.material_preparation;
  static constexpr const char *stage_names[] = {"LookupWait",
                                                "AnimationState",
                                                "Inline",
                                                "Preprocess",
                                                "Execute",
                                                "NPR",
                                                "Textures",
                                                "Codegen",
                                                "CompileWait",
                                                "Cleanup",
                                                "GLSLParse"};
  static_assert(ARRAY_SIZE(stage_names) == int(GPUMaterialProfileStage::Count));
  result += "  Material Preparation CPU (inclusive subscopes):\n";
  for (int i = 0; i < int(GPUMaterialProfileStage::Count); i++) {
    result += fmt::format("    - {} {:.3f} ms\n", stage_names[i], prep.seconds[i] * 1000.0);
  }
  const auto count = [&](GPUMaterialProfileCounter key) { return prep.counts[int(key)]; };
  result += fmt::format(
      "    - material_hits={} builds={} pass_hits={} pass_misses={} glsl_hits={} glsl_misses={} "
      "source_bytes={} tokens={} cache_bytes={} uniform_updates={} surface_reuses={}\n",
      count(GPUMaterialProfileCounter::MaterialHits),
      count(GPUMaterialProfileCounter::MaterialBuilds),
      count(GPUMaterialProfileCounter::PassHits),
      count(GPUMaterialProfileCounter::PassMisses),
      count(GPUMaterialProfileCounter::GLSLCacheHits),
      count(GPUMaterialProfileCounter::GLSLCacheMisses),
      count(GPUMaterialProfileCounter::GLSLSourceBytes),
      count(GPUMaterialProfileCounter::GLSLTokens),
      count(GPUMaterialProfileCounter::GLSLCacheBytes),
      count(GPUMaterialProfileCounter::UniformUpdates),
      count(GPUMaterialProfileCounter::SurfaceReuses));
  result += fmt::format(
      "    - Total requests={} shader_queued={} optimize_queued={} fallbacks={} failed={}\n",
      total_requests,
      total.shader_queued_count,
      total.optimize_queued_count,
      total.fallback_count,
      total.failed_count);

  if (!hotspots.is_empty()) {
    const int hotspot_count = min_ii(material_hotspot_report_limit, hotspots.size());
    for (const int index : IndexRange(hotspot_count)) {
      const TelemetryMaterialHotspot &hotspot = hotspots[index];
      const double share_percent = (total_requests > 0) ?
                                       (double(hotspot.request_count) / double(total_requests)) *
                                           100.0 :
                                       0.0;
      result += fmt::format(
          "    - Material {} requests={} request_share={:.1f}% shader_queued={} optimize_queued={} fallbacks={} failed={}\n",
          hotspot.name,
          hotspot.request_count,
          share_percent,
          hotspot.shader_queued_count,
          hotspot.optimize_queued_count,
          hotspot.fallback_count,
          hotspot.failed_count);
    }
    if (hotspots.size() > material_hotspot_report_limit) {
      result += fmt::format("    - ... {} more materials\n",
                            hotspots.size() - material_hotspot_report_limit);
    }
  }
  if (record.material_hotspot_untracked_count > 0) {
    result += fmt::format("    - ... {} additional flagged requests not named (tracking limit {})\n",
                          record.material_hotspot_untracked_count,
                          material_hotspot_tracking_limit);
  }

  return result;
}

std::string TelemetryModule::format_probe_costs_report(const TelemetryFrameRecord &record) const
{
  if (record.probe_costs.is_empty()) {
    return "";
  }

  double total_work = 0.0;
  for (const TelemetryProbeCost &cost : record.probe_costs) {
    total_work += cost.estimated_work;
  }

  std::string result = "  Probe Costs:\n";
  for (const TelemetryProbeCost &cost : record.probe_costs) {
    const double share_percent = (total_work > 0.0) ?
                                     (cost.estimated_work / total_work) * 100.0 :
                                     0.0;
    result += fmt::format(
        "    - {} type={} updated={} total={} rendered_views={} resolution={} "
        "estimated_work={:.3f}M work_share={:.1f}% level={}\n",
        cost.name,
        cost.type,
        cost.updated,
        cost.total,
        cost.rendered_views,
        cost.resolution,
        cost.estimated_work,
        share_percent,
        cost.level);
  }
  return result;
}

Vector<std::string> TelemetryModule::viewport_overlay_lines(const bool include_stage_list) const
{
  if (viewport_publish_paused()) {
    const std::string &text = include_stage_list ?
                                  source_state_->last_published_viewport_report :
                                  source_state_->last_published_viewport_summary;
    return split_overlay_text(text);
  }

  const TelemetryFrameRecord *record = last_viewport_record();
  if (record == nullptr) {
    return {};
  }

  Vector<std::string> lines = split_overlay_text(viewport_summary_line());
  if (!include_stage_list) {
    return lines;
  }

  struct TopEntry {
    std::string label;
    const char *domain;
    double ms;
  };
  Vector<TopEntry> entries;

  /* Add top leaf GPU scopes from EEVEE (no CPU column). */
  for (const TelemetryScopeNode &node : record->scope_nodes) {
    if (node.gpu_calls <= 0 || node.stage == TelemetryStageId::Count || node.gpu_ms < 0.5) {
      continue;
    }
    if (node.children.is_empty()) {
      entries.append({stage_label(node.stage), "GPU", node.gpu_ms});
    }
  }
  if (record->has_cross_engine_gpu) {
    if (record->gpu_overlay_ms >= 0.5) {
      entries.append({"Overlay", "GPU", record->gpu_overlay_ms});
    }
    if (record->gpu_compositor_ms >= 0.5) {
      entries.append({"Compositor", "GPU", record->gpu_compositor_ms});
    }
    if (record->gpu_gpencil_ms >= 0.5) {
      entries.append({"Grease Pencil", "GPU", record->gpu_gpencil_ms});
    }
  }
  if (record->draw_sync_ms >= 0.5) {
    entries.append({"Draw Sync", "CPU", record->draw_sync_ms});
  }
  if (inst_.scene != nullptr) {
    Scene *scene_orig = DEG_get_original(inst_.scene);
    if (const bke::SceneEeveePerformanceRuntime *rt = scene_eevee_performance_runtime(
            scene_orig ? scene_orig : inst_.scene))
    {
      const bke::ViewportFrameTiming ft = rt->window_timing_get();
      double pending_eval = 0.0, pending_py = 0.0;
      int pending_runs = 0;
      rt->scene_update_peek(pending_eval, pending_py, pending_runs);
      const double eval_ms = std::max(ft.depsgraph_eval_ms, pending_eval);
      const double py_ms = std::max(ft.python_handlers_ms, pending_py);
      if (eval_ms >= 0.5) {
        entries.append({"Depsgraph Eval", "CPU", eval_ms});
      }
      if (py_ms >= 0.5) {
        entries.append({"Python Handlers", "CPU", py_ms});
      }
      if (ft.other_ui_cpu_ms >= 0.5) {
        entries.append({"Other UI", "CPU", ft.other_ui_cpu_ms});
      }
      const double wait_ms = ft.fence_wait_ms + ft.acquire_wait_ms;
      if (ft.has_swapchain_stats && wait_ms >= 0.5) {
        entries.append({"Fence/Acquire Wait", "WAIT", wait_ms});
      }
    }
  }

  std::sort(entries.begin(), entries.end(), [](const TopEntry &a, const TopEntry &b) {
    return a.ms > b.ms;
  });

  const int max_show = std::min(5, int(entries.size()));
  for (int i = 0; i < max_show; i++) {
    const TopEntry &e = entries[i];
    lines.append(fmt::format("{}. {:<22} {:>6.1f} ms ({})", i + 1, e.label, e.ms, e.domain));
  }
  return lines;
}

std::string TelemetryModule::viewport_report() const
{
  const TelemetryFrameRecord *record = last_viewport_record();
  if (record == nullptr) {
    return "";
  }

  const auto averages = averaged_stage_values(record->runtime_mode);
  std::string result = fmt::format(
      "Viewport Draw CPU: {:.3f} ms\n"
      "Average Draw CPU: {:.3f} ms\n"
      "Profiler Accounting CPU: {:.3f} ms (excluded from Draw CPU; report formatting and snapshot publication not included)\n"
      "Timing Domain: CPU wall time\n"
      "Timing Scope: Shared 3D draw cycle (Draw Sync + Draw/Submission; excludes depsgraph evaluation, viewport unbind, and post-draw UI overlay)\n"
      "Accounting: Inclusive scopes (parent rows include child time; do not sum nested rows)\n"
      "Last Evaluation: {}\n"
      "Depsgraph Eval Serial: {}\n"
      "Frame: {}\n"
      "Source ID: {}\n"
      "Capture Sequence: {}\n"
      "Path Tracing: {}\n"
      "Sample Progress: {}\n"
      "Sampling: {}\n"
      "{}"
      "Features: AO={} DOF={} MB={} Volume={} Raytrace={} Filters={} RenderTextures={} Lights={} Probes={} NPR Mats={} Raycast Mats={} GLSL Mats={}\n",
      record->total_cpu_ms,
      record->average_total_cpu_ms,
      record->profiler_accounting_ms,
      record->has_last_evaluation ? fmt::format("{:.3f} ms (not included in Draw CPU)",
                                                record->last_evaluation_ms) :
                                    std::string("n/a"),
      record->depsgraph_eval_serial,
      record->frame,
      record->source_id,
      record->capture_seq,
      record->features.path_tracing_compiling ? "Compiling" :
      record->features.path_tracing           ? "Active" :
                                                "Off",
      sample_progress_string(*record),
      sample_status_string(*record),
      record->instance_cache_report,
      record->features.has_ao ? "On" : "Off",
      record->features.has_dof ? "On" : "Off",
      record->features.has_motion_blur ? "On" : "Off",
      record->features.has_volume ? "On" : "Off",
      record->features.has_raytracing ? "On" : "Off",
      record->features.filter_material_count,
      record->features.render_texture_count,
      record->features.light_count,
      record->features.probe_count,
      record->features.npr_material_count,
      record->features.raycast_material_count,
      record->features.glsl_function_material_count);

  if (record->features.has_volume && inst_.volume.enabled()) {
    const auto &volumes = inst_.uniform_data.data.volumes;
    const int2 extent = inst_.film.render_extent_get();
    result += fmt::format(
        "Volume Grid: render={}x{} light={}x{}x{} medium={}x{}x{} shadows={} navigating={} "
        "history={:.4f} playback={} transforming={}\n",
        extent.x,
        extent.y,
        volumes.lighting_size.x,
        volumes.lighting_size.y,
        volumes.lighting_size.z,
        volumes.tex_size.x,
        volumes.tex_size.y,
        volumes.tex_size.z,
        int(volumes.shadow_steps),
        int(inst_.is_navigating),
        volumes.history_opacity,
        int(inst_.is_playback),
        int(inst_.is_transforming));
  }

  for (const int stage_index : sorted_stage_indices(*record)) {
    const TelemetryStageSample &stage = record->stages[stage_index];
    const double avg_ms = averages[stage_index];
    if (stage.call_count == 0 && avg_ms == 0.0) {
      continue;
    }
    const double ms_per_call = (stage.call_count > 0) ? stage.cpu_ms / double(stage.call_count) :
                                                        0.0;
    result += fmt::format(
        "  - {:<26} {:>8.3f} ms | avg {:>8.3f} | calls {} | {:.3f} ms/call\n",
                          stage_label(TelemetryStageId(stage_index)),
                          stage.cpu_ms,
                          avg_ms,
        stage.call_count,
        ms_per_call);
  }
  for (const TelemetryScopeNode &node : record->scope_nodes) {
    if (node.gpu_calls > 0 && node.stage != TelemetryStageId::Count) {
      result += fmt::format("  GPU {} {:.6f} ms\n", stage_label(node.stage), node.gpu_ms);
    }
  }
  result += format_material_sync_report(*record);
  result += format_shader_waits_report(*record);
  result += format_pass_readbacks_report(*record);
  result += format_shadow_contexts_report(*record);
  result += format_shadow_lights_report(*record);
  result += format_probe_costs_report(*record);
  return result;
}

std::string TelemetryModule::render_report() const
{
  const TelemetryFrameRecord *record = last_record(TelemetryRuntimeMode::FinalRender);
  if (record == nullptr) {
    return "";
  }

  std::string result = fmt::format(
      "EEVEE Performance Summary\n"
      "Timing Domain: CPU wall time\n"
      "Timing Scope: EEVEE render samples + sync/submission/readback (excludes Instance init and shader setup)\n"
      "Accounting: Inclusive scopes (parent rows include child time; do not sum nested rows)\n"
      "  Render Run: {}\n"
      "  View Layer: {}\n"
      "  Render View: {}\n"
      "  Frame: {}\n"
      "  Sample Progress: {}\n"
      "  Sampling: {}\n"
      "  Sample Count: {}\n"
      "  Total CPU: {:.3f} ms\n"
      "  Features: AO={} DOF={} MB={} Volume={} Raytrace={} Filters={} RenderTextures={} Lights={} Probes={} NPR Mats={} Raycast Mats={} GLSL Mats={}\n",
      record->render_run_id,
      record->view_layer_name.empty() ? "<None>" : record->view_layer_name,
      record->render_view_name.empty() ? "<default>" : record->render_view_name,
      record->frame,
      sample_progress_string(*record),
      sample_status_string(*record),
      record->sample_count,
      record->total_cpu_ms,
      record->features.has_ao ? "On" : "Off",
      record->features.has_dof ? "On" : "Off",
      record->features.has_motion_blur ? "On" : "Off",
      record->features.has_volume ? "On" : "Off",
      record->features.has_raytracing ? "On" : "Off",
      record->features.filter_material_count,
      record->features.render_texture_count,
      record->features.light_count,
      record->features.probe_count,
      record->features.npr_material_count,
      record->features.raycast_material_count,
      record->features.glsl_function_material_count);

  result += record->instance_cache_report;
  for (const int stage_index : sorted_stage_indices(*record)) {
    const TelemetryStageSample &stage = record->stages[stage_index];
    const double value = stage.cpu_ms;
    const double ms_per_call = (stage.call_count > 0) ? value / double(stage.call_count) : 0.0;
    const double ms_per_sample = (record->sample_index > 0) ?
                                     value / double(record->sample_index) :
                                     0.0;
    result += fmt::format(
        "  - {:<26} {:>8.3f} ms ({} call{}, {:.3f} ms/call, {:.3f} ms/sample)\n",
        stage_label(TelemetryStageId(stage_index)),
        value,
        stage.call_count,
        stage.call_count == 1 ? "" : "s",
        ms_per_call,
        ms_per_sample);
  }
  if (record->has_gpu_timings) {
    result += fmt::format("  Total GPU: {:.3f} ms ({})\n",
                          record->total_gpu_ms,
                          record->gpu_timings_strict ? "Strict Barriers" : "Async");
    for (const TelemetryScopeNode &node : record->scope_nodes) {
      if (node.gpu_calls > 0 && node.stage != TelemetryStageId::Count) {
        result += fmt::format("  GPU {:<26} {:>8.3f} ms (calls {})\n",
                              node.subject.empty() ?
                                  std::string(stage_label(node.stage)) :
                                  fmt::format("{}: {}", stage_label(node.stage), node.subject),
                              node.gpu_ms,
                              node.gpu_calls);
      }
    }
  }
  result += format_material_sync_report(*record);
  result += format_shader_waits_report(*record);
  result += format_pass_readbacks_report(*record);
  result += format_shadow_contexts_report(*record);
  result += format_shadow_lights_report(*record);
  result += format_probe_costs_report(*record);
  return result;
}

ScopedTelemetrySample::ScopedTelemetrySample(TelemetryModule &telemetry, const TelemetryStageId stage,
                                           const char *subject)
    : telemetry_(telemetry.enabled() && telemetry.frame_active() ? &telemetry : nullptr),
      stage_(stage)
{
  if (telemetry_ != nullptr) {
    scope_node_index_ = telemetry_->scope_begin(stage_, subject);
    gpu_begin_ = telemetry_->gpu_begin(stage_);
    start_time_ = BLI_time_now_seconds();
  }
}

ScopedTelemetrySample::~ScopedTelemetrySample()
{
  if (telemetry_ != nullptr) {
    const double elapsed_seconds = BLI_time_now_seconds() - start_time_;
    if (gpu_begin_ >= 0) {
      telemetry_->gpu_end(scope_node_index_, gpu_begin_);
    }
    telemetry_->stage_add(stage_, elapsed_seconds);
    telemetry_->scope_end(scope_node_index_, elapsed_seconds);
  }
}

}  // namespace blender::eevee
