/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Minimal NVIDIA NRD integration for the Vulkan backend.
 */

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "BLI_assert.hh"

#include "GPU_context.hh"
#include "GPU_nrd.hh"

#include "gpu_backend.hh"

#include "render_graph/nodes/vk_nrd_denoise_node.hh"
#include "vk_backend.hh"
#include "vk_common.hh"
#include "vk_context.hh"
#include "vk_device.hh"
#include "vk_texture.hh"

#ifndef WITH_EEVEE_PT_NRD
namespace blender::gpu {
bool nrd_denoise(const NrdDenoiseInput &)
{
  return false;
}
void nrd_destroy_viewport(const void *) {}
void nrd_shutdown() {}
}  // namespace blender::gpu
#else

#include <NRI.h>
#include <Extensions/NRIHelper.h>
#include <Extensions/NRIRayTracing.h>
#include <Extensions/NRIWrapperVK.h>
#include <NRD.h>
#include "NRDIntegration.hpp"

namespace blender::gpu {

namespace {

struct NrdState {
  const void *key = nullptr;
  nrd::Integration integration;
  nrd::Identifier denoiser_id;
  nrd::Identifier shadow_denoiser_id;
  nrd::SigmaSettings sigma_settings;
  bool initialized = false;
  int width = 0;
  int height = 0;
  uint32_t frame_index = 0;
  uint64_t last_used_seq = 0;
  float prev_view_to_clip[16] = {};
  float prev_world_to_view[16] = {};
  bool has_prev = false;
  bool force_reset = false;
  bool is_still_render = false;
  bool is_animation = false;
  bool is_navigating = false;
};

/* 按视口（output 纹理）缓存独立的 NRD 实例，避免多视口切换每帧触发 GPU_finish() + 重建。
 * 故意堆分配以绕过退出时静态对象析构与 VKDevice 销毁顺序冲突。 */
static std::vector<NrdState *> *g_nrd_states_heap = new std::vector<NrdState *>();
static uint64_t g_nrd_use_seq = 0;
static constexpr size_t kMaxNrdViewports = 4;

static nrd::Resource nrd_resource(Texture *texture, bool read_only)
{
  VKTexture *vk_texture = static_cast<VKTexture *>(texture);
  nrd::Resource resource = {};
  resource.vk.image = (VKNonDispatchableHandle)vk_texture->vk_image_handle();
  resource.vk.format = (VKEnum)to_vk_format(vk_texture->device_format_get());
  resource.state.access = read_only ? nri::AccessBits::SHADER_RESOURCE :
                                      nri::AccessBits::SHADER_RESOURCE_STORAGE;
  resource.state.layout = nri::Layout::GENERAL;
  resource.state.stages = nri::StageBits::COMPUTE_SHADER;
  return resource;
}

static nrd::RelaxSettings make_relax_settings(
    bool is_animation, bool is_navigating, int width, int height)
{
  nrd::RelaxSettings settings = {};
  const bool nav_viewport = !is_animation && is_navigating;
  settings.diffuseMaxAccumulatedFrameNum = is_animation ? 64 : (nav_viewport ? 12 : 30);
  settings.specularMaxAccumulatedFrameNum = is_animation ? 64 : (nav_viewport ? 12 : 30);
  settings.diffuseMaxFastAccumulatedFrameNum = is_animation ? 8 : (nav_viewport ? 3 : 6);
  settings.specularMaxFastAccumulatedFrameNum = is_animation ? 8 : (nav_viewport ? 3 : 6);
  /* In offline multi-sample renders, do not bake wide HistoryFix frames into Film.
   * During interactive navigation, keep HistoryFix below maxFastAccumulatedFrameNum (3). */
  settings.historyFixFrameNum = is_animation ? 0 : (nav_viewport ? 2 : 3);
  const float radius_scale = std::clamp(
      float(std::min(width, height)) / 1080.0f, 0.25f, 1.0f);
  settings.historyFixBasePixelStride = 2u * std::max(1u, uint32_t(7.0f * radius_scale + 0.5f));
  settings.historyFixAlternatePixelStride = settings.historyFixBasePixelStride;
  /* Both diffuse and specular lobes are traced every frame without checkerboarding.
   * Keep offline multi-sample RELAX crisp (0 diffuse pre-pass, tight specular edge stopping) while
   * using wider pre-pass and curved-surface specular slack in 1-spp interactive viewports. */
  settings.diffusePrepassBlurRadius = is_animation ? 0.0f : (12.0f * radius_scale);
  settings.specularPrepassBlurRadius = (is_animation ? 16.0f : 35.0f) * radius_scale;
  settings.minHitDistanceWeight = 0.05f;
  settings.spatialVarianceEstimationHistoryThreshold = nav_viewport ? 2 : 3;
  settings.diffusePhiLuminance = is_animation ? 2.0f : 2.5f;
  settings.specularPhiLuminance = is_animation ? 2.0f : 3.0f;
  settings.specularMinLuminanceWeight = is_animation ? 0.04f : 0.08f;
  settings.lobeAngleFraction = is_animation ? 0.35f : 0.5f;
  settings.specularLobeAngleSlack = is_animation ? 0.15f : 1.5f;
  settings.specularVarianceBoost = is_animation ? 0.0f : 0.5f;
  settings.roughnessFraction = 0.15f;
  settings.atrousIterationNum = 5;
  settings.depthThreshold = 0.003f;
  settings.minMaterialForDiffuse = 0.0f;
  settings.minMaterialForSpecular = 0.0f;
  /* RELAX's RCRS anti-firefly clamps sparse valid GI hits in indoor/small-light scenes,
   * dropping 20-30% of energy (ventana, corridor, gallery, luces). Match NRD's default (false). */
  settings.enableAntiFirefly = false;
  settings.enableRoughnessEdgeStopping = true;
  settings.fastHistoryClampingSigmaScale = is_animation ? 2.0f : (nav_viewport ? 1.35f : 2.5f);
  settings.antilagSettings.accelerationAmount = is_animation ? 0.2f : (nav_viewport ? 0.75f : 0.3f);
  settings.antilagSettings.resetAmount = is_animation ? 0.3f : (nav_viewport ? 0.85f : 0.5f);
  /* Tighten anti-lag thresholds during camera navigation to kill thin-volume/shadow ghosting,
   * while keeping relaxed static/offline thresholds so sparse indoor GI accumulates cleanly. */
  settings.antilagSettings.spatialSigmaScale = nav_viewport ? 3.0f : 4.5f;
  settings.antilagSettings.temporalSigmaScale = nav_viewport ? 0.45f : 0.75f;
  return settings;
}

static bool nrd_init_state(NrdState &state, VKDevice &device, int width, int height)
{
  if (state.initialized && state.width == width && state.height == height) {
    return true;
  }

  if (state.initialized) {
    /* 确保 submission_thread_ 和 GPU 上的在途 NRD 节点全部完成后再销毁资源。 */
    GPU_finish();
    state.integration.Destroy();
    state.initialized = false;
  }

  state.denoiser_id = nrd::Identifier(nrd::Denoiser::RELAX_DIFFUSE_SPECULAR);
  state.shadow_denoiser_id = nrd::Identifier(nrd::Denoiser::SIGMA_SHADOW);

  nrd::DenoiserDesc denoiser_descs[2] = {};
  denoiser_descs[0].identifier = state.denoiser_id;
  denoiser_descs[0].denoiser = nrd::Denoiser::RELAX_DIFFUSE_SPECULAR;
  denoiser_descs[1].identifier = state.shadow_denoiser_id;
  denoiser_descs[1].denoiser = nrd::Denoiser::SIGMA_SHADOW;

  nrd::InstanceCreationDesc instance_desc = {};
  instance_desc.denoisers = denoiser_descs;
  instance_desc.denoisersNum = 2;

  nrd::IntegrationCreationDesc integration_desc = {};
  std::strncpy(integration_desc.name, "EEVEE", sizeof(integration_desc.name) - 1);
  integration_desc.resourceWidth = uint16_t(width);
  integration_desc.resourceHeight = uint16_t(height);
  /* 匹配 Blender 的 WorkInFlight(3)，防止常量/描述符环形缓冲跨帧踩踏。 */
  integration_desc.queuedFrameNum = 4;
  integration_desc.autoWaitForIdle = false;
  integration_desc.promoteFloat16to32 = false;
  integration_desc.demoteFloat32to16 = false;

  nri::QueueFamilyVKDesc queue_family = {};
  queue_family.familyIndex = device.queue_family_get();
  queue_family.queueType = nri::QueueType::GRAPHICS;
  queue_family.queueNum = 1;

  nri::DeviceCreationVKDesc device_desc = {};
  device_desc.vkInstance = (VKHandle)device.instance_get();
  device_desc.vkPhysicalDevice = (VKHandle)device.physical_device_get();
  device_desc.vkDevice = (VKHandle)device.vk_handle();
  device_desc.minorVersion = 3;
  device_desc.queueFamilies = &queue_family;
  device_desc.queueFamilyNum = 1;
  device_desc.enableNRIValidation = false;

  if (state.integration.RecreateVK(integration_desc, instance_desc, device_desc) !=
      nrd::Result::SUCCESS)
  {
    return false;
  }

  nrd::RelaxSettings settings = make_relax_settings(
      state.is_animation, state.is_navigating, width, height);
  state.integration.SetDenoiserSettings(state.denoiser_id, &settings);

  state.sigma_settings = nrd::SigmaSettings{};
  state.sigma_settings.planeDistanceSensitivity = 0.02f;
  state.sigma_settings.maxStabilizedFrameNum = 5;
  state.integration.SetDenoiserSettings(state.shadow_denoiser_id, &state.sigma_settings);

  state.width = width;
  state.height = height;
  state.frame_index = 0;
  state.has_prev = false;
  state.force_reset = true;
  state.initialized = true;
  return true;
}

static NrdState *nrd_acquire_state(VKDevice &device, const void *key, int width, int height)
{
  auto &states = *g_nrd_states_heap;
  NrdState *found = nullptr;
  for (NrdState *s : states) {
    if (s->key == key) {
      found = s;
      break;
    }
    if (s->key == nullptr) {
      found = s;
    }
  }

  if (found == nullptr) {
    if (states.size() < kMaxNrdViewports) {
      found = new NrdState();
      states.push_back(found);
    }
    else {
      /* 淘汰最久未使用的视口槽位前先等待 GPU 空闲，保证正在执行的命令缓冲区安全。 */
      auto lru_it = std::min_element(states.begin(), states.end(), [](const NrdState *a, const NrdState *b) {
        return a->last_used_seq < b->last_used_seq;
      });
      found = *lru_it;
      if (found->initialized) {
        GPU_finish();
        found->integration.Destroy();
        found->initialized = false;
      }
      found->has_prev = false;
    }
  }

  found->key = key;
  found->last_used_seq = ++g_nrd_use_seq;
  if (!nrd_init_state(*found, device, width, height)) {
    return nullptr;
  }
  return found;
}

}  // namespace

namespace {

struct NrdFramePayload {
  NrdState *state = nullptr;
  nrd::CommonSettings common_settings = {};
  nrd::SigmaSettings sigma_settings = {};
  bool update_relax_settings = false;
  nrd::RelaxSettings relax_settings = {};
  bool shadow_enabled = false;
  bool has_validation = false;
  nrd::Resource motion = {};
  nrd::Resource normal_roughness = {};
  nrd::Resource viewz = {};
  nrd::Resource diff_in = {};
  nrd::Resource diff_out = {};
  nrd::Resource spec_in = {};
  nrd::Resource spec_out = {};
  nrd::Resource shadow_in = {};
  nrd::Resource shadow_out = {};
  nrd::Resource validation = {};
};

static void nrd_record_commands(VkCommandBuffer vk_cmd, void *user_data)
{
  const NrdFramePayload *payload = static_cast<const NrdFramePayload *>(user_data);
  NrdState &state = *payload->state;

  state.integration.NewFrame();
  if (payload->update_relax_settings) {
    state.integration.SetDenoiserSettings(state.denoiser_id, &payload->relax_settings);
  }
  if (payload->shadow_enabled) {
    state.integration.SetDenoiserSettings(state.shadow_denoiser_id, &payload->sigma_settings);
  }
  state.integration.SetCommonSettings(payload->common_settings);

  nrd::ResourceSnapshot snapshot = {};
  snapshot.restoreInitialState = true;
  snapshot.SetResource(nrd::ResourceType::IN_MV, payload->motion);
  snapshot.SetResource(nrd::ResourceType::IN_NORMAL_ROUGHNESS, payload->normal_roughness);
  snapshot.SetResource(nrd::ResourceType::IN_VIEWZ, payload->viewz);
  snapshot.SetResource(nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST, payload->diff_in);
  snapshot.SetResource(nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST, payload->diff_out);
  snapshot.SetResource(nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST, payload->spec_in);
  snapshot.SetResource(nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST, payload->spec_out);
  if (payload->shadow_enabled) {
    snapshot.SetResource(nrd::ResourceType::IN_PENUMBRA, payload->shadow_in);
    snapshot.SetResource(nrd::ResourceType::OUT_SHADOW_TRANSLUCENCY, payload->shadow_out);
  }
  if (payload->has_validation) {
    snapshot.SetResource(nrd::ResourceType::OUT_VALIDATION, payload->validation);
  }

  nri::CommandBufferVKDesc command_buffer_desc = {};
  command_buffer_desc.vkCommandBuffer = (VKHandle)(uintptr_t)vk_cmd;
  command_buffer_desc.queueType = nri::QueueType::GRAPHICS;

  if (payload->shadow_enabled) {
    const nrd::Identifier denoisers[2] = {state.denoiser_id, state.shadow_denoiser_id};
    state.integration.DenoiseVK(denoisers, 2, command_buffer_desc, snapshot);
  }
  else {
    state.integration.DenoiseVK(&state.denoiser_id, 1, command_buffer_desc, snapshot);
  }
}

static void nrd_free_payload(void *user_data)
{
  delete static_cast<NrdFramePayload *>(user_data);
}

}  // namespace

bool nrd_denoise(const NrdDenoiseInput &input)
{
  if (!input.color || !input.specular || !input.normal_roughness || !input.viewz ||
      !input.motion || !input.output || !input.output_specular || input.width <= 0 ||
      input.height <= 0)
  {
    return false;
  }
  if (input.width > 65535 || input.height > 65535) {
    return false;
  }

  GPUBackend *backend = GPUBackend::get();
  VKContext *context = VKContext::get();
  if (backend == nullptr || context == nullptr) {
    return false;
  }
  VKBackend *vk_backend = dynamic_cast<VKBackend *>(backend);
  if (vk_backend == nullptr) {
    return false;
  }
  VKDevice &device = vk_backend->device;

  /* 优先使用稳定的视口标识；仅当调用方未提供时才退回到 output 指针。 */
  const void *state_key = input.viewport_id ? input.viewport_id :
                          static_cast<const void *>(input.output);
  NrdState *state = nrd_acquire_state(device, state_key, input.width, input.height);
  if (state == nullptr) {
    printf("[NRD] Init failed!\n");
    return false;
  }

  NrdFramePayload *payload = new NrdFramePayload();
  payload->state = state;
  if (state->is_animation != input.is_animation || state->is_navigating != input.is_navigating) {
    state->is_animation = input.is_animation;
    state->is_navigating = input.is_navigating;
    payload->update_relax_settings = true;
    payload->relax_settings = make_relax_settings(
        input.is_animation, input.is_navigating, input.width, input.height);
  }
  payload->shadow_enabled = input.has_sun && input.shadow != nullptr &&
                            input.shadow_output != nullptr;
  payload->has_validation = input.validation != nullptr;

  if (payload->shadow_enabled) {
    state->sigma_settings.lightDirection[0] = input.sun_direction[0];
    state->sigma_settings.lightDirection[1] = input.sun_direction[1];
    state->sigma_settings.lightDirection[2] = input.sun_direction[2];
    payload->sigma_settings = state->sigma_settings;
  }

  nrd::CommonSettings &common_settings = payload->common_settings;
  /* Use caller-supplied frame delta when positive; otherwise fall back to a 60 Hz reference step
   * so offline renders, shader compilation, or transient stalls do not skew temporal accumulation. */
  common_settings.timeDeltaBetweenFrames =
      (input.frame_time_delta_ms > 0.0f) ? input.frame_time_delta_ms : 16.67f;
  if (input.view_to_clip) {
    std::memcpy(common_settings.viewToClipMatrix, input.view_to_clip, 16 * sizeof(float));
    std::memcpy(common_settings.viewToClipMatrixPrev,
                state->has_prev ? state->prev_view_to_clip : input.view_to_clip,
                16 * sizeof(float));
  }
  if (input.world_to_view) {
    std::memcpy(common_settings.worldToViewMatrix, input.world_to_view, 16 * sizeof(float));
    std::memcpy(common_settings.worldToViewMatrixPrev,
                state->has_prev ? state->prev_world_to_view : input.world_to_view,
                16 * sizeof(float));
  }
  if (input.view_to_clip && input.world_to_view) {
    std::memcpy(state->prev_view_to_clip, input.view_to_clip, 16 * sizeof(float));
    std::memcpy(state->prev_world_to_view, input.world_to_view, 16 * sizeof(float));
    state->has_prev = true;
  }

  state->is_still_render = input.is_still_render;
  const bool reset_history = input.reset_history || state->force_reset;
  if (reset_history && std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf("[NRD] reset_history=1 (input=%d, force=%d, key=%p, size=%dx%d)\n",
           int(input.reset_history),
           int(state->force_reset),
           state_key,
           input.width,
           input.height);
    fflush(stdout);
  }
  state->force_reset = false;

  common_settings.motionVectorScale[0] = 1.0f / float(input.width);
  common_settings.motionVectorScale[1] = 1.0f / float(input.height);
  common_settings.motionVectorScale[2] = 1.0f;
  common_settings.resourceSize[0] = uint16_t(input.width);
  common_settings.resourceSize[1] = uint16_t(input.height);
  common_settings.resourceSizePrev[0] = uint16_t(input.width);
  common_settings.resourceSizePrev[1] = uint16_t(input.height);
  common_settings.rectSize[0] = uint16_t(input.width);
  common_settings.rectSize[1] = uint16_t(input.height);
  common_settings.rectSizePrev[0] = uint16_t(input.width);
  common_settings.rectSizePrev[1] = uint16_t(input.height);
  common_settings.viewZScale = input.view_z_scale;
  common_settings.denoisingRange = input.denoising_range;
  common_settings.cameraJitter[0] = input.camera_jitter[0];
  common_settings.cameraJitter[1] = input.camera_jitter[1];
  common_settings.cameraJitterPrev[0] = input.camera_jitter_prev[0];
  common_settings.cameraJitterPrev[1] = input.camera_jitter_prev[1];
  common_settings.disocclusionThreshold = 0.01f;
  common_settings.disocclusionThresholdAlternate = 0.05f;
  if (input.strand_material_id >= 0) {
    common_settings.strandMaterialID = float(input.strand_material_id);
  }
  common_settings.frameIndex = state->frame_index++;
  common_settings.accumulationMode = reset_history ? nrd::AccumulationMode::CLEAR_AND_RESTART :
                                                      nrd::AccumulationMode::CONTINUE;
  common_settings.isMotionVectorInWorldSpace = false;
  common_settings.isHistoryConfidenceAvailable = false;
  common_settings.enableValidation = payload->has_validation;

  auto is_read_only_input = [&](const Texture *tex) {
    return tex != input.output && tex != input.output_specular &&
           (!payload->shadow_enabled || tex != input.shadow_output) &&
           (!payload->has_validation || tex != input.validation);
  };
  const bool motion_ro = is_read_only_input(input.motion);
  const bool normal_roughness_ro = is_read_only_input(input.normal_roughness);
  const bool viewz_ro = is_read_only_input(input.viewz);
  const bool color_ro = is_read_only_input(input.color);
  const bool specular_ro = is_read_only_input(input.specular);

  payload->motion = nrd_resource(input.motion, motion_ro);
  payload->normal_roughness = nrd_resource(input.normal_roughness, normal_roughness_ro);
  payload->viewz = nrd_resource(input.viewz, viewz_ro);
  payload->diff_in = nrd_resource(input.color, color_ro);
  payload->diff_out = nrd_resource(input.output, false);
  payload->spec_in = nrd_resource(input.specular, specular_ro);
  payload->spec_out = nrd_resource(input.output_specular, false);

  render_graph::VKResourceAccessInfo access_info;
  auto add_image = [&](Texture *tex, bool read_only) {
    VKTexture *vk_tex = static_cast<VKTexture *>(tex);
    access_info.images.append({
        vk_tex->vk_image_handle(),
        VkAccessFlags(read_only ? VK_ACCESS_SHADER_READ_BIT :
                                  (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT)),
        VK_IMAGE_ASPECT_COLOR_BIT,
        {},
    });
  };
  add_image(input.motion, motion_ro);
  add_image(input.normal_roughness, normal_roughness_ro);
  add_image(input.viewz, viewz_ro);
  add_image(input.color, color_ro);
  add_image(input.output, false);
  add_image(input.specular, specular_ro);
  add_image(input.output_specular, false);

  if (payload->shadow_enabled) {
    const bool shadow_ro = is_read_only_input(input.shadow);
    payload->shadow_in = nrd_resource(input.shadow, shadow_ro);
    payload->shadow_out = nrd_resource(input.shadow_output, false);
    add_image(input.shadow, shadow_ro);
    add_image(input.shadow_output, false);
  }
  if (payload->has_validation) {
    payload->validation = nrd_resource(input.validation, false);
    add_image(input.validation, false);
  }

  render_graph::VKNrdDenoiseNode::CreateInfo create_info(access_info);
  create_info.nrd_node.record_fn = nrd_record_commands;
  create_info.nrd_node.free_fn = nrd_free_payload;
  create_info.nrd_node.user_data = payload;

  context->render_graph().add_node(create_info);
  return true;
}

void nrd_destroy_viewport(const void *viewport_id)
{
  if (viewport_id == nullptr) {
    return;
  }
  auto &states = *g_nrd_states_heap;
  for (auto it = states.begin(); it != states.end(); ++it) {
    if ((*it)->key == viewport_id) {
      NrdState *state = *it;
      if (state->initialized) {
        /* 视口关闭或 F12 渲染结束前，等待 GPU 与提交线程完成该实例的在途命令。 */
        GPU_finish();
        /* Keep at most one idle integration within the existing LRU. Do not pin large
         * offline renders, or retain any views of the caller's transient images. */
        constexpr double max_idle_memory_mb = 512.0;
        if (state->is_still_render &&
            state->integration.GetTotalMemoryUsageInMb() <= max_idle_memory_mb &&
            std::none_of(states.begin(), states.end(), [](const NrdState *s) {
              return s->key == nullptr;
            }))
        {
          state->integration.DestroyCachedDescriptors();
          state->key = nullptr;
          state->has_prev = false;
          state->force_reset = true;
          state->frame_index = 0;
          return;
        }
        state->integration.Destroy();
      }
      states.erase(it);
      delete state;
      return;
    }
  }
}

void nrd_shutdown()
{
  if (g_nrd_states_heap == nullptr || g_nrd_states_heap->empty()) {
    return;
  }
  for (NrdState *state : *g_nrd_states_heap) {
    if (state->initialized) {
      state->integration.Destroy();
    }
    delete state;
  }
  g_nrd_states_heap->clear();
}

}  // namespace blender::gpu
#endif
