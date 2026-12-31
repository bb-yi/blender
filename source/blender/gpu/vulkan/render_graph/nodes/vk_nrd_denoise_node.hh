/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#pragma once

#include "render_graph/vk_render_graph_links.hh"
#include "render_graph/vk_resource_access_info.hh"
#include "vk_node_info.hh"

namespace blender::gpu::render_graph {

using VKNrdRecordFn = void (*)(VkCommandBuffer vk_command_buffer, void *user_data);
using VKNrdFreeFn = void (*)(void *user_data);

struct VKNrdDenoiseData {
  VKNrdRecordFn record_fn = nullptr;
  VKNrdFreeFn free_fn = nullptr;
  void *user_data = nullptr;
};

struct VKNrdDenoiseCreateInfo : NonCopyable {
  VKNrdDenoiseData nrd_node = {};
  const VKResourceAccessInfo &resources;
  VKNrdDenoiseCreateInfo(const VKResourceAccessInfo &resources) : resources(resources) {}
};

class VKNrdDenoiseNode : public VKNodeInfo<VKNodeType::NRD_DENOISE,
                                           VKNrdDenoiseCreateInfo,
                                           VKNrdDenoiseData,
                                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VKResourceType::IMAGE> {
 public:
  template<typename Node, typename Storage>
  static void set_node_data(Node &node, Storage & /*storage*/, const CreateInfo &create_info)
  {
    node.nrd_denoise = create_info.nrd_node;
  }

  void build_links(VKResourceStateTracker &resources,
                   VKRenderGraphLinks &links,
                   const CreateInfo &create_info) override
  {
    create_info.resources.build_links(resources, links);
  }

  void build_commands(VKCommandBufferInterface &command_buffer,
                      Data &data,
                      Span<uint8_t> /*storage_push_constants*/,
                      VKBoundPipelines &r_bound_pipelines) override
  {
    VkCommandBuffer vk_cmd = command_buffer.vk_command_buffer_get();
    if (vk_cmd != VK_NULL_HANDLE && data.record_fn != nullptr) {
      data.record_fn(vk_cmd, data.user_data);
      /* External NRD/NRI compute dispatches mutate bound Vulkan pipelines and descriptors. */
      r_bound_pipelines = {};
    }
  }

  void free_data(Data &data)
  {
    if (data.free_fn != nullptr && data.user_data != nullptr) {
      data.free_fn(data.user_data);
      data.user_data = nullptr;
    }
  }
};

}  // namespace blender::gpu::render_graph
