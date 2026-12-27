/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include <sstream>

#include "BKE_appdir.hh"
#include "BKE_blender_version.h"

#include "BLI_fileops.hh"
#include "BLI_hash_mm3.hh"
#include "BLI_path_utils.hh"
#include "BLI_time.hh"

#include "CLG_log.h"

#include "GPU_compile_telemetry.hh"

#include "vk_backend.hh"
#include "vk_graphics_pipeline.hh"
#include "vk_pipeline_pool.hh"
#include "vk_to_string.hh"

namespace blender {

#ifdef WITH_BUILDINFO
extern "C" char build_hash[];
#endif
static CLG_LogRef LOG = {"gpu.vulkan"};

namespace gpu {

static void gpu_stencil_op_to_string(std::stringstream &result, const GPUStencilOp operation)
{
  if (!GPU_stencil_op_is_custom(operation)) {
    switch (operation) {
      case GPU_STENCIL_OP_REPLACE:
        result << "GPU_STENCIL_OP_REPLACE";
        return;
      case GPU_STENCIL_OP_COUNT_DEPTH_PASS:
        result << "GPU_STENCIL_OP_COUNT_DEPTH_PASS";
        return;
      case GPU_STENCIL_OP_COUNT_DEPTH_FAIL:
        result << "GPU_STENCIL_OP_COUNT_DEPTH_FAIL";
        return;
      case GPU_STENCIL_OP_NONE:
        result << "GPU_STENCIL_OP_NONE";
        return;
      default:
        BLI_assert_unreachable();
        result << "GPU_STENCIL_OP_NONE";
        return;
    }
  }

  result << "GPU_stencil_op_create(";
  auto op_to_string = [](const GPUStencilOpType operation) {
    switch (operation) {
      case GPU_STENCIL_OP_KEEP:
        return "GPU_STENCIL_OP_KEEP";
      case GPU_STENCIL_OP_ZERO:
        return "GPU_STENCIL_OP_ZERO";
      case GPU_STENCIL_OP_REPLACE_VALUE:
        return "GPU_STENCIL_OP_REPLACE_VALUE";
      case GPU_STENCIL_OP_INCREMENT_CLAMP:
        return "GPU_STENCIL_OP_INCREMENT_CLAMP";
      case GPU_STENCIL_OP_DECREMENT_CLAMP:
        return "GPU_STENCIL_OP_DECREMENT_CLAMP";
      case GPU_STENCIL_OP_INVERT:
        return "GPU_STENCIL_OP_INVERT";
      case GPU_STENCIL_OP_INCREMENT_WRAP:
        return "GPU_STENCIL_OP_INCREMENT_WRAP";
      case GPU_STENCIL_OP_DECREMENT_WRAP:
        return "GPU_STENCIL_OP_DECREMENT_WRAP";
      default:
        BLI_assert_unreachable();
        return "GPU_STENCIL_OP_KEEP";
    }
  };
  result << op_to_string(GPU_stencil_op_stencil_fail(operation)) << ", ";
  result << op_to_string(GPU_stencil_op_depth_fail(operation)) << ", ";
  result << op_to_string(GPU_stencil_op_depth_pass(operation)) << ")";
}

/* -------------------------------------------------------------------- */
/** \name Compute pipelines
 * \{ */

VkPipeline VKPipelinePool::get_or_create_compute_pipeline(const VKComputeInfo &compute_info,
                                                          const bool is_static_shader,
                                                          VkPipeline vk_pipeline_base,
                                                          StringRefNull name)
{
  bool created = false;
  VkPipelineCache vk_pipeline_cache = is_static_shader ? vk_pipeline_cache_static_ :
                                                         vk_pipeline_cache_non_static_;
  VkPipeline pipeline = compute_.get_or_create(
      compute_info, vk_pipeline_cache, vk_pipeline_base, name, created);
  if (created && pipeline != VK_NULL_HANDLE) {
    note_pipeline_created(is_static_shader);
  }
  return pipeline;
}

template<>
VkPipeline VKPipelineMap<VKComputeInfo>::create(const VKComputeInfo &compute_info,
                                                VkPipelineCache vk_pipeline_cache,
                                                VkPipeline vk_pipeline_base,
                                                StringRefNull name)
{
  /* Building compute pipeline create info */
  const bool do_specialization_constants = !compute_info.specialization_constants.is_empty();
  VkComputePipelineCreateInfo vk_compute_pipeline_create_info = {
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      nullptr,
      0,
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       nullptr,
       0,
       VK_SHADER_STAGE_COMPUTE_BIT,
       compute_info.vk_shader_module,
       "main",
       nullptr},
      compute_info.vk_pipeline_layout,
      vk_pipeline_base,
      0};

