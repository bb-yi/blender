/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "vk_rt_pipeline.hh"
#include "vk_backend.hh"
#include "vk_common.hh"
#include "vk_context.hh"
#include "vk_device.hh"
#include "vk_ray_tracing.hh"
#include "vk_storage_buffer.hh"
#include "vk_texture.hh"
#include "vk_uniform_buffer.hh"
#include "render_graph/nodes/vk_rt_dispatch_node.hh"

#include "BKE_appdir.hh"
#include "BLI_fileops.hh"
#include "BLI_path_utils.hh"
#include "BLI_time.hh"
#include "GPU_capabilities.hh"
#include "GPU_compile_telemetry.hh"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace blender::gpu {

namespace {
static constexpr uint32_t kMaxMatTextures = 256;

static uint32_t align_up_u32(uint32_t v, uint32_t align)
{
  return (v + align - 1u) & ~(align - 1u);
}

static VkShaderModule create_spv_module(VKDevice &device, Span<uint32_t> spv)
{
  if (spv.is_empty()) {
    return VK_NULL_HANDLE;
  }
  VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = size_t(spv.size()) * sizeof(uint32_t);
  ci.pCode = spv.data();
  VkShaderModule mod = VK_NULL_HANDLE;
  if (device.functions.vkCreateShaderModule(device.vk_handle(), &ci, nullptr, &mod) != VK_SUCCESS)
  {
    return VK_NULL_HANDLE;
  }
  return mod;
}

struct RTDispatchPayload {
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkDescriptorSet desc_set = VK_NULL_HANDLE;
  VkStridedDeviceAddressRegionKHR rgen = {};
  VkStridedDeviceAddressRegionKHR miss = {};
  VkStridedDeviceAddressRegionKHR hit = {};
  VkStridedDeviceAddressRegionKHR call = {};
  PFN_vkCmdTraceRaysKHR cmd_trace_rays = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t depth = 1;
  uint32_t wg_x = 8;
  uint32_t wg_y = 8;
  bool is_compute = false;
};

static void rt_record_commands(VkCommandBuffer vk_cmd, void *user_data)
{
  const RTDispatchPayload *p = static_cast<const RTDispatchPayload *>(user_data);
  const VolkDeviceTable &funcs = VKBackend::get().device.functions;
  const VkPipelineStageFlags dst_stage = p->is_compute ?
                                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT :
                                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;

  /* 确保之前的 Compute (sharc_resolve / gbuf_unpack) 及 TLAS 构建对追踪 Pass 可见 */
  VkMemoryBarrier pre_barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  pre_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_TRANSFER_WRITE_BIT |
                              VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  pre_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                              VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
  const VkPipelineStageFlags rt_stage = (p->cmd_trace_rays != nullptr) ?
                                            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR :
                                            0;
  funcs.vkCmdPipelineBarrier(
      vk_cmd,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
          VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | rt_stage,
      dst_stage,
      0,
      1,
      &pre_barrier,
      0,
      nullptr,
      0,
      nullptr);

  if (p->is_compute) {
    funcs.vkCmdBindPipeline(vk_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipeline);
    funcs.vkCmdBindDescriptorSets(
        vk_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->desc_set, 0, nullptr);
    const uint32_t wx = std::max(p->wg_x, 1u);
    const uint32_t wy = std::max(p->wg_y, 1u);
    funcs.vkCmdDispatch(vk_cmd,
                        (p->width + wx - 1u) / wx,
                        (p->height + wy - 1u) / wy,
                        std::max(1u, p->depth));
  }
  else {
    funcs.vkCmdBindPipeline(vk_cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, p->pipeline);
    funcs.vkCmdBindDescriptorSets(
        vk_cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, p->layout, 0, 1, &p->desc_set, 0, nullptr);
    p->cmd_trace_rays(vk_cmd, &p->rgen, &p->miss, &p->hit, &p->call, p->width, p->height, 1);
  }

  /* 确保写出的 SSBO (aux_buf / caustic_buf / sharc_buf) 对后续降噪与合成 Pass 可见 */
  VkMemoryBarrier post_barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  post_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  post_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  funcs.vkCmdPipelineBarrier(
      vk_cmd,
      dst_stage,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | rt_stage,
      0,
      1,
      &post_barrier,
      0,
      nullptr,
      0,
      nullptr);
}

static void rt_free_payload(void *user_data)
{
  delete static_cast<RTDispatchPayload *>(user_data);
}

struct RTLocalCacheHeader {
  uint32_t magic = 0x52545043u; /* 'RTPC' */
  uint32_t vendor_id = 0;
  uint32_t device_id = 0;
  uint32_t driver_version = 0;
  uint8_t uuid[VK_UUID_SIZE] = {};
  uint64_t spv_hash = 0;
  uint32_t data_size = 0;

