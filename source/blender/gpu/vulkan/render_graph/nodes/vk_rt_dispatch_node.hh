/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "render_graph/vk_render_graph_links.hh"
#include "render_graph/vk_resource_access_info.hh"
#include "vk_node_info.hh"

namespace blender::gpu::render_graph {

using VKRTRecordFn = void (*)(VkCommandBuffer vk_command_buffer, void *user_data);
using VKRTFreeFn = void (*)(void *user_data);

struct VKRTDispatchData {
  VKRTRecordFn record_fn = nullptr;
  VKRTFreeFn free_fn = nullptr;
  void *user_data = nullptr;
};

struct VKRTDispatchCreateInfo : NonCopyable {
  VKRTDispatchData rt_node = {};
  const VKResourceAccessInfo &resources;
  bool read_only_inputs = false;
  VKRTDispatchCreateInfo(const VKResourceAccessInfo &resources) : resources(resources) {}
};

class VKRTDispatchNode : public VKNodeInfo<VKNodeType::RT_DISPATCH,
                                           VKRTDispatchCreateInfo,
                                           VKRTDispatchData,
                                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                           VKResourceType::IMAGE | VKResourceType::BUFFER> {
 public:
  template<typename Node, typename Storage>
  static void set_node_data(Node &node, Storage & /*storage*/, const CreateInfo &create_info)
  {
    node.rt_dispatch = create_info.rt_node;
  }

  void build_links(VKResourceStateTracker &resources,
                   VKRenderGraphLinks &links,
                   const CreateInfo &create_info) override
  {
    create_info.resources.build_links(resources, links);
    if (create_info.read_only_inputs) {
      for (VKRenderGraphImage &image : links.images) {
        if (image.vk_access_flags == VK_ACCESS_SHADER_READ_BIT) {
          image.vk_image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
      }
    }
  }

  void build_commands(VKCommandBufferInterface &command_buffer,
                      Data &data,
                      Span<uint8_t> /*storage_push_constants*/,
                      VKBoundPipelines &r_bound_pipelines) override
  {
    VkCommandBuffer vk_cmd = command_buffer.vk_command_buffer_get();
    if (vk_cmd != VK_NULL_HANDLE && data.record_fn != nullptr) {
      data.record_fn(vk_cmd, data.user_data);
      r_bound_pipelines.compute = {};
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