  /* Specialization constants */
  VkSpecializationInfo vk_specialization_info;
  Array<VkSpecializationMapEntry> vk_specialization_map_entries(
      compute_info.specialization_constants.size());
  if (do_specialization_constants) {
    vk_compute_pipeline_create_info.stage.pSpecializationInfo = &vk_specialization_info;
    for (uint32_t index : IndexRange(compute_info.specialization_constants.size())) {
      vk_specialization_map_entries[index] = {
          index, uint32_t(index * sizeof(uint32_t)), sizeof(uint32_t)};
    }
    vk_specialization_info = {uint32_t(vk_specialization_map_entries.size()),
                              vk_specialization_map_entries.data(),
                              compute_info.specialization_constants.size() * sizeof(uint32_t),
                              compute_info.specialization_constants.data()};
  }

  /* Create pipeline. */
  VKBackend &backend = VKBackend::get();
  VKDevice &device = backend.device;

  double start_time = BLI_time_now_seconds();
  VkPipeline pipeline = VK_NULL_HANDLE;
  device.functions.vkCreateComputePipelines(device.vk_handle(),
                                            vk_pipeline_cache,
                                            1,
                                            &vk_compute_pipeline_create_info,
                                            nullptr,
                                            &pipeline);
  double end_time = BLI_time_now_seconds();
  const double compile_ms = (end_time - start_time) * 1000.0;
  gpu::compile_telemetry::record_pso_compile(name.c_str(), compile_ms);
  debug::object_label(pipeline, name);
  CLOG_DEBUG(&LOG, "Compiled compute pipeline %s in %fms ", name.c_str(), compile_ms);

