/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "BLI_math_base_c.hh"

#include "vk_buffer.hh"
#include "vk_buffer_pool.hh"
#include "vk_context.hh"
#include "vk_debug.hh"

#include <memory>

namespace blender::gpu {

VKBufferPool::~VKBufferPool()
{
  BLI_assert(buffers_.is_empty());
}

VKBufferWithOffset VKBufferPool::append(Span<uint8_t> data)
{
  const VkDeviceSize data_size = VkDeviceSize(data.size());
  const bool should_allocate_new_buffer =
      buffers_.is_empty() || buffer_offset_ >= buffers_.last()->size_in_bytes() ||
      (buffers_.last()->size_in_bytes() - buffer_offset_) < data_size;
  /* Flush last buffer as all data is available. */
  if (should_allocate_new_buffer && !buffers_.is_empty() && used_size_ != 0) {
    finalize_active_buffer();
  }
  if (should_allocate_new_buffer) {
    const VkDeviceSize allocation_size = ceil_to_multiple_ul(
        std::max(data_size, default_buffer_size_), alignment_);
    std::unique_ptr<VKBuffer> new_buffer = std::make_unique<VKBuffer>();
    if (!new_buffer->create(allocation_size,
                            vk_buffer_usage_,
                            vma_memory_usage_,
                            vma_allocation_create_flags_,
                            priority_,
                            false,
                            name_.c_str()))
    {
      return VKBufferWithOffset{};
    }
    debug::object_label(new_buffer->vk_handle(), name_);
    buffers_.append(std::move(new_buffer));
    buffer_offset_ = 0;
    used_size_ = 0;
  }
  VKBufferWithOffset result = {.buffer = buffers_.last()->resource(), .offset = buffer_offset_};

  /* Resize data_ when more space is needed than the default_buffer_size_. */
  const VkDeviceSize new_used_size = buffer_offset_ + data_size;
  if (new_used_size > VkDeviceSize(data_.size())) {
    data_.resize(int64_t(new_used_size));
  }
  data_.as_mutable_span()
      .slice(IndexRange::from_begin_size(int64_t(buffer_offset_), data.size()))
      .copy_from(data);

  used_size_ = new_used_size;
  buffer_offset_ = ceil_to_multiple_ul(used_size_, alignment_);

  return result;
}

void VKBufferPool::ensure_uploaded()
{
  if (!buffers_.is_empty() && used_size_ != 0) {
    finalize_active_buffer();
  }
}

void VKBufferPool::discard()
{
  buffers_.clear();
  buffer_offset_ = 0;
  used_size_ = 0;
}

void VKBufferPool::finalize_active_buffer()
{
  BLI_assert(!buffers_.is_empty());
  std::unique_ptr<VKBuffer> &active_buffer = buffers_.last();
  const VkDeviceSize upload_size = std::min<VkDeviceSize>(
      used_size_,
      std::min<VkDeviceSize>(VkDeviceSize(data_.size()), active_buffer->size_in_bytes()));
  if (upload_size == 0) {
    return;
  }
  if (active_buffer->is_mapped()) {
    active_buffer->update_sub_immediately(0, upload_size, data_.data());
    active_buffer->flush();
  }
  else {
    VKContext &context = *VKContext::get();
    void *data_copy = MEM_new_uninitialized(active_buffer->allocated_size_in_bytes(), __func__);
    memcpy(data_copy, data_.data(), upload_size);
    active_buffer->update_render_graph(context, data_copy);
  }
}

}  // namespace blender::gpu
