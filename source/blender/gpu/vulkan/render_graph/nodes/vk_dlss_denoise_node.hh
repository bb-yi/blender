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

using VKDlssRecordFn = void (*)(VkCommandBuffer vk_command_buffer, void *user_data);
using VKDlssFreeFn = void (*)(void *user_data);

struct VKDlssDenoiseData {
  VKDlssRecordFn record_fn = nullptr;
  VKDlssFreeFn free_fn = nullptr;
  void *user_data = nullptr;
};

struct VKDlssDenoiseCreateInfo : NonCopyable {
  VKDlssDenoiseData dlss_node = {};
  const VKResourceAccessInfo &resources;
  VKDlssDenoiseCreateInfo(const VKResourceAccessInfo &resources) : resources(resources) {}
};

class VKDlssDenoiseNode : public VKNodeInfo<VKNodeType::DLSS_DENOISE,
                                           VKDlssDenoiseCreateInfo,
                                           VKDlssDenoiseData,
                                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VKResourceType::IMAGE> {
 public:
  template<typename Node, typename Storage>
  static void set_node_data(Node &node, Storage & /*storage*/, const CreateInfo &create_info)
  {
    node.dlss_denoise = create_info.dlss_node;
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
      /* NGX Vulkan headers do not guarantee preservation of non-compute or dynamic state.
       * Invalidate the entire render-graph state cache once per DLSS-RR evaluation. */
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
