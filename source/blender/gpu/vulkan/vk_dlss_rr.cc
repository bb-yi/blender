/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "BLI_time.hh"

#include "GPU_context.hh"
#include "GPU_dlss_rr.hh"
#include "vk_backend.hh"
#include "vk_context.hh"
#include "vk_device.hh"
#include "vk_texture.hh"
#include "render_graph/nodes/vk_dlss_denoise_node.hh"

#ifdef WITH_EEVEE_PT_DLSS
#  include <nvsdk_ngx.h>
#  include <nvsdk_ngx_vk.h>
#  include <nvsdk_ngx_helpers_vk.h>
#  include <nvsdk_ngx_defs.h>
#  include <nvsdk_ngx_defs_dlssd.h>
#endif

namespace blender::gpu {

#ifndef WITH_EEVEE_PT_DLSS
DlssRrStatus dlss_rr_request(bool /*wait*/) { return DlssRrStatus::Unavailable; }
bool dlss_rr_denoise(const DlssRrInput &) { return false; }
bool dlss_rr_failed(const void *) { return false; }
void dlss_rr_destroy_viewport(const void *) {}
void dlss_rr_shutdown() {}
#else

namespace {
static constexpr int kNgxBlenderAppId = 100334311;

struct DlssState {
  const void *key = nullptr;
  NVSDK_NGX_Handle *handle = nullptr;
  int trace_w = 0, trace_h = 0;
  int out_w = 0, out_h = 0;
  int preset = -1;
  bool auto_exp = true;
  std::atomic<bool> failed = false;
};

static std::mutex g_dlss_states_mutex;
static std::vector<DlssState *> *g_dlss_states = new std::vector<DlssState *>();

static void ngx_init(void *data)
{
  /* The compiler worker has no current VKContext. Only use device-lifetime handles here.
   * Feature creation and evaluation stay on the command recording thread. */
  VKBackend &backend = *static_cast<VKBackend *>(data);
  VKDevice &device = backend.device;
  const wchar_t *app_data = L".";
  NVSDK_NGX_FeatureCommonInfo info = {};
  const double start = BLI_time_now_seconds();
  NVSDK_NGX_Result res = NVSDK_NGX_VULKAN_Init(
      kNgxBlenderAppId, app_data,
      device.instance_get(), device.physical_device_get(), device.vk_handle(),
      vkGetInstanceProcAddr, vkGetDeviceProcAddr, &info);
  bool ssd_available = false;
  if (NVSDK_NGX_SUCCEED(res)) {
    NVSDK_NGX_Parameter *cap = nullptr;
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&cap)) && cap != nullptr) {
      int available = 0;
      ssd_available = NVSDK_NGX_SUCCEED(
                          cap->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available,
                                   &available)) &&
                      available != 0;
      NVSDK_NGX_VULKAN_DestroyParameters(cap);
    }
    /* Only a ready device is retained by dlss_rr_shutdown(). */
    if (!ssd_available) {
      NVSDK_NGX_VULKAN_Shutdown1(device.vk_handle());
    }
  }
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf("PTDBG NGX DLSS-RR init_ms=%.2f result=0x%08x ssd_available=%d\n",
           (BLI_time_now_seconds() - start) * 1000.0,
           unsigned(res),
           int(ssd_available));
    fflush(stdout);
  }
  backend.dlss_rr_init.status = ssd_available ? DlssRrStatus::Ready :
                                                DlssRrStatus::Unavailable;
}

static NVSDK_NGX_Resource_VK wrap_vk_tex(Texture *tex, bool rw)
{
  VKTexture *vk_tex = static_cast<VKTexture *>(tex);
  const VKImageView &view = vk_tex->image_view_get(
      VKImageViewArrayed(0),
      rw ? VKImageViewFlags::FOR_STORAGE_IMAGE : VKImageViewFlags::DEFAULT);
  VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return NVSDK_NGX_Create_ImageView_Resource_VK(
      view.vk_handle(),
      vk_tex->vk_image_handle(),
      range,
      to_vk_format(vk_tex->device_format_get()),
      uint(vk_tex->width_get()),
      uint(vk_tex->height_get()),
      rw);
}

