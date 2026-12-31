/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "GPU_dlss_rr.hh"

#ifdef WITH_OIDN3_VULKAN
#  include <algorithm>
#  include <array>
#  include <atomic>
#  include <cstdio>
#  include <cstdlib>
#  include <deque>
#  include <list>
#  include <memory>
#  include <mutex>

#  include "GPU_context.hh"
#  include "render_graph/nodes/vk_rt_dispatch_node.hh"
#  include "vk_backend.hh"
#  include "vk_context.hh"
#  include "vk_device.hh"
#  include "vk_oidn3_api.hh"
#  include "vk_texture.hh"
#endif

namespace blender::gpu {

#ifndef WITH_OIDN3_VULKAN
DlssRrStatus oidn3_request(bool) { return DlssRrStatus::Unavailable; }
bool oidn3_denoise(const DlssRrInput &) { return false; }
bool oidn3_failed(const void *) { return false; }
void oidn3_destroy_viewport(const void *) {}
void oidn3_shutdown() {}
#else
namespace {

struct View {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  bool operator==(const View &other) const
  {
    return image == other.image && view == other.view && format == other.format;
  }
};

constexpr int slot_count = 8;
constexpr const char *names[slot_count] = {
    "color", "depth", "diffuseAlbedo", "specularAlbedo", "normal", "roughness", "motion", "output"};
constexpr int channels[slot_count] = {3, 1, 3, 3, 3, 1, 3, 3};

/* The SDK caches descriptor sets on the texture wrappers. Keep retired wrappers alive until
 * the recording timeline that last used them has finished executing. */
struct RetiredTexture {
  uint64_t timeline = 0;
  OIDNTexture texture = nullptr;
};

/* Share one OIDNDevice across viewport states and resizes to avoid recompiling shaders. */
OIDNDevice g_oidn_device = nullptr;
bool g_oidn_device_failed = false;

struct State {
  const void *key;
  std::array<int, 4> size;
  OIDNFilter filter = nullptr;
  View cached_views[slot_count] = {};
  OIDNTexture cached_textures[slot_count] = {};
  std::deque<RetiredTexture> retired;
  std::atomic<bool> failed = false;

  State(const void *id, const std::array<int, 4> &dims) : key(id), size(dims) {}
  ~State()
  {
    const OIDN3API *api = oidn3_api();
    if (filter) {
      api->oidnReleaseFilter(filter);
    }
    for (OIDNTexture &texture : cached_textures) {
      if (texture) {
        api->oidnReleaseTexture(texture);
        texture = nullptr;
      }
    }
    for (RetiredTexture &entry : retired) {
      if (entry.texture) {
        api->oidnReleaseTexture(entry.texture);
      }
    }
    retired.clear();
  }