  bool operator==(const RTLocalCacheHeader &) const = default;
};

static uint64_t hash_spv_words(Span<uint32_t> spv)
{
  uint64_t h = 14695981039346656037ULL;
  for (uint32_t w : spv) {
    h ^= uint64_t(w);
    h *= 1099511628211ULL;
  }
  return h;
}

static std::string rt_cache_path(const char *name)
{
  char buf[1024];
  BKE_appdir_folder_caches(buf, sizeof(buf));
  std::string dir = std::string(buf) + "vk-pipeline-cache" + SEP_STR;
  BLI_dir_create_recursive(dir.c_str());
  return dir + "pt_" + std::string(name ? name : "default") + ".bin";
}

static VkPipelineCache create_rt_pipeline_cache(VKDevice &device,
                                                const std::string &path,
                                                uint64_t spv_hash,
                                                size_t *r_initial_size = nullptr)
{
  const VkPhysicalDeviceProperties &props = device.physical_device_properties_get();
  RTLocalCacheHeader expected;
  expected.vendor_id = props.vendorID;
  expected.device_id = props.deviceID;
  expected.driver_version = props.driverVersion;
  std::memcpy(expected.uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
  expected.spv_hash = spv_hash;

  Vector<char> init_blob;
  if (BLI_exists(path.c_str())) {
    fstream f(path, std::ios::binary | std::ios::in | std::ios::ate);
    std::streamsize sz = f.tellg();
    if (sz > std::streamsize(sizeof(RTLocalCacheHeader))) {
      f.seekg(0, std::ios::beg);
      RTLocalCacheHeader read_hdr;
      f.read(reinterpret_cast<char *>(&read_hdr), sizeof(read_hdr));
      expected.data_size = read_hdr.data_size;
      /* The trailing alignment padding is not part of the pipeline cache key. */
      if (f && read_hdr == expected && read_hdr.data_size + sizeof(read_hdr) == size_t(sz)) {
        init_blob.resize(read_hdr.data_size);
        if (!f.read(init_blob.data(), read_hdr.data_size)) {
          init_blob.clear();
        }
      }
    }
  }

  VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
  ci.initialDataSize = init_blob.size();
  ci.pInitialData = init_blob.is_empty() ? nullptr : init_blob.data();
  VkPipelineCache cache = VK_NULL_HANDLE;
  if (device.functions.vkCreatePipelineCache(device.vk_handle(), &ci, nullptr, &cache) !=
      VK_SUCCESS)
  {
    return VK_NULL_HANDLE;
  }
  if (r_initial_size) {
    *r_initial_size = ci.initialDataSize;
  }
  return cache;
}

static void save_rt_pipeline_cache(VKDevice &device,
                                   VkPipelineCache cache,
                                   const std::string &path,
                                   uint64_t spv_hash)
{
  if (cache == VK_NULL_HANDLE) {
    return;
  }
  size_t sz = 0;
  if (device.functions.vkGetPipelineCacheData(device.vk_handle(), cache, &sz, nullptr) !=
          VK_SUCCESS ||
      sz == 0 || sz > UINT32_MAX)
  {
    return;
  }
  Vector<char> blob(sizeof(RTLocalCacheHeader) + sz);
  if (device.functions.vkGetPipelineCacheData(
          device.vk_handle(), cache, &sz, blob.data() + sizeof(RTLocalCacheHeader)) != VK_SUCCESS)
  {
    return;
  }

  const VkPhysicalDeviceProperties &props = device.physical_device_properties_get();
  RTLocalCacheHeader hdr;
  hdr.vendor_id = props.vendorID;
  hdr.device_id = props.deviceID;
  hdr.driver_version = props.driverVersion;
  std::memcpy(hdr.uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
  hdr.spv_hash = spv_hash;
  hdr.data_size = uint32_t(sz);

  std::memcpy(blob.data(), &hdr, sizeof(hdr));
  VKShaderCompiler::write_cache_file(path, blob.data(), sizeof(hdr) + sz);
}
}  // namespace

/** Only immutable objects can be shared by viewport and render contexts. No GPU context is
 * required to create or destroy these objects, including when a request is never consumed. */
struct VKRTProgram {
  VKDevice &device;
  const std::string name;
  const std::string cache_path;
  const Span<uint32_t> compute_spv;
  const Span<uint32_t> raygen_spv;
  const Span<uint32_t> miss_spv;
  const Span<uint32_t> closesthit_spv;
  const bool is_rt = false;
  PFN_vkCreateRayTracingPipelinesKHR pfn_create_rt = nullptr;
  uint64_t spv_hash = 0;
  AsyncCompilationHandle handle = 0;
  VkPipeline vk_pipeline = VK_NULL_HANDLE;
  VkPipelineLayout vk_pipeline_layout = VK_NULL_HANDLE;
  VkDescriptorSetLayout vk_desc_layout = VK_NULL_HANDLE;
  VkSampler vk_linear_sampler = VK_NULL_HANDLE;
  VkSampler vk_clamp_sampler = VK_NULL_HANDLE;
  Vector<VkDescriptorPoolSize> pool_sizes_per_page;
  static constexpr uint32_t kRTSetsPerPage = 32;

  VKRTProgram(VKDevice &device, const char *name, Span<uint32_t> spv)
      : device(device),
        name(name ? name : "default"),
        cache_path(rt_cache_path(name)),
        compute_spv(spv)
  {
  }

  VKRTProgram(VKDevice &device,
              const char *name,
              Span<uint32_t> raygen_spv,
              Span<uint32_t> miss_spv,
              Span<uint32_t> closesthit_spv,
              PFN_vkCreateRayTracingPipelinesKHR pfn_create_rt)
      : device(device),
        name(name ? name : "default"),
        cache_path(rt_cache_path(name)),
        raygen_spv(raygen_spv),
        miss_spv(miss_spv),
        closesthit_spv(closesthit_spv),
        is_rt(true),
        pfn_create_rt(pfn_create_rt)
  {
  }

  ~VKRTProgram()
  {
    VkDevice vk_dev = device.vk_handle();
    if (vk_dev == VK_NULL_HANDLE) {
      return;
    }
    if (device.is_initialized()) {
      VKDiscardPool &discard_pool = VKDiscardPool::discard_pool_get();
      if (vk_pipeline != VK_NULL_HANDLE) {
        discard_pool.discard_pipeline(vk_pipeline);
        vk_pipeline = VK_NULL_HANDLE;
      }
      if (vk_pipeline_layout != VK_NULL_HANDLE) {
        discard_pool.discard_pipeline_layout(vk_pipeline_layout);
        vk_pipeline_layout = VK_NULL_HANDLE;
      }
    }
    else {
      device.functions.vkDestroyPipeline(vk_dev, vk_pipeline, nullptr);
      device.functions.vkDestroyPipelineLayout(vk_dev, vk_pipeline_layout, nullptr);
    }
    device.functions.vkDestroyDescriptorSetLayout(vk_dev, vk_desc_layout, nullptr);
    device.functions.vkDestroySampler(vk_dev, vk_linear_sampler, nullptr);
    device.functions.vkDestroySampler(vk_dev, vk_clamp_sampler, nullptr);
  }

  bool init_layout(VkShaderStageFlags stage_flags);
  void compile_compute();
  void compile_rt();
};

bool VKRTProgram::init_layout(VkShaderStageFlags stage_flags)
{
  VkDevice vk_dev = device.vk_handle();

  /* 1. 线性重复采样器 + HDRI/LUT 边缘夹紧采样器 */
  VkSamplerCreateInfo samp_ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  samp_ci.magFilter = VK_FILTER_LINEAR;
  samp_ci.minFilter = VK_FILTER_LINEAR;
  samp_ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  samp_ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samp_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samp_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samp_ci.maxLod = 16.0f;
  if (device.functions.vkCreateSampler(vk_dev, &samp_ci, nullptr, &vk_linear_sampler) !=
      VK_SUCCESS)
  {
    return false;
  }
  samp_ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  samp_ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (device.functions.vkCreateSampler(vk_dev, &samp_ci, nullptr, &vk_clamp_sampler) != VK_SUCCESS)
  {
    return false;
  }

  /* SSBO bindings are shared with dispatch. The other bindings are TLAS, UBO, textures
   * and storage images. */
  Vector<VkDescriptorSetLayoutBinding> layout_bindings;
  auto add_b = [&](uint32_t b, VkDescriptorType t, uint32_t count = 1) {
    VkDescriptorSetLayoutBinding lb = {};
    lb.binding = b;
    lb.descriptorType = t;
    lb.descriptorCount = count;
    lb.stageFlags = stage_flags;
    layout_bindings.append(lb);
  };
  add_b(0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR);
  add_b(1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
  for (const uint32_t b : RTDispatchBindings::ssbo_bindings) {
    add_b(b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
  }
  for (uint32_t b = 16; b <= 23; b++) {
    add_b(b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
  }
  for (uint32_t b = 24; b <= 30; b++) {
    add_b(b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
  }
  for (uint32_t b = 44; b <= 47; b++) {
    add_b(b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
  }
  add_b(31, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxMatTextures);
  add_b(48, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
  for (uint32_t b = 38; b <= 43; b++) {
    add_b(b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
  }

  pool_sizes_per_page.clear();
  for (const VkDescriptorSetLayoutBinding &lb : layout_bindings) {
    bool merged = false;
    for (VkDescriptorPoolSize &ps : pool_sizes_per_page) {
      if (ps.type == lb.descriptorType) {
        ps.descriptorCount += lb.descriptorCount * kRTSetsPerPage;
        merged = true;
        break;
      }
    }
    if (!merged) {
      pool_sizes_per_page.append({lb.descriptorType, lb.descriptorCount * kRTSetsPerPage});
    }
  }

  VkDescriptorSetLayoutCreateInfo dsl_ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dsl_ci.bindingCount = uint32_t(layout_bindings.size());
  dsl_ci.pBindings = layout_bindings.data();
  if (device.functions.vkCreateDescriptorSetLayout(vk_dev, &dsl_ci, nullptr, &vk_desc_layout) !=
      VK_SUCCESS)
  {
    return false;
  }

  VkPipelineLayoutCreateInfo pl_ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl_ci.setLayoutCount = 1;
  pl_ci.pSetLayouts = &vk_desc_layout;
  return device.functions.vkCreatePipelineLayout(vk_dev, &pl_ci, nullptr, &vk_pipeline_layout) ==
         VK_SUCCESS;
}

void VKRTProgram::compile_compute()
{
  const double start = BLI_time_now_seconds();
  VkDevice vk_dev = device.vk_handle();

  if (!init_layout(VK_SHADER_STAGE_COMPUTE_BIT)) {
    return;
  }

  VkShaderModule mod_comp = create_spv_module(device, compute_spv);
  if (!mod_comp) {
    return;
  }

  VkComputePipelineCreateInfo cp_ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cp_ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 nullptr,
                 0,
                 VK_SHADER_STAGE_COMPUTE_BIT,
                 mod_comp,
                 "main",
                 nullptr};
  cp_ci.layout = vk_pipeline_layout;

  const uint64_t spv_h = hash_spv_words(compute_spv);
  this->spv_hash = spv_h;
  size_t initial_size = 0;
  VkPipelineCache cache = create_rt_pipeline_cache(device, cache_path, spv_h, &initial_size);
  const double compile_start = BLI_time_now_seconds();
  const VkResult res = device.functions.vkCreateComputePipelines(
      vk_dev, cache, 1, &cp_ci, nullptr, &vk_pipeline);
  const double compile_end = BLI_time_now_seconds();
  device.functions.vkDestroyShaderModule(vk_dev, mod_comp, nullptr);
  if (res == VK_SUCCESS) {
    save_rt_pipeline_cache(device, cache, cache_path, spv_h);
  }
  else {
    vk_pipeline = VK_NULL_HANDLE;
  }
  device.functions.vkDestroyPipelineCache(vk_dev, cache, nullptr);
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf(
        "PTDBG pipeline=%s cache_bytes=%zu prepare_ms=%.2f compile_ms=%.2f save_ms=%.2f "
        "result=%d\n",
        name.c_str(),
        initial_size,
        (compile_start - start) * 1000.0,
        (compile_end - compile_start) * 1000.0,
        (BLI_time_now_seconds() - compile_end) * 1000.0,
        int(res));
    fflush(stdout);
  }
}

void VKRTProgram::compile_rt()
{
  const double start = BLI_time_now_seconds();
  VkDevice vk_dev = device.vk_handle();

  if (!pfn_create_rt ||
      !init_layout(VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
                   VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR))
  {
    return;
  }

  VkShaderModule mod_rgen = create_spv_module(device, raygen_spv);
  VkShaderModule mod_miss = create_spv_module(device, miss_spv);
  VkShaderModule mod_chit = create_spv_module(device, closesthit_spv);
  if (!mod_rgen || !mod_miss || !mod_chit) {
    if (mod_rgen) {
      device.functions.vkDestroyShaderModule(vk_dev, mod_rgen, nullptr);
    }
    if (mod_miss) {
      device.functions.vkDestroyShaderModule(vk_dev, mod_miss, nullptr);
    }
    if (mod_chit) {
      device.functions.vkDestroyShaderModule(vk_dev, mod_chit, nullptr);
    }
    return;
  }

  VkPipelineShaderStageCreateInfo stages[3] = {};
  stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
               nullptr,
               0,
               VK_SHADER_STAGE_RAYGEN_BIT_KHR,
               mod_rgen,
               "main",
               nullptr};
  stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
               nullptr,
               0,
               VK_SHADER_STAGE_MISS_BIT_KHR,
               mod_miss,
               "main",
               nullptr};
  stages[2] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
               nullptr,
               0,
               VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
               mod_chit,
               "main",
               nullptr};

  VkRayTracingShaderGroupCreateInfoKHR groups[3] = {};
  for (int i = 0; i < 3; i++) {
    groups[i].sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    groups[i].generalShader = VK_SHADER_UNUSED_KHR;
    groups[i].closestHitShader = VK_SHADER_UNUSED_KHR;
    groups[i].anyHitShader = VK_SHADER_UNUSED_KHR;
    groups[i].intersectionShader = VK_SHADER_UNUSED_KHR;
  }
  groups[0].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
  groups[0].generalShader = 0;
  groups[1].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
  groups[1].generalShader = 1;
  groups[2].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
  groups[2].closestHitShader = 2;

  VkRayTracingPipelineCreateInfoKHR rtp_ci = {
      VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
  rtp_ci.stageCount = 3;
  rtp_ci.pStages = stages;
  rtp_ci.groupCount = 3;
  rtp_ci.pGroups = groups;
  rtp_ci.maxPipelineRayRecursionDepth = 1;
  rtp_ci.layout = vk_pipeline_layout;

  const uint64_t spv_h = hash_spv_words(raygen_spv) ^ (hash_spv_words(miss_spv) * 1315423911ULL) ^
                         (hash_spv_words(closesthit_spv) * 2654435761ULL);
  this->spv_hash = spv_h;
  size_t initial_size = 0;
  VkPipelineCache cache = create_rt_pipeline_cache(device, cache_path, spv_h, &initial_size);
  const double compile_start = BLI_time_now_seconds();
  const VkResult res = pfn_create_rt(
      vk_dev, VK_NULL_HANDLE, cache, 1, &rtp_ci, nullptr, &vk_pipeline);
  const double compile_end = BLI_time_now_seconds();
  device.functions.vkDestroyShaderModule(vk_dev, mod_rgen, nullptr);
  device.functions.vkDestroyShaderModule(vk_dev, mod_miss, nullptr);
  device.functions.vkDestroyShaderModule(vk_dev, mod_chit, nullptr);
  if (res == VK_SUCCESS) {
    save_rt_pipeline_cache(device, cache, cache_path, spv_h);
  }
  else {
    vk_pipeline = VK_NULL_HANDLE;
  }
  device.functions.vkDestroyPipelineCache(vk_dev, cache, nullptr);
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf(
        "PTDBG pipeline=%s cache_bytes=%zu prepare_ms=%.2f compile_ms=%.2f save_ms=%.2f "
        "result=%d\n",
        name.c_str(),
        initial_size,
        (compile_start - start) * 1000.0,
        (compile_end - compile_start) * 1000.0,
        (BLI_time_now_seconds() - compile_end) * 1000.0,
        int(res));
    fflush(stdout);
  }
}

std::shared_ptr<VKRTProgram> VKRTComputePipelineCache::acquire(const char *name,
                                                               Span<uint32_t> spv,
                                                               bool request_only)
{
  VKBackend &backend = VKBackend::get();
  ShaderCompiler &compiler = *backend.get_compiler();
  const std::string key_name = name ? name : "default";
  const uint64_t spv_h = request_only ? 0ULL : hash_spv_words(spv);
  std::shared_ptr<VKRTProgram> program;
  {
    std::lock_guard lock(mutex_);
    /* Only explicitly requested built-ins are retained by pointer. Their static address is stable
     * and avoids hashing megabytes of SPIR-V on every redraw. */
    for (const auto &entry : programs_) {
      if (entry->compute_spv.data() == spv.data() && entry->compute_spv.size() == spv.size() &&
          entry->name == key_name)
      {
        program = entry;
        break;
      }
    }
    if (!program && !request_only && spv_h != 0ULL) {
      for (const auto &entry : programs_) {
        if (entry->name == key_name && entry->spv_hash != 0ULL && entry->spv_hash == spv_h &&
            entry->vk_pipeline != VK_NULL_HANDLE)
        {
          program = entry;
          break;
        }
      }
    }
    if (!program && request_only) {
      program = std::make_shared<VKRTProgram>(backend.device, name, spv);
      programs_.append(program);
      program->handle = compiler.async_pipeline(
          [](void *data) { static_cast<VKRTProgram *>(data)->compile_compute(); },
          program.get(),
          CompilationPriority::High);
    }
  }

  if (!program) {
    /* Compile synchronously once, then retain in cache so subsequent animation frames and
     * viewports reuse the Vulkan compute pipeline instead of reloading/recompiling per Instance. */
    program = std::make_shared<VKRTProgram>(backend.device, name, spv);
    program->spv_hash = spv_h;
    program->compile_compute();
    if (program->vk_pipeline != VK_NULL_HANDLE) {
      std::lock_guard lock(mutex_);
      bool exists = false;
      for (const auto &entry : programs_) {
        if (entry->name == key_name &&
            ((entry->compute_spv.data() == spv.data() &&
              entry->compute_spv.size() == spv.size()) ||
             (spv_h != 0ULL && entry->spv_hash == spv_h)))
        {
          if (entry->vk_pipeline != VK_NULL_HANDLE) {
            program = entry;
            exists = true;
            break;
          }
        }
      }
      if (!exists) {
        programs_.append(program);
      }
    }
  }
  /* Wait outside the cache lock so a final render never blocks viewport polling. Keep the
   * completion handle until shutdown since multiple contexts can wait on the same work. */
  if (program->handle && !compiler.async_compilation_is_ready(program->handle, !request_only)) {
    return nullptr;
  }
  return program;
}

std::shared_ptr<VKRTProgram> VKRTComputePipelineCache::acquire_rt(
    const char *name,
    Span<uint32_t> raygen_spv,
    Span<uint32_t> miss_spv,
    Span<uint32_t> closesthit_spv,
    bool request_only)
{
  VKBackend &backend = VKBackend::get();
  VKDevice &device = backend.device;
  VkDevice vk_dev = device.vk_handle();
  PFN_vkCreateRayTracingPipelinesKHR pfn_create_rt =
      reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(
          vkGetDeviceProcAddr(vk_dev, "vkCreateRayTracingPipelinesKHR"));
  if (!pfn_create_rt) {
    return nullptr;
  }

  ShaderCompiler &compiler = *backend.get_compiler();
  const std::string key_name = name ? name : "default";
  const uint64_t spv_h = request_only ?
                             0ULL :
                             (hash_spv_words(raygen_spv) ^
                              (hash_spv_words(miss_spv) * 1315423911ULL) ^
                              (hash_spv_words(closesthit_spv) * 2654435761ULL));
  std::shared_ptr<VKRTProgram> program;
  {
    std::lock_guard lock(mutex_);
    for (const auto &entry : programs_) {
      if (entry->is_rt && entry->name == key_name &&
          entry->raygen_spv.data() == raygen_spv.data() &&
          entry->raygen_spv.size() == raygen_spv.size() &&
          entry->miss_spv.data() == miss_spv.data() &&
          entry->miss_spv.size() == miss_spv.size() &&
          entry->closesthit_spv.data() == closesthit_spv.data() &&
          entry->closesthit_spv.size() == closesthit_spv.size())
      {
        program = entry;
        break;
      }
    }
    if (!program && !request_only && spv_h != 0ULL) {
      for (const auto &entry : programs_) {
        if (entry->is_rt && entry->name == key_name && entry->spv_hash != 0ULL &&
            entry->spv_hash == spv_h && entry->vk_pipeline != VK_NULL_HANDLE)
        {
          program = entry;
          break;
        }
      }
    }
    if (!program && request_only) {
      program = std::make_shared<VKRTProgram>(
          device, name, raygen_spv, miss_spv, closesthit_spv, pfn_create_rt);
      programs_.append(program);
      program->handle = compiler.async_pipeline(
          [](void *data) { static_cast<VKRTProgram *>(data)->compile_rt(); },
          program.get(),
          CompilationPriority::High);
    }
  }

  if (!program) {
    program = std::make_shared<VKRTProgram>(
        device, name, raygen_spv, miss_spv, closesthit_spv, pfn_create_rt);
    program->spv_hash = spv_h;
    program->compile_rt();
    if (program->vk_pipeline != VK_NULL_HANDLE) {
      std::lock_guard lock(mutex_);
      bool exists = false;
      for (const auto &entry : programs_) {
        if (entry->is_rt && entry->name == key_name &&
            ((entry->raygen_spv.data() == raygen_spv.data() &&
              entry->raygen_spv.size() == raygen_spv.size() &&
              entry->miss_spv.data() == miss_spv.data() &&
              entry->miss_spv.size() == miss_spv.size() &&
              entry->closesthit_spv.data() == closesthit_spv.data() &&
              entry->closesthit_spv.size() == closesthit_spv.size()) ||
             (spv_h != 0ULL && entry->spv_hash == spv_h)))
        {
          if (entry->vk_pipeline != VK_NULL_HANDLE) {
            program = entry;
            exists = true;
            break;
          }
        }
      }
      if (!exists) {
        programs_.append(program);
      }
    }
  }
  if (program->handle && !compiler.async_compilation_is_ready(program->handle, !request_only)) {
    return nullptr;
  }
  return program;
}

void VKRTComputePipelineCache::free(ShaderCompiler &compiler)
{
  /* Cancel queued work and join running jobs before the compiler and Vulkan device go away. */
  for (const auto &program : programs_) {
    if (program->handle) {
      compiler.async_compilation_cancel(program->handle);
    }
  }
  programs_.clear();
}

VKRTPipeline::VKRTPipeline(const char *name, Span<uint32_t> compute_spv)
{
  if (!GPU_ray_query_support() || compute_spv.is_empty()) {
    return;
  }
  program_ = VKBackend::get().rt_compute_pipelines.acquire(name, compute_spv, false);
  is_compute_ = true;
  valid_ = program_ != nullptr && program_->vk_pipeline != VK_NULL_HANDLE;
}

/* ---- RT (ray tracing pipeline) 构造 ---- */
VKRTPipeline::VKRTPipeline(const char *name,
                           Span<uint32_t> raygen_spv,
                           Span<uint32_t> miss_spv,
                           Span<uint32_t> closesthit_spv)
{
  if (!GPU_rt_pipeline_support()) {
    return;
  }
  VKDevice &device = VKBackend::get().device;
  VkDevice vk_dev = device.vk_handle();

  pfn_create_rt_pipelines_ = reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(
      vkGetDeviceProcAddr(vk_dev, "vkCreateRayTracingPipelinesKHR"));
  pfn_get_group_handles_ = reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
      vkGetDeviceProcAddr(vk_dev, "vkGetRayTracingShaderGroupHandlesKHR"));
  pfn_cmd_trace_rays_ = reinterpret_cast<PFN_vkCmdTraceRaysKHR>(
      vkGetDeviceProcAddr(vk_dev, "vkCmdTraceRaysKHR"));
  if (!pfn_create_rt_pipelines_ || !pfn_get_group_handles_ || !pfn_cmd_trace_rays_) {
    return;
  }

  program_ = VKBackend::get().rt_compute_pipelines.acquire_rt(
      name, raygen_spv, miss_spv, closesthit_spv, false);
  if (!program_ || program_->vk_pipeline == VK_NULL_HANDLE) {
    return;
  }

  /* 5. 分配极简 SBT (< 1KB) */
  VkPhysicalDeviceRayTracingPipelinePropertiesKHR rt_props = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &rt_props};
  vkGetPhysicalDeviceProperties2(device.physical_device_get(), &p2);

  const uint32_t handle_size = rt_props.shaderGroupHandleSize;
  const uint32_t stride = align_up_u32(handle_size, rt_props.shaderGroupHandleAlignment);
  const uint32_t base_align = rt_props.shaderGroupBaseAlignment;
  const uint32_t miss_off = align_up_u32(stride, base_align);
  const uint32_t hit_off = align_up_u32(miss_off + stride, base_align);
  const uint32_t sbt_size = hit_off + stride;

  Vector<uint8_t> handles(3 * handle_size);
  pfn_get_group_handles_(vk_dev, program_->vk_pipeline, 0, 3, handles.size(), handles.data());

  Vector<uint8_t> sbt_cpu(sbt_size, 0);
  std::memcpy(sbt_cpu.data() + 0, handles.data() + 0 * handle_size, handle_size);
  std::memcpy(sbt_cpu.data() + miss_off, handles.data() + 1 * handle_size, handle_size);
  std::memcpy(sbt_cpu.data() + hit_off, handles.data() + 2 * handle_size, handle_size);

  sbt_buffer_.create(sbt_size,
                     VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR |
                         VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
                     1.0f,
                     false,
                     name);
  sbt_buffer_.update_immediately(sbt_cpu.data());

  const VkDeviceAddress sbt_addr = sbt_buffer_.device_address_get();
  raygen_region_ = {sbt_addr + 0, stride, stride};
  miss_region_ = {sbt_addr + miss_off, stride, stride};
  hit_region_ = {sbt_addr + hit_off, stride, stride};
  callable_region_ = {};
  valid_ = true;
}

VKRTPipeline::~VKRTPipeline()
{
  if (sbt_buffer_.is_allocated()) {
    /* Retire backing buffer via VKResourceStateTracker / VKDiscardPool without stalling. */
    sbt_buffer_.free();
  }
}

bool VKRTPipeline::dispatch(const RTDispatchBindings &b)
{
  if (b.width == 0 || b.height == 0) {
    return true;
  }
  if (!valid_ || !b.tlas || !b.pathtracing_data ||
      b.ssbos.size() > std::ssize(RTDispatchBindings::ssbo_bindings) || b.samplers.size() > 9 ||
      b.storage_images.size() > 11)
  {
    return false;
  }
  VKDevice &device = VKBackend::get().device;
  VKContext *context = VKContext::get();
  if (!context) {
    return false;
  }

  /* Allocate one immutable descriptor set per dispatch from the timeline-recycled RT pool page.
   * Never reuse a ring slot that may still be pending inside an unsubmitted RenderGraph. */
  const VkDescriptorSet dst_set = context->rt_descriptor_pools_get(
      VKRTProgram::kRTSetsPerPage, program_->pool_sizes_per_page).allocate(program_->vk_desc_layout);
  if (dst_set == VK_NULL_HANDLE) {
    fprintf(stderr, "VKRTPipeline::dispatch: failed to allocate RT descriptor set for '%s'\n",
            program_->name.c_str());
    return false;
  }

  /* 写入当前帧描述符与 RenderGraph 图像访问记录 */
  Vector<VkWriteDescriptorSet> writes;
  render_graph::VKResourceAccessInfo access_info;
  if (!is_compute_ && sbt_buffer_.is_allocated()) {
    access_info.buffers.append({sbt_buffer_.resource(), VK_ACCESS_SHADER_READ_BIT});
  }
  access_info.buffers.append(
      {unwrap(*b.tlas).vk_buffer(), VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR});
  VkAccelerationStructureKHR tlas_handle = unwrap(*b.tlas).vk_acceleration_structure();
  VkWriteDescriptorSetAccelerationStructureKHR as_write = {
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &tlas_handle};
  {
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.pNext = &as_write;
    w.dstSet = dst_set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes.append(w);
  }

  VKUniformBuffer *vk_ubo = static_cast<VKUniformBuffer *>(b.pathtracing_data);
  vk_ubo->ensure_updated();
  access_info.buffers.append({vk_ubo->resource(), VK_ACCESS_UNIFORM_READ_BIT});
  VkDescriptorBufferInfo ubo_info = {vk_ubo->vk_handle(), 0, vk_ubo->size_in_bytes()};
  {
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = dst_set;
    w.dstBinding = 1;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = &ubo_info;
    writes.append(w);
  }

  constexpr uint64_t kDefaultTraceRwMask = (1ULL << 6u) | (1ULL << 7u) | (1ULL << 9u) |
                                             (1ULL << 13u) | (1ULL << 15u) | (1ULL << 32u) |
                                             (1ULL << 49u) | (1ULL << 50u) | (1ULL << 51u) |
                                             (1ULL << 52u) | (1ULL << 53u) | (1ULL << 55u);
  const uint64_t rw_mask = (b.rw_ssbo_binding_mask != 0) ? b.rw_ssbo_binding_mask :
                                                           kDefaultTraceRwMask;
  Vector<VkDescriptorBufferInfo> ssbo_infos(b.ssbos.size());
  for (int i = 0; i < b.ssbos.size(); i++) {
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = dst_set;
    w.dstBinding = RTDispatchBindings::ssbo_bindings[i];
    const RTDispatchBindings::RTInlineBuffer *inline_buf = nullptr;
    for (const auto &ib : b.inline_ssbos) {
      if (ib.ssbo_index == uint32_t(i) && ib.data != nullptr && ib.size_in_bytes > 0) {
        inline_buf = &ib;
        break;
      }
    }
    if (inline_buf != nullptr) {
      const Span<uint8_t> bytes(static_cast<const uint8_t *>(inline_buf->data),
                                int64_t(inline_buf->size_in_bytes));
      const VKBufferWithOffset slice = context->rt_ssbo_upload_pool.append(bytes);
      if (slice.buffer.vk_handle == VK_NULL_HANDLE) {
        fprintf(stderr,
                "VKRTPipeline::dispatch: failed to allocate inline SSBO slice for '%s'\n",
                program_->name.c_str());
        return false;
      }
      ssbo_infos[i] = {
          slice.buffer.vk_handle, slice.offset, VkDeviceSize(inline_buf->size_in_bytes)};
      access_info.buffers.append({slice.buffer, VK_ACCESS_SHADER_READ_BIT});
    }
    else {
      VKStorageBuffer *vk_ssbo = unwrap(b.ssbos[i]);
      vk_ssbo->ensure_allocated();
      ssbo_infos[i] = {vk_ssbo->vk_handle(), vk_ssbo->offset_get(), VkDeviceSize(vk_ssbo->size_in_bytes())};
      VkAccessFlags access = VK_ACCESS_SHADER_READ_BIT;
      if (w.dstBinding < 64u && (rw_mask & (1ULL << w.dstBinding)) != 0) {
        access |= VK_ACCESS_SHADER_WRITE_BIT;
      }
      access_info.buffers.append({vk_ssbo->resource(), access});
    }
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &ssbo_infos[i];
    writes.append(w);
  }

  Vector<VkDescriptorImageInfo> samp_infos(b.samplers.size());
  for (int i = 0; i < b.samplers.size(); i++) {
    VKTexture *vk_tex = unwrap(b.samplers[i]);
    const bool is_arr = bool(vk_tex->type_get() & GPU_TEXTURE_ARRAY);
    const VKImageView &view = vk_tex->image_view_get(
        is_arr ? VKImageViewArrayed::ARRAYED : VKImageViewArrayed::NOT_ARRAYED,
        VKImageViewFlags::DEFAULT);
    /* binding 22 (i == 6) 为 world_env 等距柱状投影，V 轴必须 Clamp 防止南北极漏光缝 */
    VkSampler samp_use = (i == 6) ? program_->vk_clamp_sampler : program_->vk_linear_sampler;
    samp_infos[i] = {samp_use, view.vk_handle(), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = dst_set;
    w.dstBinding = i == 8 ? 48u : uint32_t(16 + i);
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &samp_infos[i];
    writes.append(w);
    access_info.images.append({
        vk_tex->vk_image_handle(),
        VK_ACCESS_SHADER_READ_BIT,
        to_vk_image_aspect_flag_bits(vk_tex->device_format_get()),
        {},
    });
  }

  Texture *fallback_tex = b.dummy_texture ? b.dummy_texture :
                                            (!b.samplers.is_empty() ? b.samplers[0] : nullptr);
  Vector<VkDescriptorImageInfo> bindless_infos;
  if (fallback_tex != nullptr) {
    VKTexture *vk_dummy = unwrap(fallback_tex);
    const VKImageView &dummy_view = vk_dummy->image_view_get(
        VKImageViewArrayed::NOT_ARRAYED, VKImageViewFlags::DEFAULT);
    bindless_infos.resize(kMaxMatTextures);
    const int tex_count = std::min<int>(int(b.bindless_textures.size()), int(kMaxMatTextures));
    for (int i = 0; i < tex_count; i++) {
      Texture *t = b.bindless_textures[i] ? b.bindless_textures[i] : fallback_tex;
      VKTexture *vk_tex = unwrap(t);
      const VKImageView &view = vk_tex->image_view_get(
          VKImageViewArrayed::NOT_ARRAYED, VKImageViewFlags::DEFAULT);
      bindless_infos[i] = {
          program_->vk_linear_sampler, view.vk_handle(), VK_IMAGE_LAYOUT_GENERAL};
      access_info.images.append(
          {vk_tex->vk_image_handle(), VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT, {}});
    }
    for (int i = tex_count; i < int(kMaxMatTextures); i++) {
      bindless_infos[i] = {program_->vk_linear_sampler,
                           dummy_view.vk_handle(),
                           VK_IMAGE_LAYOUT_GENERAL};
    }
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = dst_set;
    w.dstBinding = 31;
    w.descriptorCount = kMaxMatTextures;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = bindless_infos.data();
    writes.append(w);
  }
  Vector<VkDescriptorImageInfo> img_infos(b.storage_images.size());
  for (int i = 0; i < b.storage_images.size(); i++) {
    VKTexture *vk_tex = unwrap(b.storage_images[i]);
    const bool is_arr = bool(vk_tex->type_get() & GPU_TEXTURE_ARRAY);
    const VKImageView &view = vk_tex->image_view_get(
        is_arr ? VKImageViewArrayed::ARRAYED : VKImageViewArrayed::NOT_ARRAYED,
        VKImageViewFlags::FOR_STORAGE_IMAGE);
    img_infos[i] = {VK_NULL_HANDLE, view.vk_handle(), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = dst_set;
    /* Bindings 31 and 32 are reserved by the bindless material array and ReSTIR buffer. */
    w.dstBinding = (i < 7) ? uint32_t(24 + i) : uint32_t(44 + (i - 7));
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w.pImageInfo = &img_infos[i];
    writes.append(w);
    access_info.images.append({
        vk_tex->vk_image_handle(),
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT, {},
    });
  }

  Vector<VkDescriptorImageInfo> vol_samp_infos(6);
  Texture *fallback_3d = b.dummy_3d_texture;
  if (fallback_3d != nullptr) {
    for (int i = 0; i < 6; i++) {
      Texture *vt = (i < b.volume_samplers.size() && b.volume_samplers[i] != nullptr) ?
                        b.volume_samplers[i] :
                        fallback_3d;
      VKTexture *vk_tex = unwrap(vt);
      const VKImageView &view = vk_tex->image_view_get(
          VKImageViewArrayed::DONT_CARE, VKImageViewFlags::DEFAULT);
      vol_samp_infos[i] = {
          program_->vk_clamp_sampler, view.vk_handle(), VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = dst_set;
      w.dstBinding = uint32_t(38 + i);
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      w.pImageInfo = &vol_samp_infos[i];
      writes.append(w);
      access_info.images.append(
          {vk_tex->vk_image_handle(), VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT, {}});
    }
  }

  device.functions.vkUpdateDescriptorSets(
      device.vk_handle(), uint32_t(writes.size()), writes.data(), 0, nullptr);

  RTDispatchPayload *payload = new RTDispatchPayload();
  payload->pipeline = program_->vk_pipeline;
  payload->layout = program_->vk_pipeline_layout;
  payload->desc_set = dst_set;
  payload->rgen = raygen_region_;
  payload->miss = miss_region_;
  payload->hit = hit_region_;
  payload->call = callable_region_;
  payload->cmd_trace_rays = pfn_cmd_trace_rays_;
  payload->width = b.width;
  payload->height = b.height;
  payload->depth = std::max(1u, b.depth);
  payload->wg_x = std::max(b.wg_x, 1u);
  payload->wg_y = std::max(b.wg_y, 1u);
  payload->is_compute = is_compute_;

  render_graph::VKRTDispatchNode::CreateInfo ci(access_info);
  ci.rt_node.record_fn = rt_record_commands;
  ci.rt_node.free_fn = rt_free_payload;
  ci.rt_node.user_data = payload;
  context->render_graph().add_node(ci);
  return true;
}

bool GPU_rt_pipeline_request(const char *name,
                             Span<uint32_t> raygen_spv,
                             Span<uint32_t> miss_spv,
                             Span<uint32_t> closesthit_spv)
{
  if (!GPU_rt_pipeline_support() || raygen_spv.is_empty() || miss_spv.is_empty() ||
      closesthit_spv.is_empty())
  {
    return true;
  }
  return VKBackend::get().rt_compute_pipelines.acquire_rt(
             name, raygen_spv, miss_spv, closesthit_spv, true) != nullptr;
}

RTPipeline *GPU_rt_pipeline_create(const char *name,
                                   Span<uint32_t> raygen_spv,
                                   Span<uint32_t> miss_spv,
                                   Span<uint32_t> closesthit_spv)
{
  const double start_time = BLI_time_now_seconds();
  RTPipeline *pipeline = new VKRTPipeline(name, raygen_spv, miss_spv, closesthit_spv);
  const double ms = (BLI_time_now_seconds() - start_time) * 1000.0;
  compile_telemetry::record_engine_compile(
      name, "RT Pipeline", ms, false, compile_telemetry::CompileCategory::PathTracing);
  return pipeline;
}

bool GPU_rt_compute_pipeline_request(const char *name, Span<uint32_t> compute_spv)
{
  if (!GPU_ray_query_support() || compute_spv.is_empty()) {
    return true;
  }
  return VKBackend::get().rt_compute_pipelines.acquire(name, compute_spv, true) != nullptr;
}

RTPipeline *GPU_rt_compute_pipeline_create(const char *name, Span<uint32_t> compute_spv)
{
  const double start_time = BLI_time_now_seconds();
  RTPipeline *pipeline = new VKRTPipeline(name, compute_spv);
  const double ms = (BLI_time_now_seconds() - start_time) * 1000.0;
  compile_telemetry::record_engine_compile(
      name, "RT Pipeline", ms, false, compile_telemetry::CompileCategory::PathTracing);
  return pipeline;
}

void GPU_rt_pipeline_free(RTPipeline *pipeline)
{
  delete pipeline;
}

}  // namespace blender::gpu