struct DlssPayload {
  DlssState *state = nullptr;
  int trace_w, trace_h, out_w, out_h;
  int preset = 0;
  int spec_reproj_mode = 0;
  float mv_scale[2] = {1.0f, 1.0f};
  float jitter[2];
  float frame_time_delta_ms = 16.67f;
  bool reset;
  bool auto_exp = true;
  float pre_exposure = 1.0f;
  bool has_spec_hitt = false;
  bool has_diff_hitt = false;
  bool has_resp_mask = false;
  int resp_mode = 0;
  bool has_matrices = false;
  float world_to_view[16] = {};
  float view_to_clip[16] = {};
  NVSDK_NGX_Resource_VK color, depth, diff_alb, spec_alb, norm_rough, motion, spec_hitt, diff_hitt,
      resp_mask, output;
};

static void dlss_memory_barrier(const VolkDeviceTable &fn,
                                VkCommandBuffer cmd,
                                const VkPipelineStageFlags2 src_s2,
                                const VkAccessFlags2 src_a2,
                                const VkPipelineStageFlags2 dst_s2,
                                const VkAccessFlags2 dst_a2,
                                const VkPipelineStageFlags src_s1,
                                const VkAccessFlags src_a1,
                                const VkPipelineStageFlags dst_s1,
                                const VkAccessFlags dst_a1)
{
  if (fn.vkCmdPipelineBarrier2 != nullptr &&
      VKBackend::get().device.extensions_get().synchronization2)
  {
    VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = src_s2;
    barrier.srcAccessMask = src_a2;
    barrier.dstStageMask = dst_s2;
    barrier.dstAccessMask = dst_a2;
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &barrier;
    fn.vkCmdPipelineBarrier2(cmd, &dep);
  }
  else {
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = src_a1;
    barrier.dstAccessMask = dst_a1;
    fn.vkCmdPipelineBarrier(cmd, src_s1, dst_s1, 0, 1, &barrier, 0, nullptr, 0, nullptr);
  }
}

/* NGX runs when the graph is recorded, after the caller has queued the composite.
 * Never let a failed invocation present an uninitialized or a previous frame's image.
 * Both resources are RGBA16F in GENERAL layout; the source is already pre-exposed. */