  bool healthy(const char *stage)
  {
    const char *message = nullptr;
    if (!g_oidn_device ||
        oidn3_api()->oidnGetDeviceError(g_oidn_device, &message) != OIDN_ERROR_NONE)
    {
      fprintf(stderr, "[PT_OIDN3] %s failed: %s\n", stage, message ? message : "unknown");
      failed.store(true);
      return false;
    }
    return true;
  }
};

/* Viewport keys belong to the render thread. Only the submission thread changes a live filter.
 * Resize and destruction drain outstanding users before releasing it. */
std::mutex g_oidn3_states_mutex;
std::list<std::shared_ptr<State>> states;

struct Frame {
  std::shared_ptr<State> state;
  View views[slot_count];
  float jitter[2];
  bool reset;
  bool auto_exposure;
};

static bool execute(VkCommandBuffer cmd, const Frame &frame)
{
  State &s = *frame.state;
  VKDevice &vk = VKBackend::get().device;
  uint64_t completed;
  if (s.failed.load() || !vk.submission_finished_timeline_get(completed)) {
    return false;
  }
  const OIDN3API *api = oidn3_api();
  const std::scoped_lock lock(vk.queue_mutex_get());
  while (!s.retired.empty() && s.retired.front().timeline <= completed) {
    if (s.retired.front().texture) {
      api->oidnReleaseTexture(s.retired.front().texture);
    }
    s.retired.pop_front();
  }
  if (!g_oidn_device) {
    if (g_oidn_device_failed) {
      s.failed.store(true);
      return false;
    }
    g_oidn_device = api->oidnNewVulkanDevice(vk.instance_get(), vk.physical_device_get(),
                                             vk.vk_handle(), vk.queue_get(), vk.queue_family_get());
    if (!g_oidn_device || !s.healthy("create device")) {
      if (g_oidn_device) {
        api->oidnReleaseDevice(g_oidn_device);
        g_oidn_device = nullptr;
      }
      g_oidn_device_failed = true;
      s.failed.store(true);
      return false;
    }
    const VKExtensions &ext = vk.extensions_get();
    const bool enable_coop = ext.oidn3_cooperative_matrix;
    const bool enable_int_dot = ext.oidn3_integer_dot_product;
    const bool enable_fp16 = ext.oidn3_shader_float16;
    const char *fp16_in_env = std::getenv("EEVEE_PT_OIDN3_FP16_INPUT");
    const bool enable_fp16_input = enable_fp16 &&
                                   !(fp16_in_env != nullptr && std::atoi(fp16_in_env) == 0);
    const char *fast_env = std::getenv("EEVEE_PT_OIDN3_FAST_MODE");
    const bool enable_fast_mode = enable_coop && enable_fp16 &&
                                  !(fast_env != nullptr && std::atoi(fast_env) == 0);
    if (enable_coop) {
      api->oidnSetDeviceBool(g_oidn_device, "vulkanCooperativeMatrix", true);
    }
    if (enable_int_dot) {
      api->oidnSetDeviceBool(g_oidn_device, "vulkanIntegerDotProduct", true);
    }
    if (enable_fp16) {
      api->oidnSetDeviceBool(g_oidn_device, "vulkanShaderFloat16", true);
      if (enable_fp16_input) {
        api->oidnSetDeviceBool(g_oidn_device, "vulkanFloat16Input", true);
      }
    }
    if (ext.oidn3_storage_image_write_without_format) {
      api->oidnSetDeviceBool(g_oidn_device, "vulkanStorageImageWriteWithoutFormat", true);
    }
    if (enable_fast_mode) {
      api->oidnSetDeviceBool(g_oidn_device, "vulkanFastMode", true);
    }
    int temporal_scale = 100;
    if (const char *scale_env = std::getenv("EEVEE_PT_OIDN3_TEMPORAL_SCALE")) {
      temporal_scale = std::clamp(std::atoi(scale_env), 50, 100);
      api->oidnSetDeviceInt(g_oidn_device, "vulkanTemporalScale", temporal_scale);
    }
    api->oidnCommitDevice(g_oidn_device);
    if (!s.healthy("commit device")) {
      api->oidnReleaseDevice(g_oidn_device);
      g_oidn_device = nullptr;
      g_oidn_device_failed = true;
      s.failed.store(true);
      return false;
    }
    if (std::getenv("EEVEE_PT_DEBUG_RESET") != nullptr) {
      printf("PTDBG OIDN3 device coopmat=%d intdot=%d fp16=%d fp16_in=%d fast=%d "
             "storage_wo_fmt=%d scale=%d\n",
             int(enable_coop),
             int(enable_int_dot),
             int(enable_fp16),
             int(enable_fp16_input),
             int(enable_fast_mode),
             int(ext.oidn3_storage_image_write_without_format),
             temporal_scale);
      fflush(stdout);
    }
  }
  if (!s.filter) {
    s.filter = api->oidnNewFilter(g_oidn_device, "RTViewportTemporalDenoiseUpscale");
    if (!s.healthy("new filter") || !s.filter) {
      return false;
    }
  }
  const uint64_t recording_tl = vk.recording_timeline();
  for (int i = 0; i < slot_count; ++i) {
    const View &v = frame.views[i];
    if (s.cached_textures[i] != nullptr && s.cached_views[i] == v) {
      continue;
    }
    if (s.cached_textures[i] != nullptr) {
      s.retired.push_back({recording_tl, s.cached_textures[i]});
      s.cached_textures[i] = nullptr;
    }
    const int offset = i == slot_count - 1 ? 2 : 0;
    OIDNTexture tex = api->oidnNewSharedTextureFromVulkan(
        g_oidn_device, v.view, v.image, int(v.format), s.size[offset], s.size[offset + 1], channels[i]);
    if (!s.healthy(names[i]) || !tex) {
      return false;
    }
    s.cached_textures[i] = tex;
    s.cached_views[i] = v;
    api->oidnSetFilterTexture(s.filter, names[i], tex, 0, 0, 0, 0);
  }
  api->oidnSetFilterFloat2(s.filter, "jitterOffset", frame.jitter[0], frame.jitter[1]);
  api->oidnSetFilterFloat2(s.filter, "motionScale", 1.0f, 1.0f);
  api->oidnSetFilterBool(s.filter, "resetHistory", frame.reset);
  if (frame.auto_exposure) {
    api->oidnUnsetFilterParam(s.filter, "exposure");
  }
  else {
    api->oidnSetFilterFloat(s.filter, "exposure", 1.0f);
  }
  if (!s.healthy("inputs")) {
    return false;
  }
  api->oidnCommitFilter(s.filter);
  if (!s.healthy("commit filter")) {
    return false;
  }
  api->oidnExecuteVulkanFilterAsync(s.filter, cmd);
  return s.healthy("record filter");
}

static void record(VkCommandBuffer cmd, void *data)
{
  const Frame &f = *static_cast<const Frame *>(data);
  if (execute(cmd, f)) {
    return;
  }
  /* The composite is already queued. Supply the current raw frame after a recording error,
   * and signal the render thread to switch backend on its next invocation. */
  f.state->failed.store(true);
  const auto &fn = VKBackend::get().device.functions;
  VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
  barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
  barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
  VkImageMemoryBarrier2 change = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  change.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  change.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
  change.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
  change.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
  change.srcQueueFamilyIndex = change.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  change.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  change.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  change.image = f.views[0].image;
  change.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.memoryBarrierCount = dep.imageMemoryBarrierCount = 1;
  dep.pMemoryBarriers = &barrier;
  dep.pImageMemoryBarriers = &change;
  const bool use_sync2 = fn.vkCmdPipelineBarrier2 != nullptr &&
                         VKBackend::get().device.extensions_get().synchronization2;
  if (use_sync2) {
    fn.vkCmdPipelineBarrier2(cmd, &dep);
  }
  else {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    ib.oldLayout = change.oldLayout;
    ib.newLayout = change.newLayout;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = change.image;
    ib.subresourceRange = change.subresourceRange;
    fn.vkCmdPipelineBarrier(cmd,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0,
                            1,
                            &mb,
                            0,
                            nullptr,
                            1,
                            &ib);
  }
  VkImageBlit region = {};
  region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  const auto &size = f.state->size;
  region.srcOffsets[1] = {size[0], size[1], 1};
  region.dstOffsets[1] = {size[2], size[3], 1};
  fn.vkCmdBlitImage(cmd, f.views[0].image, change.newLayout, f.views[7].image,
                    VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_LINEAR);
  std::swap(change.oldLayout, change.newLayout);
  std::swap(change.srcStageMask, change.dstStageMask);
  std::swap(change.srcAccessMask, change.dstAccessMask);
  std::swap(barrier.srcStageMask, barrier.dstStageMask);
  std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
  barrier.dstAccessMask |= VK_ACCESS_2_MEMORY_READ_BIT;
  if (use_sync2) {
    fn.vkCmdPipelineBarrier2(cmd, &dep);
  }
  else {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = change.oldLayout;
    ib.newLayout = change.newLayout;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = change.image;
    ib.subresourceRange = change.subresourceRange;
    fn.vkCmdPipelineBarrier(cmd,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            0,
                            1,
                            &mb,
                            0,
                            nullptr,
                            1,
                            &ib);
  }
}
}  // namespace

DlssRrStatus oidn3_request(bool /*wait*/)
{
  VKBackend *backend = dynamic_cast<VKBackend *>(GPUBackend::get());
  const OIDN3API *api = backend ? oidn3_api() : nullptr;
  if (!api) {
    return DlssRrStatus::Unavailable;
  }
  VKDevice &vk = backend->device;
  return api->oidnIsVulkanDeviceSupported(vk.instance_get(), vk.physical_device_get()) ?
             DlssRrStatus::Ready : DlssRrStatus::Unavailable;
}

bool oidn3_denoise(const DlssRrInput &input)
{
  VKContext *context = VKContext::get();
  if (!context || !input.viewport_id || !oidn3_api() || input.trace_width <= 0 ||
      input.trace_height <= 0 || input.out_width <= 0 || input.out_height <= 0)
  {
    return false;
  }
  const std::array<int, 4> size = {
      input.trace_width, input.trace_height, input.out_width, input.out_height};
  auto frame = std::make_unique<Frame>();
  Texture *textures[slot_count] = {input.color, input.depth, input.diffuse_albedo,
                                  input.specular_albedo, input.normal_roughness,
                                  input.normal_roughness, input.motion, input.output};
  render_graph::VKResourceAccessInfo resources;
  for (int i = 0; i < slot_count; ++i) {
    VKTexture *tex = static_cast<VKTexture *>(textures[i]);
    const bool output = i == slot_count - 1;
    const int offset = output ? 2 : 0;
    const VkImageUsageFlags usage = output ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!tex || !(tex->vk_image_usage_get() & usage) || (!output && tex == input.output) ||
        tex->width_get() != size[offset] || tex->height_get() != size[offset + 1])
    {
      fprintf(stderr, "[PT_OIDN3] invalid image: %s\n", names[i]);
      return false;
    }
    const auto flags = output ? VKImageViewFlags::FOR_STORAGE_IMAGE : VKImageViewFlags::NO_SWIZZLING;
    const VKImageView &view = tex->image_view_get(VKImageViewArrayed::NOT_ARRAYED, flags);
    View &v = frame->views[i];
    v = {tex->vk_image_handle(), view.vk_handle(), view.vk_format()};
    if (i == 5) {
      if (tex->is_texture_view()) {
        return false;
      }
      VKImageViewInfo roughness = view.info;
      roughness.swizzle[0] = 'a';
      v.view = tex->image_view_get(roughness).vk_handle();
      continue;
    }
    resources.images.append({v.image,
                             VkAccessFlags(output ? VK_ACCESS_SHADER_WRITE_BIT :
                                                    VK_ACCESS_SHADER_READ_BIT),
                             VK_IMAGE_ASPECT_COLOR_BIT, {}});
  }
  bool need_destroy = false;
  {
    std::scoped_lock lock(g_oidn3_states_mutex);
    auto it = std::find_if(states.begin(), states.end(), [&](const std::shared_ptr<State> &s) {
      return s->key == input.viewport_id;
    });
    if (it != states.end() && ((*it)->size != size || ((*it)->failed.load() && input.reset_history)))
    {
      need_destroy = true;
    }
  }
  if (need_destroy) {
    oidn3_destroy_viewport(input.viewport_id);
  }
  if (input.reset_history && !g_oidn_device && g_oidn_device_failed) {
    std::scoped_lock lock(g_oidn3_states_mutex);
    g_oidn_device_failed = false;
  }
  {
    std::scoped_lock lock(g_oidn3_states_mutex);
    auto it = std::find_if(states.begin(), states.end(), [&](const std::shared_ptr<State> &s) {
      return s->key == input.viewport_id;
    });
    if (it == states.end()) {
      it = states.emplace(it, std::make_shared<State>(input.viewport_id, size));
    }
    if ((*it)->failed.load()) {
      return false;
    }
    frame->state = *it;
  }
  frame->jitter[0] = input.camera_jitter[0];
  frame->jitter[1] = input.camera_jitter[1];
  frame->reset = input.reset_history;
  frame->auto_exposure = input.auto_exposure;