  return pipeline;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Graphics pipelines
 * \{ */

VkPipeline VKPipelinePool::get_or_create_graphics_pipeline(const VKGraphicsInfo &graphics_info,
                                                           const bool is_static_shader,
                                                           VkPipeline vk_pipeline_base,
                                                           StringRefNull name,
                                                           bool &r_created)
{
  BLI_assert_msg(
      graphics_info.shaders.state == graphics_info.fragment_out.state,
      "VKGraphicsInfo.shader.state and VKGraphicsInfo.fragment_out.state should be identical, "
      "otherwise an incorrect fragment output library will be linked.");
  VkPipelineCache vk_pipeline_cache = is_static_shader ? vk_pipeline_cache_static_ :
                                                         vk_pipeline_cache_non_static_;
  VkPipeline pipeline = graphics_.get_or_create(
      graphics_info, vk_pipeline_cache, vk_pipeline_base, name, r_created);
  if (r_created && pipeline != VK_NULL_HANDLE) {
    note_pipeline_created(is_static_shader);
  }
  return pipeline;
}

static VkPipeline create_graphics_pipeline_no_libs(const VKGraphicsInfo &graphics_info,
                                                   VkPipelineCache vk_pipeline_cache,
                                                   VkPipeline vk_pipeline_base,
                                                   StringRefNull name)
{
  VKDevice &device = VKBackend::get().device;
  VKGraphicsPipelineCreateInfoBuilder builder(device);
  builder.build_full(device, graphics_info, vk_pipeline_base);

  /* Build pipeline. */
  VkPipeline pipeline = VK_NULL_HANDLE;
  double start_time = BLI_time_now_seconds();
  const VkResult result = device.functions.vkCreateGraphicsPipelines(
      device.vk_handle(),
      vk_pipeline_cache,
      1,
      &builder.vk_graphics_pipeline_create_info,
      nullptr,
      &pipeline);
  if (result != VK_SUCCESS) {
    CLOG_ERROR(&LOG, "Could not create graphics pipeline %s: %s", name.c_str(), to_string(result));
    return VK_NULL_HANDLE;
  }
  double end_time = BLI_time_now_seconds();
  const double compile_ms = (end_time - start_time) * 1000.0;
  gpu::compile_telemetry::record_pso_compile(name.c_str(), compile_ms);
  debug::object_label(pipeline, name);
  CLOG_DEBUG(&LOG, "Compiled graphics pipeline %s in %fms ", name.c_str(), compile_ms);
  return pipeline;
}

static VkPipeline create_graphics_pipeline_libs(const VKGraphicsInfo &graphics_info,
                                                VkPipelineCache vk_pipeline_cache,
                                                VkPipeline vk_pipeline_base,
                                                StringRefNull name)
{
  double start_time = BLI_time_now_seconds();
  VKDevice &device = VKBackend::get().device;
  const bool is_static_shader = device.pipelines.is_static_pipeline_cache(vk_pipeline_cache);

  VkPipeline vertex_input_lib = device.pipelines.get_or_create_vertex_input_lib(
      graphics_info.vertex_in);
  VkPipeline shaders_lib = device.pipelines.get_or_create_shaders_lib(graphics_info.shaders,
                                                                      is_static_shader);
  VkPipeline fragment_output_lib = device.pipelines.get_or_create_fragment_output_lib(
      graphics_info.fragment_out);
  if (vertex_input_lib == VK_NULL_HANDLE || shaders_lib == VK_NULL_HANDLE ||
      fragment_output_lib == VK_NULL_HANDLE)
  {
    return VK_NULL_HANDLE;
  }

  std::array<VkPipeline, 3> pipeline_libraries = {
      vertex_input_lib, shaders_lib, fragment_output_lib};

  /* Linking */
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkPipelineLibraryCreateInfoKHR vk_pipeline_library_create_info = {
      VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
      nullptr,
      uint32_t(pipeline_libraries.size()),
      pipeline_libraries.data()};
  const bool use_lto = VKGraphicsPipelineCreateInfoBuilder::use_link_time_optimization(device);
  VkGraphicsPipelineCreateInfo linking_pipeline_create_info = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      &vk_pipeline_library_create_info,
      use_lto ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : VkPipelineCreateFlags(0),
      0,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      graphics_info.shaders.vk_pipeline_layout,
      VK_NULL_HANDLE,
      0,
      vk_pipeline_base,
      0};
  double start_link_time = BLI_time_now_seconds();
  const VkResult result = device.functions.vkCreateGraphicsPipelines(
      device.vk_handle(), vk_pipeline_cache, 1, &linking_pipeline_create_info, nullptr, &pipeline);
  if (result != VK_SUCCESS) {
    CLOG_DEBUG(&LOG, "Could not link graphics pipeline %s: %s", name.c_str(), to_string(result));
    return VK_NULL_HANDLE;
  }
  double end_time = BLI_time_now_seconds();
  const double compile_ms = (end_time - start_time) * 1000.0;
  gpu::compile_telemetry::record_pso_compile(name.c_str(), compile_ms);
  debug::object_label(pipeline, name);
  CLOG_TRACE(&LOG,
             "Linking graphics pipeline %s in %fms ",
             name.c_str(),
             (end_time - start_link_time) * 1000.0);
  CLOG_DEBUG(&LOG, "Compiling graphics pipeline %s in %fms ", name.c_str(), compile_ms);
  return pipeline;
}

template<>
VkPipeline VKPipelineMap<VKGraphicsInfo>::create(const VKGraphicsInfo &graphics_info,
                                                 VkPipelineCache vk_pipeline_cache,
                                                 VkPipeline vk_pipeline_base,
                                                 StringRefNull name)
{
  VKDevice &device = VKBackend::get().device;
  const VKExtensions &extensions = device.extensions_get();
  if (extensions.graphics_pipeline_library) {
    if (const VkPipeline pipeline = create_graphics_pipeline_libs(
            graphics_info, vk_pipeline_cache, vk_pipeline_base, name))
    {
      return pipeline;
    }
    CLOG_DEBUG(&LOG, "Retrying graphics pipeline %s without libraries", name.c_str());
  }
  return create_graphics_pipeline_no_libs(
      graphics_info, vk_pipeline_cache, vk_pipeline_base, name);
}

std::string VKGraphicsInfo::pipeline_info_source() const
{
  std::stringstream result;
  result << "info.pipeline_state()\n";
  result << "  .primitive(";
  switch (vertex_in.vk_topology) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
      result << "GPU_PRIM_POINTS";
      break;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
      result << "GPU_PRIM_LINES";
      break;
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
      result << "GPU_PRIM_LINE_STRIP";
      break;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
      result << "GPU_PRIM_TRIS";
      break;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
      result << "GPU_PRIM_TRI_STRIP";
      break;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
      result << "GPU_PRIM_TRI_FAN";
      break;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
      result << "GPU_PRIM_LINES_ADJ";
      break;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
      result << "GPU_PRIM_TRIS_ADJ";
      break;
    default:
      BLI_assert_unreachable();
  };
  result << ")\n";
  result << "  .state(";
  /* Write mask */
  Vector<std::string> write_masks;
  if (fragment_out.state.write_mask & GPU_WRITE_COLOR) {
    if ((fragment_out.state.write_mask & GPU_WRITE_COLOR) == GPU_WRITE_COLOR) {
      write_masks.append("GPU_WRITE_COLOR");
    }
    else {
      if (fragment_out.state.write_mask & GPU_WRITE_RED) {
        write_masks.append("GPU_WRITE_RED");
      }
      if (fragment_out.state.write_mask & GPU_WRITE_GREEN) {
        write_masks.append("GPU_WRITE_GREEN");
      }
      if (fragment_out.state.write_mask & GPU_WRITE_BLUE) {
        write_masks.append("GPU_WRITE_BLUE");
      }
      if (fragment_out.state.write_mask & GPU_WRITE_ALPHA) {
        write_masks.append("GPU_WRITE_ALPHA");
      }
    }
  }
  if (fragment_out.state.write_mask & GPU_WRITE_DEPTH) {
    write_masks.append("GPU_WRITE_DEPTH");
  }
  if (fragment_out.state.write_mask & GPU_WRITE_STENCIL) {
    write_masks.append("GPU_WRITE_STENCIL");
  }
  if (write_masks.is_empty()) {
    write_masks.append("GPU_WRITE_NONE");
  }
  for (const std::string &write_mask : write_masks) {
    result << write_mask;
    if (&write_mask != &write_masks.last()) {
      result << " | ";
    }
  }
  /* Blending mode */
  result << ",\n         ";
  switch (fragment_out.state.blend) {
    case GPU_BLEND_NONE:
      result << "GPU_BLEND_NONE";
      break;
    case GPU_BLEND_ALPHA:
      result << "GPU_BLEND_ALPHA";
      break;
    case GPU_BLEND_ALPHA_PREMULT:
      result << "GPU_BLEND_ALPHA_PREMULT";
      break;
    case GPU_BLEND_ADDITIVE:
      result << "GPU_BLEND_ADDITIVE";
      break;
    case GPU_BLEND_ADDITIVE_PREMULT:
      result << "GPU_BLEND_ADDITIVE_PREMULT";
      break;
    case GPU_BLEND_MULTIPLY:
      result << "GPU_BLEND_MULTIPLY";
      break;
    case GPU_BLEND_SUBTRACT:
      result << "GPU_BLEND_SUBTRACT";
      break;
    case GPU_BLEND_INVERT:
      result << "GPU_BLEND_INVERT";
      break;
    case GPU_BLEND_MIN:
      result << "GPU_BLEND_MIN";
      break;
    case GPU_BLEND_MAX:
      result << "GPU_BLEND_MAX";
      break;
    case GPU_BLEND_OIT:
      result << "GPU_BLEND_OIT";
      break;
    case GPU_BLEND_BACKGROUND:
      result << "GPU_BLEND_BACKGROUND";
      break;
    case GPU_BLEND_CUSTOM:
      result << "GPU_BLEND_CUSTOM";
      break;
    case GPU_BLEND_ALPHA_UNDER_PREMUL:
      result << "GPU_BLEND_ALPHA_UNDER_PREMUL";
      break;
    case GPU_BLEND_OVERLAY_MASK_FROM_ALPHA:
      result << "GPU_BLEND_OVERLAY_MASK_FROM_ALPHA";
      break;
    case GPU_BLEND_TRANSPARENCY:
      result << "GPU_BLEND_TRANSPARENCY";
      break;
    default:
      BLI_assert_unreachable();
  }
  /* Culling test */
  result << ",\n         ";
  switch (shaders.state.culling_test) {
    case GPU_CULL_NONE:
      result << "GPU_CULL_NONE";
      break;
    case GPU_CULL_FRONT:
      result << "GPU_CULL_FRONT";
      break;
    case GPU_CULL_BACK:
      result << "GPU_CULL_BACK";
      break;
    default:
      BLI_assert_unreachable();
  }
  /* Depth test */
  result << ",\n         ";
  switch (shaders.state.depth_test) {
    case GPU_DEPTH_NONE:
      result << "GPU_DEPTH_NONE";
      break;
    case GPU_DEPTH_LESS:
      result << "GPU_DEPTH_LESS";
      break;
    case GPU_DEPTH_LESS_EQUAL:
      result << "GPU_DEPTH_LESS_EQUAL";
      break;
    case GPU_DEPTH_EQUAL:
      result << "GPU_DEPTH_EQUAL";
      break;
    case GPU_DEPTH_GREATER:
      result << "GPU_DEPTH_GREATER";
      break;
    case GPU_DEPTH_GREATER_EQUAL:
      result << "GPU_DEPTH_GREATER_EQUAL";
      break;
    case GPU_DEPTH_NOT_EQUAL:
      result << "GPU_DEPTH_NOT_EQUAL";
      break;
    case GPU_DEPTH_ALWAYS:
      result << "GPU_DEPTH_ALWAYS";
      break;
    case GPU_DEPTH_NEVER:
      result << "GPU_DEPTH_NEVER";
      break;
    default:
      BLI_assert_unreachable();
  }
  /* Stencil test */
  result << ",\n         ";
  switch (shaders.state.stencil_test) {
    case GPU_STENCIL_NONE:
      result << "GPU_STENCIL_NONE";
      break;
    case GPU_STENCIL_ALWAYS:
      result << "GPU_STENCIL_ALWAYS";
      break;
    case GPU_STENCIL_NEVER:
      result << "GPU_STENCIL_NEVER";
      break;
    case GPU_STENCIL_EQUAL:
      result << "GPU_STENCIL_EQUAL";
      break;
    case GPU_STENCIL_NEQUAL:
      result << "GPU_STENCIL_NEQUAL";
      break;
    case GPU_STENCIL_LESS:
      result << "GPU_STENCIL_LESS";
      break;
    case GPU_STENCIL_LEQUAL:
      result << "GPU_STENCIL_LEQUAL";
      break;
    case GPU_STENCIL_GREATER:
      result << "GPU_STENCIL_GREATER";
      break;
    case GPU_STENCIL_GEQUAL:
      result << "GPU_STENCIL_GEQUAL";
      break;
    default:
      BLI_assert_unreachable();
  }
  /* Stencil operation */
  result << ",\n         ";
  gpu_stencil_op_to_string(result, GPUStencilOp(shaders.state.stencil_op));
  /* Provoking vertex */
  result << ",\n         ";
  switch (shaders.state.provoking_vert) {
    case GPU_VERTEX_FIRST:
      result << "GPU_VERTEX_FIRST";
      break;
    case GPU_VERTEX_LAST:
      result << "GPU_VERTEX_LAST";
      break;
    default:
      BLI_assert_unreachable();
  }
  result << ")\n";
  /* viewports */
  result << "  .viewports(" << shaders.viewport_count << ")\n";
  /* Depth format */
  if (fragment_out.depth_attachment_format != VK_FORMAT_UNDEFINED) {
    result << "  .depth_format(gpu::TextureTargetFormat::"
           << to_gpu_format_string(fragment_out.depth_attachment_format) << ")\n";
  }
  /* Stencil format */
  if (fragment_out.stencil_attachment_format != VK_FORMAT_UNDEFINED) {
    result << "  .stencil_format(gpu::TextureTargetFormat::"
           << to_gpu_format_string(fragment_out.stencil_attachment_format) << ")\n";
  }
  /* Color formats */
  for (const VkFormat format : fragment_out.color_attachment_formats) {
    result << "  .color_format(gpu::TextureTargetFormat::" << to_gpu_format_string(format)
           << ")\n";
  }
  result << ";";
  return result.str();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Vertex input library
 * \{ */

VkPipeline VKPipelinePool::get_or_create_vertex_input_lib(
    const VKGraphicsInfo::VertexIn &vertex_input_info)
{
  bool created = false;
  VkPipeline pipeline = vertex_input_libs_.get_or_create(
      vertex_input_info, vk_pipeline_cache_static_, VK_NULL_HANDLE, "VertexInLib", created);
  if (created && pipeline != VK_NULL_HANDLE) {
    note_pipeline_created(true);
  }
  return pipeline;
}

template<>
VkPipeline VKPipelineMap<VKGraphicsInfo::VertexIn>::create(
    const VKGraphicsInfo::VertexIn &vertex_input_info,
    VkPipelineCache vk_pipeline_cache,
    VkPipeline vk_pipeline_base,
    StringRefNull name)
{
  VKDevice &device = VKBackend::get().device;
  VKGraphicsPipelineCreateInfoBuilder builder(device);
  builder.build_vertex_input_lib(device, vertex_input_info, vk_pipeline_base);

  /* Build pipeline. */
  VkPipeline pipeline = VK_NULL_HANDLE;
  double start_time = BLI_time_now_seconds();
  device.functions.vkCreateGraphicsPipelines(device.vk_handle(),
                                             vk_pipeline_cache,
                                             1,
                                             &builder.vk_graphics_pipeline_create_info,
                                             nullptr,
                                             &pipeline);
  double end_time = BLI_time_now_seconds();
  debug::object_label(pipeline, name);
  CLOG_TRACE(&LOG, "Compiled vertex input library in %fms ", (end_time - start_time) * 1000.0);
  return pipeline;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shaders library
 * \{ */

VkPipeline VKPipelinePool::get_or_create_shaders_lib(const VKGraphicsInfo::Shaders &shaders_info,
                                                   const bool is_static_shader)
{
  bool created = false;
  VkPipelineCache vk_pipeline_cache = is_static_shader ? vk_pipeline_cache_static_ :
                                                         vk_pipeline_cache_non_static_;
  VkPipeline pipeline = shaders_libs_.get_or_create(
      shaders_info, vk_pipeline_cache, VK_NULL_HANDLE, "ShadersLib", created);
  if (created && pipeline != VK_NULL_HANDLE) {
    note_pipeline_created(is_static_shader);
  }
  return pipeline;
}

template<>
VkPipeline VKPipelineMap<VKGraphicsInfo::Shaders>::create(
    const VKGraphicsInfo::Shaders &shaders_info,
    VkPipelineCache vk_pipeline_cache,
    VkPipeline vk_pipeline_base,
    StringRefNull name)
{
  VKDevice &device = VKBackend::get().device;
  const VKExtensions &extensions = device.extensions_get();
  const VKWorkarounds &workarounds = device.workarounds_get();
  VKGraphicsPipelineCreateInfoBuilder builder(device);
  builder.build_shaders_lib(shaders_info, extensions, workarounds, vk_pipeline_base);

  /* Build pipeline. */
  VkPipeline pipeline = VK_NULL_HANDLE;
  double start_time = BLI_time_now_seconds();
  const VkResult result = device.functions.vkCreateGraphicsPipelines(
      device.vk_handle(),
      vk_pipeline_cache,
      1,
      &builder.vk_graphics_pipeline_create_info,
      nullptr,
      &pipeline);
  if (result != VK_SUCCESS) {
    CLOG_DEBUG(&LOG, "Could not create graphics shader library: %s", to_string(result));
    return VK_NULL_HANDLE;
  }
  double end_time = BLI_time_now_seconds();
  debug::object_label(pipeline, name);
  CLOG_TRACE(&LOG, "Compiled shaders library in %fms ", (end_time - start_time) * 1000.0);
  return pipeline;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Fragment output library
 * \{ */

VkPipeline VKPipelinePool::get_or_create_fragment_output_lib(
    const VKGraphicsInfo::FragmentOut &fragment_output_info)
{
  bool created = false;
  VkPipeline pipeline = fragment_output_libs_.get_or_create(
      fragment_output_info, vk_pipeline_cache_static_, VK_NULL_HANDLE, "FragmentOutLib", created);
  if (created && pipeline != VK_NULL_HANDLE) {
    note_pipeline_created(true);
  }
  return pipeline;
}

template<>
VkPipeline VKPipelineMap<VKGraphicsInfo::FragmentOut>::create(
    const VKGraphicsInfo::FragmentOut &fragment_output_info,
    VkPipelineCache vk_pipeline_cache,
    VkPipeline vk_pipeline_base,
    StringRefNull name)
{
  VKDevice &device = VKBackend::get().device;
  VKGraphicsPipelineCreateInfoBuilder builder(device);
  builder.build_fragment_output_lib(fragment_output_info, vk_pipeline_base);

  /* Build pipeline. */
  VkPipeline pipeline = VK_NULL_HANDLE;
  double start_time = BLI_time_now_seconds();
  device.functions.vkCreateGraphicsPipelines(device.vk_handle(),
                                             vk_pipeline_cache,
                                             1,
                                             &builder.vk_graphics_pipeline_create_info,
                                             nullptr,
                                             &pipeline);
  double end_time = BLI_time_now_seconds();
  debug::object_label(pipeline, name);
  CLOG_TRACE(&LOG, "Compiled fragment output library in %fms ", (end_time - start_time) * 1000.0);
  return pipeline;
}

/** \} */

void VKPipelinePool::discard(VKDiscardPool &discard_pool, VkPipelineLayout vk_pipeline_layout)
{
  graphics_.discard(discard_pool, vk_pipeline_layout);
  compute_.discard(discard_pool, vk_pipeline_layout);
  shaders_libs_.discard(discard_pool, vk_pipeline_layout);
  /* vertex_input_libs_ and fragment_output_libs_ are NOT dependent on vk_pipeline_layout. */
}

void VKPipelinePool::free_data(const VKDevice &device)
{
  {
    std::lock_guard lock(checkpoint_mutex_);
    checkpoint_stop_ = true;
  }
  checkpoint_cv_.notify_all();
  if (checkpoint_thread_.joinable()) {
    checkpoint_thread_.join();
  }

  const VkDevice vk_device = device.vk_handle();

  graphics_.free_data(vk_device, device.functions);
  compute_.free_data(vk_device, device.functions);
  vertex_input_libs_.free_data(vk_device, device.functions);
  shaders_libs_.free_data(vk_device, device.functions);
  fragment_output_libs_.free_data(vk_device, device.functions);

  device.functions.vkDestroyPipelineCache(device.vk_handle(), vk_pipeline_cache_static_, nullptr);
  device.functions.vkDestroyPipelineCache(
      device.vk_handle(), vk_pipeline_cache_non_static_, nullptr);
  vk_pipeline_cache_static_ = VK_NULL_HANDLE;
  vk_pipeline_cache_non_static_ = VK_NULL_HANDLE;
}

/* -------------------------------------------------------------------- */
/** \name Persistent cache
 * \{ */

#ifdef WITH_BUILDINFO
struct VKPipelineCachePrefixHeader {
  /* `BC` stands for "Blender Cache" + 2 bytes for file versioning. */
  uint32_t magic = 0xBC01;
  uint32_t blender_version = BLENDER_VERSION;
  uint32_t blender_version_patch = BLENDER_VERSION_PATCH;
  char commit_hash[8];
  uint32_t data_size;
  uint32_t vendor_id;
  uint32_t device_id;
  uint32_t driver_version;
  uint8_t pipeline_cache_uuid[VK_UUID_SIZE];
  uint32_t checksum = 0;

  bool operator==(const VKPipelineCachePrefixHeader &) const = default;

  VKPipelineCachePrefixHeader()
  {
    const VKDevice &device = VKBackend::get().device;
    data_size = 0;
    const VkPhysicalDeviceProperties &properties = device.physical_device_properties_get();
    vendor_id = properties.vendorID;
    device_id = properties.deviceID;
    driver_version = properties.driverVersion;
    memcpy(&pipeline_cache_uuid, &properties.pipelineCacheUUID, VK_UUID_SIZE);

    memset(commit_hash, 0, sizeof(commit_hash));
    STRNCPY(commit_hash, build_hash);
  }
};

/* Dynamic material graphs can accumulate indefinitely across projects. Let Vulkan serialize a
 * valid subset when the cache grows beyond the disk budget. */
static constexpr size_t pipeline_cache_limit = 256 * 1024 * 1024;

static std::string pipeline_cache_filepath_get(const char *filename)
{
  char tmp_dir_buffer[FILE_MAX];
  BKE_appdir_folder_caches(tmp_dir_buffer, sizeof(tmp_dir_buffer));
  const std::string cache_dir = std::string(tmp_dir_buffer) + "vk-pipeline-cache" + SEP_STR;
  BLI_dir_create_recursive(cache_dir.c_str());
  return cache_dir + filename;
}

static VkPipelineCache load_pipeline_cache(VKDevice &device, const char *filename)
{
  const std::string path = pipeline_cache_filepath_get(filename);
  fstream file(path, std::ios::binary | std::ios::in | std::ios::ate);
  VKPipelineCachePrefixHeader header;
  const std::streamsize file_size = file.tellg();
  if (file_size < std::streamsize(sizeof(header) + sizeof(VkPipelineCacheHeaderVersionOne)) ||
      file_size > std::streamsize(sizeof(header) + pipeline_cache_limit) ||
      !file.seekg(0).read(reinterpret_cast<char *>(&header), sizeof(header)))
  {
    return VK_NULL_HANDLE;
  }
  VKPipelineCachePrefixHeader expected;
  expected.data_size = uint32_t(file_size - sizeof(header));
  expected.checksum = header.checksum;
  /* A pipeline cache is a driver lookup table, not a serialized Blender program. Vulkan
   * keys each entry by the actual shader modules, layout and pipeline state. Retain the
   * producer revision for diagnostics, but do not invalidate every material after an
   * unrelated source commit. The device, driver, UUID, format and checksum still match. */
  memcpy(expected.commit_hash, header.commit_hash, sizeof(header.commit_hash));
  if (header != expected) {
    CLOG_DEBUG(&LOG, "Ignoring incompatible pipeline cache [%s].", path.c_str());
    return VK_NULL_HANDLE;
  }
  Vector<uchar> data(header.data_size);
  if (!file.read(reinterpret_cast<char *>(data.data()), header.data_size) ||
      BLI_hash_mm3(data.data(), header.data_size, 0) != header.checksum)
  {
    CLOG_DEBUG(&LOG, "Ignoring corrupt pipeline cache [%s].", path.c_str());
    return VK_NULL_HANDLE;
  }

  VkPipelineCacheCreateInfo info = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
  info.initialDataSize = header.data_size;
  info.pInitialData = data.data();
  VkPipelineCache cache = VK_NULL_HANDLE;
  if (device.functions.vkCreatePipelineCache(device.vk_handle(), &info, nullptr, &cache) !=
      VK_SUCCESS)
  {
    return VK_NULL_HANDLE;
  }
  CLOG_INFO(&LOG, "Initialized pipeline cache from disk [%s].", path.c_str());
  return cache;
}

static void save_pipeline_cache(VKDevice &device, VkPipelineCache cache, const char *filename)
{
  size_t size = 0;
  if (cache == VK_NULL_HANDLE ||
      device.functions.vkGetPipelineCacheData(device.vk_handle(), cache, &size, nullptr) !=
          VK_SUCCESS ||
      size <= sizeof(VkPipelineCacheHeaderVersionOne))
  {
    return;
  }
  size = std::min(size, pipeline_cache_limit);
  VKPipelineCachePrefixHeader header;
  Vector<uchar> bytes(sizeof(header) + size);
  uchar *data = bytes.data() + sizeof(header);
  const VkResult result = device.functions.vkGetPipelineCacheData(
      device.vk_handle(), cache, &size, data);
  if (!ELEM(result, VK_SUCCESS, VK_INCOMPLETE) || size <= sizeof(VkPipelineCacheHeaderVersionOne))
  {
    return;
  }
  header.data_size = uint32_t(size);
  header.checksum = BLI_hash_mm3(data, size, 0);
  memcpy(bytes.data(), &header, sizeof(header));
  const std::string path = pipeline_cache_filepath_get(filename);
  if (!VKShaderCompiler::write_cache_file(
          path, reinterpret_cast<const char *>(bytes.data()), sizeof(header) + size))
  {
    CLOG_DEBUG(&LOG, "Could not write pipeline cache [%s].", path.c_str());
  }
}
#endif

void VKPipelinePool::init()
{
  VKDevice &device = VKBackend::get().device;
  const auto create_cache = [&](const char *filename) -> VkPipelineCache {
#ifdef WITH_BUILDINFO
    if (!(G.debug & G_DEBUG_GPU)) {
      if (VkPipelineCache cache = load_pipeline_cache(device, filename)) {
        return cache;
      }
    }
#else
    UNUSED_VARS(filename);
#endif
    VkPipelineCacheCreateInfo info = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (device.functions.vkCreatePipelineCache(device.vk_handle(), &info, nullptr, &cache) !=
        VK_SUCCESS)
    {
      CLOG_ERROR(&LOG, "Could not create Vulkan pipeline cache.");
      return VK_NULL_HANDLE;
    }
    return cache;
  };
  vk_pipeline_cache_static_ = create_cache("static.bin");
  vk_pipeline_cache_non_static_ = create_cache("dynamic.bin");
  debug::object_label(vk_pipeline_cache_static_, "VkPipelineCache.Static");
  debug::object_label(vk_pipeline_cache_non_static_, "VkPipelineCache.Dynamic");

#ifdef WITH_BUILDINFO
  if (!(G.debug & G_DEBUG_GPU)) {
    std::lock_guard lock(checkpoint_mutex_);
    checkpoint_stop_ = false;
    checkpoint_pending_static_ = false;
    checkpoint_pending_dynamic_ = false;
    checkpoint_dirty_count_ = 0;
    checkpoint_thread_ = std::thread([this]() { checkpoint_worker(); });
  }
#endif
}

void VKPipelinePool::note_pipeline_created(const bool is_static_shader)
{
#ifdef WITH_BUILDINFO
  if (G.debug & G_DEBUG_GPU) {
    return;
  }
  {
    std::lock_guard lock(checkpoint_mutex_);
    if (checkpoint_stop_) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!checkpoint_pending_static_ && !checkpoint_pending_dynamic_) {
      checkpoint_first_dirty_ = now;
    }
    checkpoint_last_activity_ = now;
    if (is_static_shader) {
      checkpoint_pending_static_ = true;
    }
    else {
      checkpoint_pending_dynamic_ = true;
    }
    checkpoint_dirty_count_++;
  }
  checkpoint_cv_.notify_one();
#else
  UNUSED_VARS(is_static_shader);
#endif
}

void VKPipelinePool::checkpoint_worker()
{
#ifdef WITH_BUILDINFO
  constexpr auto kIdleDebounce = std::chrono::seconds(3);
  constexpr auto kMaxDirtyAge = std::chrono::seconds(15);
  constexpr auto kBurstMinInterval = std::chrono::seconds(5);
  constexpr uint32_t kBurstThreshold = 64;
  auto last_flush = std::chrono::steady_clock::now();

  while (true) {
    bool save_static = false;
    bool save_dynamic = false;
    {
      std::unique_lock lock(checkpoint_mutex_);
      checkpoint_cv_.wait(lock, [&]() {
        return checkpoint_stop_ || checkpoint_pending_static_ || checkpoint_pending_dynamic_;
      });
      if (checkpoint_stop_) {
        break;
      }

      while (!checkpoint_stop_) {
        const auto now = std::chrono::steady_clock::now();
        const auto idle_deadline = checkpoint_last_activity_ + kIdleDebounce;
        const auto max_deadline = checkpoint_first_dirty_ + kMaxDirtyAge;
        const bool burst_ready = (checkpoint_dirty_count_ >= kBurstThreshold) &&
                                 (now - last_flush >= kBurstMinInterval);
        const auto next_wake = std::min(idle_deadline, max_deadline);
        if (burst_ready || now >= next_wake) {
          save_static = checkpoint_pending_static_;
          save_dynamic = checkpoint_pending_dynamic_;
          checkpoint_pending_static_ = false;
          checkpoint_pending_dynamic_ = false;
          checkpoint_dirty_count_ = 0;
          break;
        }
        checkpoint_cv_.wait_until(lock, next_wake);
      }
      if (checkpoint_stop_) {
        break;
      }
    }

    if ((save_static || save_dynamic) && !(G.debug & G_DEBUG_GPU)) {
      std::lock_guard disk_lock(disk_write_mutex_);
      {
        std::lock_guard lock(checkpoint_mutex_);
        if (checkpoint_stop_) {
          break;
        }
      }
      VKDevice &device = VKBackend::get().device;
      if (device.vk_handle() != VK_NULL_HANDLE) {
        if (save_static) {
          save_pipeline_cache(device, vk_pipeline_cache_static_, "static.bin");
        }
        if (save_dynamic) {
          save_pipeline_cache(device, vk_pipeline_cache_non_static_, "dynamic.bin");
        }
      }
      last_flush = std::chrono::steady_clock::now();
    }
  }
#endif
}

void VKPipelinePool::write_to_disk()
{
#ifdef WITH_BUILDINFO
  if (!(G.debug & G_DEBUG_GPU)) {
    std::lock_guard disk_lock(disk_write_mutex_);
    {
      std::lock_guard lock(checkpoint_mutex_);
      checkpoint_pending_static_ = false;
      checkpoint_pending_dynamic_ = false;
      checkpoint_dirty_count_ = 0;
    }
    VKDevice &device = VKBackend::get().device;
    save_pipeline_cache(device, vk_pipeline_cache_static_, "static.bin");
    save_pipeline_cache(device, vk_pipeline_cache_non_static_, "dynamic.bin");
  }
#endif
}

/** \} */

}  // namespace gpu
}  // namespace blender
