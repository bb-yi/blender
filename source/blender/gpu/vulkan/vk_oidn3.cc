/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "GPU_dlss_rr.hh"

#ifdef WITH_OIDN3_VULKAN
#  include <algorithm>
#  include <array>
#  include <atomic>
#  include <cstdio>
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
void oidn3_destroy_viewport(const void *) {}
void oidn3_shutdown() {}
#else
namespace {

struct View {
  VkImage image;
  VkImageView view;
  VkFormat format;
};

constexpr int slot_count = 8;
constexpr const char *names[slot_count] = {
    "color", "depth", "diffuseAlbedo", "specularAlbedo", "normal", "roughness", "motion", "output"};
constexpr int channels[slot_count] = {3, 1, 3, 3, 3, 1, 3, 3};

/* The SDK caches descriptor sets on the texture wrappers. Keep the wrappers through execution,
 * not just until the render graph releases its recorded node. */
struct Frameset {
  uint64_t timeline;
  OIDNTexture textures[slot_count] = {};
  ~Frameset()
  {
    for (OIDNTexture texture : textures) {
      if (texture) {
        oidn3_api()->oidnReleaseTexture(texture);
      }
    }
  }
};

struct State {
  const void *key;
  std::array<int, 4> size;
  OIDNDevice device = nullptr;
  OIDNFilter filter = nullptr;
  std::deque<Frameset> pending;
  std::atomic<bool> failed = false;

  State(const void *id, const std::array<int, 4> &dims) : key(id), size(dims) {}
  ~State()
  {
    const OIDN3API *api = oidn3_api();
    if (filter) {
      api->oidnReleaseFilter(filter);
    }
    pending.clear();
    if (device) {
      api->oidnReleaseDevice(device);
    }
  }

  bool healthy(const char *stage)
  {
    const char *message = nullptr;
    if (oidn3_api()->oidnGetDeviceError(device, &message) != OIDN_ERROR_NONE) {
      fprintf(stderr, "[PT_OIDN3] %s failed: %s\n", stage, message ? message : "unknown");
      failed.store(true);
      return false;
    }
    return true;
  }
};

/* Viewport keys belong to the render thread. Only the submission thread changes a live filter.
 * Resize and destruction drain outstanding users before releasing it. */
std::list<State> states;

struct Frame {
  State *state;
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
  while (!s.pending.empty() && s.pending.front().timeline <= completed) {
    s.pending.pop_front();
  }
  if (!s.device) {
    s.device = api->oidnNewVulkanDevice(vk.instance_get(), vk.physical_device_get(),
                                        vk.vk_handle(), vk.queue_get(), vk.queue_family_get());
    if (!s.healthy("create device") || !s.device) {
      return false;
    }
    /* Do not advertise optional physical-device features that GHOST did not enable. */
    api->oidnCommitDevice(s.device);
    if (!s.healthy("commit device")) {
      return false;
    }
    s.filter = api->oidnNewFilter(s.device, "RTViewportTemporalDenoiseUpscale");
    if (!s.healthy("new filter") || !s.filter) {
      return false;
    }
  }
  Frameset &resources = s.pending.emplace_back();
  resources.timeline = vk.recording_timeline();
  for (int i = 0; i < slot_count; ++i) {
    const View &v = frame.views[i];
    const int offset = i == slot_count - 1 ? 2 : 0;
    OIDNTexture tex = api->oidnNewSharedTextureFromVulkan(
        s.device, v.view, v.image, int(v.format), s.size[offset], s.size[offset + 1], channels[i]);
    resources.textures[i] = tex;
    if (!s.healthy(names[i]) || !tex) {
      return false;
    }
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
  fn.vkCmdPipelineBarrier2(cmd, &dep);
  VkImageBlit region = {};
  region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  const auto &size = f.state->size;
  region.srcOffsets[1] = {size[0], size[1], 1};
  region.dstOffsets[1] = {size[2], size[3], 1};
  fn.vkCmdBlitImage(cmd, f.views[0].image, change.newLayout, f.views[7].image,
                    VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_NEAREST);
  std::swap(change.oldLayout, change.newLayout);
  std::swap(change.srcStageMask, change.dstStageMask);
  std::swap(change.srcAccessMask, change.dstAccessMask);
  std::swap(barrier.srcStageMask, barrier.dstStageMask);
  std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
  barrier.dstAccessMask |= VK_ACCESS_2_MEMORY_READ_BIT;
  fn.vkCmdPipelineBarrier2(cmd, &dep);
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
  auto it = std::find_if(states.begin(), states.end(), [&](const State &s) {
    return s.key == input.viewport_id;
  });
  if (it != states.end() && (it->size != size || (it->failed.load() && input.reset_history))) {
    oidn3_destroy_viewport(input.viewport_id);
    it = states.end();
  }
  if (it == states.end()) {
    it = states.emplace(it, input.viewport_id, size);
  }
  if (it->failed.load()) {
    return false;
  }
  frame->state = &*it;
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

void oidn3_destroy_viewport(const void *id)
{
  for (auto it = states.begin(); it != states.end(); ++it) {
    if (it->key == id) {
      if (!GPU_context_active_get()) {
        it->key = nullptr;
        return;
      }
      GPU_finish();
      auto &device = VKBackend::get().device;
      if (device.submission_failed()) {
        it->key = nullptr;
        return;
      }
      std::scoped_lock lock(device.queue_mutex_get());
      states.erase(it);
      return;
    }
  }
}

void oidn3_shutdown()
{
  states.clear();
}
#endif

}  // namespace blender::gpu