static void dlss_raw_fallback(VkCommandBuffer cmd, const DlssPayload &p, const char *reason)
{
  if (!p.state->failed.exchange(true)) {
    fprintf(stderr, "[PT_DENOISE] DLSS_RR failed at %s; presenting current raw image\n", reason);
  }
  const auto &fn = VKBackend::get().device.functions;
  dlss_memory_barrier(fn,
                      cmd,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      VK_ACCESS_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
  VkImageBlit region = {};
  region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.srcOffsets[1] = {p.trace_w, p.trace_h, 1};
  region.dstOffsets[1] = {p.out_w, p.out_h, 1};
  fn.vkCmdBlitImage(cmd,
                    p.color.Resource.ImageViewInfo.Image,
                    VK_IMAGE_LAYOUT_GENERAL,
                    p.output.Resource.ImageViewInfo.Image,
                    VK_IMAGE_LAYOUT_GENERAL,
                    1,
                    &region,
                    VK_FILTER_NEAREST);
  dlss_memory_barrier(fn,
                      cmd,
                      VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

static void dlss_record_commands(VkCommandBuffer vk_cmd, void *user_data)
{
  const DlssPayload *p = static_cast<const DlssPayload *>(user_data);
  DlssState *st = p->state;
  if (st->failed.load()) {
    dlss_raw_fallback(vk_cmd, *p, "previous invocation");
    return;
  }
  const bool need_create = st->handle == nullptr;
  NVSDK_NGX_Parameter *params = nullptr;
  const NVSDK_NGX_Result allocation = NVSDK_NGX_VULKAN_AllocateParameters(&params);
  if (NVSDK_NGX_FAILED(allocation)) {
    fprintf(stderr, "DLSS-RR parameter allocation failed: 0x%08x\n", unsigned(allocation));
    dlss_raw_fallback(vk_cmd, *p, "AllocateParameters");
    return;
  }
  if (need_create) {
    params->Set(NVSDK_NGX_Parameter_Width, p->trace_w);
    params->Set(NVSDK_NGX_Parameter_Height, p->trace_h);
    params->Set(NVSDK_NGX_Parameter_OutWidth, p->out_w);
    params->Set(NVSDK_NGX_Parameter_OutHeight, p->out_h);
    NVSDK_NGX_PerfQuality_Value pq = NVSDK_NGX_PerfQuality_Value_DLAA;
    if (p->out_w > p->trace_w) {
      const float ratio = float(p->trace_w) / float(std::max(p->out_w, 1));
      if (ratio < 0.55f) {
        pq = NVSDK_NGX_PerfQuality_Value_MaxPerf;
      }
      else if (ratio < 0.69f) {
        pq = NVSDK_NGX_PerfQuality_Value_Balanced;
      }
      else {
        pq = NVSDK_NGX_PerfQuality_Value_MaxQuality;
      }
    }
    int rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_F;
    if (p->preset == 1) {
      rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_D;
    }
    else if (p->preset == 2) {
      rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_E;
    }
    else if (p->preset == 3) {
      rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_Default;
    }
    const char *preset_env = std::getenv("EEVEE_PT_DLSS_PRESET");
    if (preset_env != nullptr) {
      if (preset_env[0] == 'D' || preset_env[0] == 'd') {
        rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_D;
      }
      else if (preset_env[0] == 'E' || preset_env[0] == 'e') {
        rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_E;
      }
      else if (preset_env[0] == '0') {
        rr_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_Default;
      }
    }
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA, rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality, rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced, rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance, rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance,
                rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraQuality, rr_preset);

    params->Set(NVSDK_NGX_Parameter_PerfQualityValue, pq);
    params->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, NVSDK_NGX_DLSS_Denoise_Mode_DLUnified);
    /* AutoExposure 仅在神经网络内部对暗场景做归一化、输出时自动还原物理亮度，防止极暗室内掉进量化死区产生云絮斑块 */
    uint32_t dlss_flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (p->auto_exp && std::getenv("EEVEE_PT_DLSS_NO_AUTOEXP") == nullptr) {
      dlss_flags |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    }
    params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, dlss_flags);
    params->Set(NVSDK_NGX_Parameter_Use_HW_Depth, NVSDK_NGX_DLSS_Depth_Type_Linear);
    params->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, NVSDK_NGX_DLSS_Roughness_Mode_Packed);
    params->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    const NVSDK_NGX_Result creation = NVSDK_NGX_VULKAN_CreateFeature(
        vk_cmd, NVSDK_NGX_Feature_RayReconstruction, params, &st->handle);
    if (NVSDK_NGX_FAILED(creation) || !st->handle) {
      fprintf(stderr, "DLSS-RR feature creation failed: 0x%08x\n", unsigned(creation));
      st->handle = nullptr;
      dlss_raw_fallback(vk_cmd, *p, "CreateFeature");
    }
  }
  if (st->handle != nullptr) {
    params->Set(NVSDK_NGX_Parameter_Reset, (p->reset || need_create) ? 1 : 0);
    params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, p->pre_exposure);
    params->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, p->frame_time_delta_ms);
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, p->jitter[0]);
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, p->jitter[1]);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_X, p->mv_scale[0]);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, p->mv_scale[1]);
    params->Set(NVSDK_NGX_Parameter_Color, const_cast<NVSDK_NGX_Resource_VK *>(&p->color));
    params->Set(NVSDK_NGX_Parameter_Depth, const_cast<NVSDK_NGX_Resource_VK *>(&p->depth));
    params->Set(NVSDK_NGX_Parameter_DiffuseAlbedo, const_cast<NVSDK_NGX_Resource_VK *>(&p->diff_alb));
    params->Set(NVSDK_NGX_Parameter_SpecularAlbedo, const_cast<NVSDK_NGX_Resource_VK *>(&p->spec_alb));
    params->Set(NVSDK_NGX_Parameter_GBuffer_Normals, const_cast<NVSDK_NGX_Resource_VK *>(&p->norm_rough));
    params->Set(NVSDK_NGX_Parameter_GBuffer_Roughness, const_cast<NVSDK_NGX_Resource_VK *>(&p->norm_rough));
    params->Set(NVSDK_NGX_Parameter_MotionVectors, const_cast<NVSDK_NGX_Resource_VK *>(&p->motion));
    // 0=+Z Col-Major, 1=Off, 2=+Z Row-Major, 3=+Z Row-Major FlipY
    const int spec_mode = p->spec_reproj_mode;
    float w2v_fixed[16];
    float v2c_fixed[16];
    if (spec_mode != 1) {
      if (p->has_spec_hitt) {
        params->Set(NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance,
                    const_cast<NVSDK_NGX_Resource_VK *>(&p->spec_hitt));
      }
      if (p->has_diff_hitt) {
        params->Set(NVSDK_NGX_Parameter_DLSSD_DiffuseHitDistance,
                    const_cast<NVSDK_NGX_Resource_VK *>(&p->diff_hitt));
      }
      if (p->has_resp_mask) {
        const char *mask_param = NVSDK_NGX_Parameter_DLSSD_ResponsivityMask;
        if (p->resp_mode == 2) {
          mask_param = NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask;
        }
        else if (p->resp_mode == 3) {
          mask_param = NVSDK_NGX_Parameter_DLSS_DisocclusionMask;
        }
        params->Set(mask_param, const_cast<NVSDK_NGX_Resource_VK *>(&p->resp_mask));
      }
      if (p->has_matrices) {
        std::memcpy(w2v_fixed, p->world_to_view, sizeof(w2v_fixed));
        std::memcpy(v2c_fixed, p->view_to_clip, sizeof(v2c_fixed));
        // 将 Blender 相机空间 -Z 朝前翻成 +Z 朝前，匹配输入正数线性深度 abs(guide_vz)
        for (int col = 0; col < 4; col++) {
          w2v_fixed[col * 4 + 2] = -w2v_fixed[col * 4 + 2];
        }
        for (int row = 0; row < 4; row++) {
          v2c_fixed[2 * 4 + row] = -v2c_fixed[2 * 4 + row];
        }
        if (spec_mode == 3) {
          for (int col = 0; col < 4; col++) {
            v2c_fixed[col * 4 + 1] = -v2c_fixed[col * 4 + 1];
          }
        }
        if (spec_mode == 2 || spec_mode == 3) {
          float w2v_t[16], v2c_t[16];
          for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
              w2v_t[r * 4 + c] = w2v_fixed[c * 4 + r];
              v2c_t[r * 4 + c] = v2c_fixed[c * 4 + r];
            }
          }
          std::memcpy(w2v_fixed, w2v_t, sizeof(w2v_fixed));
          std::memcpy(v2c_fixed, v2c_t, sizeof(v2c_fixed));
        }
        NVSDK_NGX_Parameter_SetVoidPointer(
            params, NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX, w2v_fixed);
        NVSDK_NGX_Parameter_SetVoidPointer(
            params, NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, v2c_fixed);
      }
    }
    params->Set(NVSDK_NGX_Parameter_Output, const_cast<NVSDK_NGX_Resource_VK *>(&p->output));
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, p->trace_w);
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, p->trace_h);
    /* pt_compute_motion_and_viewz 里已将 Y 映射为 Top-Down，此处严禁再反转，否则垂直拖影 */
    params->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, 0);

    const VolkDeviceTable &funcs = VKBackend::get().device.functions;
    dlss_memory_barrier(funcs,
                        vk_cmd,
                        VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    const NVSDK_NGX_Result evaluation = NVSDK_NGX_VULKAN_EvaluateFeature(
        vk_cmd, st->handle, params, nullptr);
    if (NVSDK_NGX_FAILED(evaluation)) {
      fprintf(stderr, "DLSS-RR evaluation failed: 0x%08x\n", unsigned(evaluation));
      dlss_raw_fallback(vk_cmd, *p, "EvaluateFeature");
    }
    else if (need_create && std::getenv("EEVEE_PT_DEBUG_RESET")) {
      printf("PTDBG NGX DLSS-RR evaluated %dx%d -> %dx%d\n",
             p->trace_w, p->trace_h, p->out_w, p->out_h);
    }

    dlss_memory_barrier(funcs,
                        vk_cmd,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT);
  }
  NVSDK_NGX_VULKAN_DestroyParameters(params);
}