  render_graph::VKRTDispatchNode::CreateInfo ci(resources);
  ci.read_only_inputs = true;
  ci.rt_node.record_fn = record;
  ci.rt_node.free_fn = [](void *data) { delete static_cast<Frame *>(data); };
  ci.rt_node.user_data = frame.release();
  context->render_graph().add_node(ci);
  return true;
}

bool oidn3_failed(const void *id)
{
  std::scoped_lock lock(g_oidn3_states_mutex);
  for (const std::shared_ptr<State> &st : states) {
    if (st->key == id) {
      return st->failed.load();
    }
  }
  return false;
}

void oidn3_destroy_viewport(const void *id)
{
  bool found = false;
  {
    std::scoped_lock lock(g_oidn3_states_mutex);
    for (std::shared_ptr<State> &st : states) {
      if (st->key == id) {
        if (!GPU_context_active_get()) {
          st->key = nullptr;
          return;
        }
        found = true;
        break;
      }
    }
  }
  if (!found) {
    return;
  }
  GPU_finish();
  auto &device = VKBackend::get().device;
  std::shared_ptr<State> to_release;
  {
    std::scoped_lock lock_states(g_oidn3_states_mutex);
    for (auto it = states.begin(); it != states.end(); ++it) {
      if ((*it)->key == id) {
        if (device.submission_failed()) {
          (*it)->key = nullptr;
          return;
        }
        to_release = std::move(*it);
        states.erase(it);
        break;
      }
    }
  }
  if (to_release) {
    std::scoped_lock lock(device.queue_mutex_get());
    to_release.reset();
  }
}

void oidn3_shutdown()
{
  std::scoped_lock lock(g_oidn3_states_mutex);
  states.clear();
  if (g_oidn_device) {
    oidn3_api()->oidnReleaseDevice(g_oidn_device);
    g_oidn_device = nullptr;
  }
  g_oidn_device_failed = false;
}
#endif

}  // namespace blender::gpu
