/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "GPU_rt_pipeline.hh"
#include "vk_buffer.hh"
#include "vk_common.hh"

namespace blender::gpu {

class VKRTPipeline : public RTPipeline {
  static constexpr uint32_t kRingSize = 8;
  static constexpr uint32_t kMaxMatTextures = 256;

  VkPipeline vk_pipeline_ = VK_NULL_HANDLE;
  VkPipelineCache vk_pipeline_cache_ = VK_NULL_HANDLE;
  VkPipelineLayout vk_pipeline_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout vk_desc_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool vk_desc_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet vk_desc_sets_[kRingSize] = {};
  VkSampler vk_linear_sampler_ = VK_NULL_HANDLE;
  VkSampler vk_clamp_sampler_ = VK_NULL_HANDLE;

  VKBuffer sbt_buffer_;
  VkStridedDeviceAddressRegionKHR raygen_region_ = {};
  VkStridedDeviceAddressRegionKHR miss_region_ = {};
  VkStridedDeviceAddressRegionKHR hit_region_ = {};
  VkStridedDeviceAddressRegionKHR callable_region_ = {};

  PFN_vkCreateRayTracingPipelinesKHR pfn_create_rt_pipelines_ = nullptr;
  PFN_vkGetRayTracingShaderGroupHandlesKHR pfn_get_group_handles_ = nullptr;
  PFN_vkCmdTraceRaysKHR pfn_cmd_trace_rays_ = nullptr;

  uint32_t ring_index_ = 0;
  bool is_compute_ = false;
  bool valid_ = false;

  bool init_shared_descriptors(VkShaderStageFlags stage_flags);

 public:
  VKRTPipeline(const char *name,
               Span<uint32_t> raygen_spv,
               Span<uint32_t> miss_spv,
               Span<uint32_t> closesthit_spv);
  VKRTPipeline(const char *name, Span<uint32_t> compute_spv);
  ~VKRTPipeline() override;

  bool is_valid() const override { return valid_; }
  void dispatch(const RTDispatchBindings &bindings) override;
};

}  // namespace blender::gpu