static void dlss_free_payload(void *user_data) { delete static_cast<DlssPayload *>(user_data); }
}  // namespace

DlssRrStatus dlss_rr_request(bool wait)
{
  VKBackend *backend = dynamic_cast<VKBackend *>(GPUBackend::get());
  if (!backend) {
    return DlssRrStatus::Unavailable;
  }
  auto &job = backend->dlss_rr_init;
  /* A concurrent final render may be waiting here. A viewport must still be able to draw. */
  std::unique_lock lock(job.mutex, std::defer_lock);
  if (wait) {
    lock.lock();
  }
  else if (!lock.try_lock()) {
    return job.status.load();
  }
  ShaderCompiler &compiler = *backend->get_compiler();
  if (!job.handle && job.status == DlssRrStatus::Pending) {
    job.handle = compiler.async_pipeline(ngx_init, backend, CompilationPriority::High);
  }
  if (job.handle && compiler.async_compilation_is_ready(job.handle, wait)) {
    compiler.async_compilation_finalize(job.handle);
  }
  return job.status.load();
}

bool dlss_rr_denoise(const DlssRrInput &input)
{
  VKBackend *vk_backend = dynamic_cast<VKBackend *>(GPUBackend::get());
  VKContext *context = VKContext::get();
  if (!vk_backend || !context || vk_backend->dlss_rr_init.status != DlssRrStatus::Ready) {
    return false;
  }
  DlssState *st = nullptr;
  {
    std::scoped_lock lock(g_dlss_states_mutex);
    for (DlssState *s : *g_dlss_states) {
      if (s->key == input.viewport_id) {
        st = s;
        break;
      }
    }
    if (!st) {
      st = new DlssState();
      st->key = input.viewport_id;
      g_dlss_states->push_back(st);
    }
  }
  if (!input.color || !input.output || input.color == input.output || input.trace_width <= 0 ||
      input.trace_height <= 0 || input.out_width <= 0 || input.out_height <= 0)
  {
    return false;
  }
  const VkFormat color_fmt = to_vk_format(
      static_cast<VKTexture *>(input.color)->device_format_get());
  const VkFormat out_fmt = to_vk_format(
      static_cast<VKTexture *>(input.output)->device_format_get());
  if (color_fmt != VK_FORMAT_R16G16B16A16_SFLOAT || color_fmt != out_fmt) {
    return false;
  }
  const bool reconfigure = (st->trace_w != input.trace_width ||
                            st->trace_h != input.trace_height || st->out_w != input.out_width ||
                            st->out_h != input.out_height || st->preset != input.preset ||
                            st->auto_exp != input.auto_exposure ||
                            (st->failed.load() && input.reset_history));
  if (reconfigure) {
    VkFormatProperties props = {};
    vkGetPhysicalDeviceFormatProperties(vk_backend->device.physical_device_get(), color_fmt, &props);
    const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                          VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((props.optimalTilingFeatures & required) != required) {
      return false;
    }
    /* Only the submitting thread owns the configuration. Wait for any pending creation
     * before replacing the handle, including when its first callback has yet to run. */
    if (st->trace_w != 0) {
      GPU_finish();
      if (st->handle) {
        NVSDK_NGX_VULKAN_ReleaseFeature(st->handle);
        st->handle = nullptr;
      }
    }
    st->failed.store(false);
    st->trace_w = input.trace_width;
    st->trace_h = input.trace_height;
    st->out_w = input.out_width;
    st->out_h = input.out_height;
    st->preset = input.preset;
    st->auto_exp = input.auto_exposure;
  }
  if (st->failed.load()) {
    return false;
  }
  DlssPayload *p = new DlssPayload();
  p->state = st;
  p->trace_w = input.trace_width;
  p->trace_h = input.trace_height;
  p->out_w = input.out_width;
  p->out_h = input.out_height;
  p->preset = input.preset;
  p->spec_reproj_mode = input.spec_reproj_mode;
  p->mv_scale[0] = input.mv_scale[0];
  p->mv_scale[1] = input.mv_scale[1];
  p->jitter[0] = input.camera_jitter[0];
  p->jitter[1] = input.camera_jitter[1];
  p->frame_time_delta_ms = (input.frame_time_delta_ms > 0.0f) ? input.frame_time_delta_ms :
                                                                16.67f;
  p->reset = input.reset_history || reconfigure;
  p->auto_exp = input.auto_exposure;
  p->pre_exposure = (input.pre_exposure > 1e-4f) ? input.pre_exposure : 1.0f;
  p->has_matrices = (input.world_to_view != nullptr && input.view_to_clip != nullptr);
  if (p->has_matrices) {
    std::memcpy(p->world_to_view, input.world_to_view, sizeof(p->world_to_view));
    std::memcpy(p->view_to_clip, input.view_to_clip, sizeof(p->view_to_clip));
  }
  p->color = wrap_vk_tex(input.color, false);
  p->depth = wrap_vk_tex(input.depth, false);
  p->diff_alb = wrap_vk_tex(input.diffuse_albedo, false);
  p->spec_alb = wrap_vk_tex(input.specular_albedo, false);
  p->norm_rough = wrap_vk_tex(input.normal_roughness, false);
  p->motion = wrap_vk_tex(input.motion, false);
  p->has_spec_hitt = (input.specular_hit_distance != nullptr);
  if (p->has_spec_hitt) {
    p->spec_hitt = wrap_vk_tex(input.specular_hit_distance, false);
  }
  const char *diff_hd_env = std::getenv("EEVEE_PT_DLSS_DIFF_HITDIST");
  const bool use_diff_hd = !(diff_hd_env != nullptr && std::atoi(diff_hd_env) == 0);
  p->has_diff_hitt = use_diff_hd && (input.diffuse_hit_distance != nullptr);
  if (p->has_diff_hitt) {
    p->diff_hitt = wrap_vk_tex(input.diffuse_hit_distance, false);
  }
  const char *resp_env = std::getenv("EEVEE_PT_DLSS_RESP_MODE");
  const int resp_mode = (resp_env != nullptr) ? std::atoi(resp_env) : 1;
  p->resp_mode = resp_mode;
  p->has_resp_mask = (resp_mode > 0 && resp_mode <= 3) && (input.responsivity_mask != nullptr);
  if (p->has_resp_mask) {
    p->resp_mask = wrap_vk_tex(input.responsivity_mask, false);
  }
  p->output = wrap_vk_tex(input.output, true);

  render_graph::VKResourceAccessInfo access_info;
  auto add_img = [&](Texture *t, bool rw) {
    access_info.images.append({
        static_cast<VKTexture *>(t)->vk_image_handle(),
        VkAccessFlags(rw ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) :
                          VK_ACCESS_SHADER_READ_BIT),
        VK_IMAGE_ASPECT_COLOR_BIT,
        {},
    });
  };
  add_img(input.color, false);
  add_img(input.depth, false);
  add_img(input.diffuse_albedo, false);
  add_img(input.specular_albedo, false);
  add_img(input.normal_roughness, false);
  add_img(input.motion, false);
  if (p->has_spec_hitt) {
    add_img(input.specular_hit_distance, false);
  }
  if (p->has_diff_hitt) {
    add_img(input.diffuse_hit_distance, false);
  }
  if (p->has_resp_mask) {
    add_img(input.responsivity_mask, false);
  }
  add_img(input.output, true);

  render_graph::VKDlssDenoiseNode::CreateInfo ci(access_info);
  ci.dlss_node.record_fn = dlss_record_commands;
  ci.dlss_node.free_fn = dlss_free_payload;
  ci.dlss_node.user_data = p;
  context->render_graph().add_node(ci);
  return true;
}

