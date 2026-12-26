/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "GPU_capabilities.hh"

#include "vk_backend.hh"
#include "vk_context.hh"
#include "vk_descriptor_pools.hh"
#include "vk_device.hh"

namespace blender::gpu {

VKDescriptorPools::~VKDescriptorPools()
{
  const VKDevice &device = VKBackend::get().device;
  for (const VkDescriptorPool vk_descriptor_pool : recycled_pools_) {
    device.functions.vkDestroyDescriptorPool(device.vk_handle(), vk_descriptor_pool, nullptr);
  }
  recycled_pools_.clear();
  if (vk_descriptor_pool_ != VK_NULL_HANDLE) {
    device.functions.vkDestroyDescriptorPool(device.vk_handle(), vk_descriptor_pool_, nullptr);
    vk_descriptor_pool_ = VK_NULL_HANDLE;
  }
}

void VKDescriptorPools::init(const VKDevice &device)
{
  ensure_pool(device);
}

void VKDescriptorPools::init_custom(const VKDevice &device,
                                    uint32_t max_sets,
                                    Span<VkDescriptorPoolSize> pool_sizes)
{
  if (vk_descriptor_pool_ != VK_NULL_HANDLE || !custom_pool_sizes_.is_empty()) {
    return;
  }
  max_sets_ = max_sets;
  custom_pool_sizes_.clear();
  custom_pool_sizes_.extend(pool_sizes);
  ensure_pool(device);
}

void VKDescriptorPools::ensure_pool(const VKDevice &device)
{
  if (vk_descriptor_pool_ != VK_NULL_HANDLE) {
    return;
  }

  std::scoped_lock lock(mutex_);
  if (!recycled_pools_.is_empty()) {
    vk_descriptor_pool_ = recycled_pools_.pop_last();
    return;
  }

  Vector<VkDescriptorPoolSize> default_pool_sizes;
  Span<VkDescriptorPoolSize> pool_sizes = custom_pool_sizes_;
  if (pool_sizes.is_empty()) {
    default_pool_sizes = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, POOL_SIZE_STORAGE_BUFFER},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, POOL_SIZE_STORAGE_IMAGE},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, POOL_SIZE_COMBINED_IMAGE_SAMPLER},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, POOL_SIZE_UNIFORM_BUFFER},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, POOL_SIZE_UNIFORM_TEXEL_BUFFER},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, POOL_SIZE_INPUT_ATTACHMENT}};
    if (GPU_ray_query_support()) {
      default_pool_sizes.append(
          {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, POOL_SIZE_ACCELERATION_STRUCTURE});
    }
    pool_sizes = default_pool_sizes;
  }
  VkDescriptorPoolCreateInfo pool_info = {};
  pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_info.maxSets = max_sets_;
  pool_info.poolSizeCount = uint32_t(pool_sizes.size());
  pool_info.pPoolSizes = pool_sizes.data();
  if (device.functions.vkCreateDescriptorPool(
          device.vk_handle(), &pool_info, nullptr, &vk_descriptor_pool_) != VK_SUCCESS)
  {
    vk_descriptor_pool_ = VK_NULL_HANDLE;
  }
}

void VKDescriptorPools::discard_active_pool(VKContext &context)
{
  context.discard_pool.discard_descriptor_pool_for_reuse(vk_descriptor_pool_, this);
  vk_descriptor_pool_ = VK_NULL_HANDLE;
}

void VKDescriptorPools::recycle(VkDescriptorPool vk_descriptor_pool)
{
  const VKDevice &device = VKBackend::get().device;
  device.functions.vkResetDescriptorPool(device.vk_handle(), vk_descriptor_pool, 0);
  std::scoped_lock lock(mutex_);
  recycled_pools_.append(vk_descriptor_pool);
}

VkDescriptorSet VKDescriptorPools::allocate(const VkDescriptorSetLayout descriptor_set_layout)
{
  return allocate_internal(descriptor_set_layout, true);
}

VkDescriptorSet VKDescriptorPools::allocate_internal(
    const VkDescriptorSetLayout descriptor_set_layout, const bool allow_retry)
{
  BLI_assert(descriptor_set_layout != VK_NULL_HANDLE);
  const VKDevice &device = VKBackend::get().device;
  if (vk_descriptor_pool_ == VK_NULL_HANDLE) {
    ensure_pool(device);
    if (vk_descriptor_pool_ == VK_NULL_HANDLE) {
      return VK_NULL_HANDLE;
    }
  }

  VkDescriptorSetAllocateInfo allocate_info = {};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = vk_descriptor_pool_;
  allocate_info.descriptorSetCount = 1;
  allocate_info.pSetLayouts = &descriptor_set_layout;
  VkDescriptorSet vk_descriptor_set = VK_NULL_HANDLE;
  VkResult result = device.functions.vkAllocateDescriptorSets(
      device.vk_handle(), &allocate_info, &vk_descriptor_set);

  if (ELEM(result, VK_ERROR_OUT_OF_POOL_MEMORY, VK_ERROR_FRAGMENTED_POOL) && allow_retry) {
    {
      VKContext &context = *VKContext::get();
      discard_active_pool(context);
      ensure_pool(device);
    }
    if (vk_descriptor_pool_ == VK_NULL_HANDLE) {
      return VK_NULL_HANDLE;
    }
    return allocate_internal(descriptor_set_layout, false);
  }

  return (result == VK_SUCCESS) ? vk_descriptor_set : VK_NULL_HANDLE;
}

}  // namespace blender::gpu
