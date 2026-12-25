/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "GPU_rt_pipeline.hh"
#include "vk_buffer.hh"
#include "vk_common.hh"

#include <memory>
#include <mutex>

namespace blender::gpu {

class ShaderCompiler;
struct VKRTProgram;

/** Device-lifetime compute programs requested from static SPIR-V by the viewport. */
class VKRTComputePipelineCache {
  std::mutex mutex_;
  Vector<std::shared_ptr<VKRTProgram>> programs_;

 public:
  std::shared_ptr<VKRTProgram> acquire(const char *name, Span<uint32_t> spv, bool request_only);
  std::shared_ptr<VKRTProgram> acquire_rt(const char *name,
                                          Span<uint32_t> raygen_spv,
                                          Span<uint32_t> miss_spv,
                                          Span<uint32_t> closesthit_spv,
                                          PFN_vkCreateRayTracingPipelinesKHR pfn_create_rt);
  void free(ShaderCompiler &compiler);
};

class VKRTPipeline : public RTPipeline {
  static constexpr uint32_t kRingSize = 32;

  std::shared_ptr<VKRTProgram> program_;
  VkDescriptorPool vk_desc_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet vk_desc_sets_[kRingSize] = {};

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

  bool init_descriptors();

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