bool dlss_rr_failed(const void *viewport_id)
{
  std::scoped_lock lock(g_dlss_states_mutex);
  if (!g_dlss_states) {
    return false;
  }
  for (DlssState *st : *g_dlss_states) {
    if (st->key == viewport_id) {
      return st->failed.load();
    }
  }
  return false;
}

void dlss_rr_destroy_viewport(const void *viewport_id)
{
  DlssState *to_destroy = nullptr;
  bool need_finish = false;
  {
    std::scoped_lock lock(g_dlss_states_mutex);
    if (!g_dlss_states) {
      return;
    }
    for (auto it = g_dlss_states->begin(); it != g_dlss_states->end(); ++it) {
      if ((*it)->key == viewport_id) {
        if ((*it)->trace_w != 0 && GPU_context_active_get() == nullptr) {
          /* The queued callback still owns this state. Drain at shutdown. */
          (*it)->key = nullptr;
          return;
        }
        to_destroy = *it;
        need_finish = (to_destroy->trace_w != 0);
        g_dlss_states->erase(it);
        break;
      }
    }
  }
  if (to_destroy == nullptr) {
    return;
  }
  if (need_finish) {
    /* Wait outside g_dlss_states_mutex to avoid holding container lock across GPU drain. */
    GPU_finish();
  }
  if (!VKBackend::get().device.submission_failed() && to_destroy->handle) {
    NVSDK_NGX_VULKAN_ReleaseFeature(to_destroy->handle);
  }
  delete to_destroy;
}

void dlss_rr_shutdown()
{
  VKBackend &backend = VKBackend::get();
  const bool sub_failed = backend.device.submission_failed();
  {
    std::scoped_lock lock(g_dlss_states_mutex);
    if (g_dlss_states && !g_dlss_states->empty()) {
      for (DlssState *st : *g_dlss_states) {
        if (!sub_failed && st->handle) {
          NVSDK_NGX_VULKAN_ReleaseFeature(st->handle);
        }
        delete st;
      }
      g_dlss_states->clear();
    }
  }
  if (!sub_failed && backend.dlss_rr_init.status == DlssRrStatus::Ready) {
    NVSDK_NGX_VULKAN_Shutdown1(backend.device.vk_handle());
  }
  backend.dlss_rr_init.status = DlssRrStatus::Pending;
}
#endif

}  // namespace blender::gpu
