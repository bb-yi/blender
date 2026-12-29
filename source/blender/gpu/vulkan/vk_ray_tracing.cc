/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "vk_ray_tracing.hh"

#include "GPU_context.hh"
#include "render_graph/nodes/vk_rt_dispatch_node.hh"
#include "vk_backend.hh"
#include <cstdio>
#include <cstdlib>
#include "vk_context.hh"
#include "vk_index_buffer.hh"
#include "vk_state_manager.hh"
#include "vk_vertex_buffer.hh"

#include "CLG_log.h"

static CLG_LogRef LOG = {"blender.gpu"};

namespace blender::gpu {

/* Publish a handle only after allocation, creation and device-address lookup have succeeded.
 * Release the backing buffer if creation fails. */
static bool create_acceleration_structure(VKBuffer &buffer,
                                          const VkDeviceSize size,
                                          const VkAccelerationStructureTypeKHR type,
                                          const char *name,
                                          VkAccelerationStructureKHR &r_handle,
                                          VkDeviceAddress &r_address)
{
  VKDevice &device = VKBackend::get().device;
  const char *kind = type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR ? "TLAS" : "BLAS";
  if (!buffer.create(size,
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                         VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                     0,
                     1.0f,
                     false,
                     name))
  {
    CLOG_ERROR(&LOG, "Could not allocate %s storage.", kind);
    return false;
  }
  VkAccelerationStructureCreateInfoKHR info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
  info.type = type;
  info.buffer = buffer.vk_handle();
  info.size = size;
  VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
  if (device.functions.vkCreateAccelerationStructureKHR(
          device.vk_handle(), &info, nullptr, &handle) != VK_SUCCESS ||
      handle == VK_NULL_HANDLE)
  {
    buffer.free();
    CLOG_ERROR(&LOG, "Could not create %s.", kind);
    return false;
  }
  VkAccelerationStructureDeviceAddressInfoKHR address_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, handle};
  const VkDeviceAddress address = device.functions.vkGetAccelerationStructureDeviceAddressKHR(
      device.vk_handle(), &address_info);
  if (address == 0) {
    VKDiscardPool::discard_pool_get().discard_acceleration_structure(handle);
    buffer.free();
    CLOG_ERROR(&LOG, "Could not get %s device address.", kind);
    return false;
  }
  debug::object_label(handle, name);
  r_handle = handle;
  r_address = address;
  return true;
}

/* Adding a node takes a render graph reference to the scratch buffer. Callers can drop their
 * own reference immediately for a one-time build, or keep it for repeated refits. */
static bool enqueue_acceleration_structure_build(
    render_graph::VKBuildAccelerationStructureNode::CreateInfo &info,
    VKBuffer &scratch,
    const VkDeviceSize size,
    const char *name)
{
  if (scratch.is_allocated() && VkDeviceSize(scratch.size_in_bytes()) < size) {
    scratch.free();
  }
  if (!scratch.is_allocated()) {
    const auto &properties =
        VKBackend::get().device.physical_device_acceleration_structure_properties_get();
    scratch.create(size,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                   VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                   0,
                   1.0f,
                   false,
                   name,
                   properties.minAccelerationStructureScratchOffsetAlignment);
  }
  if (!scratch.is_allocated() || scratch.device_address_get() == 0) {
    CLOG_ERROR(&LOG,
               "Could not allocate acceleration structure scratch buffer (%s).",
               name ? name : "unnamed");
    return false;
  }
  info.node_data.vk_acceleration_structure_build_geometry_info.scratchData.deviceAddress =
      scratch.device_address_get();
  info.scratch_buffer = scratch.resource();
  VKContext::get()->render_graph().add_node(info);
  return true;
}

/* -------------------------------------------------------------------- */
/** \name Top level acceleration structure
 * \{ */

VKTopLevelAS::VKTopLevelAS(const char *name) : TopLevelAS(name), max_primitive_count_(0)
{
  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;

  node_data.vk_acceleration_structure_build_geometry_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      0,
      nullptr,
      nullptr,
      {0}};
}

VKTopLevelAS::~VKTopLevelAS()
{
  VKDiscardPool &discard_pool = VKDiscardPool::discard_pool_get();
  if (vk_acceleration_structure_ && !borrowed_) {
    discard_pool.discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
  }
  if (scratch_buffer_.is_allocated()) {
    scratch_buffer_.free();
  }
  if (buffer_.is_allocated()) {
    buffer_.free();
  }
}

void VKTopLevelAS::borrow(VkAccelerationStructureKHR handle,
                          const VKResourceWithHandle<VkBuffer> &backing,
                          size_t size)
{
  BLI_assert(borrowed_ || vk_acceleration_structure_ == VK_NULL_HANDLE);
  vk_acceleration_structure_ = handle;
  buffer_.borrow(backing, size);
  borrowed_ = true;
  is_dirty_ = false;
}

InstanceID VKTopLevelAS::add_instance(const BottomLevelAS &blas_,
                                      const float4x4 &mat,
                                      const uint8_t mask,
                                      const uint32_t custom_index)
{
  if (custom_index >= (1u << 24)) {
    CLOG_ERROR(&LOG, "Ray tracing instance custom index exceeds 24 bits");
    return {-1};
  }
  BLI_assert_msg(vk_acceleration_structure_ == VK_NULL_HANDLE,
                 "Adding instances to an existing acceleration structure isn't supported. "
                 "Updating an existing instance of an acceleration structure is supported via the "
                 "update_instance methods.");

  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();
  if (max_primitive_count_ == acceleration_structure_properties.maxInstanceCount) {
    CLOG_ERROR(&LOG,
               "Cannot add instance to top level acceleration structure as the number of "
               "instances is larger than the GPU can handle.");
    return {-1};
  }

  InstanceID instance_id = {max_primitive_count_};
  /* The API order is row major. Transpose the matrix. */
  instances_.append({
      {{{mat.x.x, mat.y.x, mat.z.x, mat.w.x},
        {mat.x.y, mat.y.y, mat.z.y, mat.w.y},
        {mat.x.z, mat.y.z, mat.z.z, mat.w.z}}},
      custom_index,
      mask, /* mask */
      0,    /* instanceShaderBindingTableRecordOffset */
      0,    /* flags */
      0,    /* device address */
  });
  blas_per_instance_.append(&blas_);
  max_primitive_count_ += 1;
  is_dirty_ = true;

  return instance_id;
}

void VKTopLevelAS::update_instance(InstanceID instance_id, const float4x4 &mat, uint8_t mask)
{
  BLI_assert(instance_id.id < max_primitive_count_);
  if (instance_id.id < 0 || instance_id.id >= max_primitive_count_) {
    return;
  }

  VkAccelerationStructureInstanceKHR &instance = instances_[instance_id.id];
  /* The API order is row major. Transpose the matrix. */
  instance.transform.matrix[0][0] = mat.x.x;
  instance.transform.matrix[0][1] = mat.y.x;
  instance.transform.matrix[0][2] = mat.z.x;
  instance.transform.matrix[0][3] = mat.w.x;
  instance.transform.matrix[1][0] = mat.x.y;
  instance.transform.matrix[1][1] = mat.y.y;
  instance.transform.matrix[1][2] = mat.z.y;
  instance.transform.matrix[1][3] = mat.w.y;
  instance.transform.matrix[2][0] = mat.x.z;
  instance.transform.matrix[2][1] = mat.y.z;
  instance.transform.matrix[2][2] = mat.z.z;
  instance.transform.matrix[2][3] = mat.w.z;
  instance.mask = mask;

  is_dirty_ = true;
}

bool VKTopLevelAS::build()
{
  VKDevice &device = VKBackend::get().device;

  const bool do_update = vk_acceleration_structure_ != VK_NULL_HANDLE;
  if (do_update && !is_dirty_) {
    return true;
  }

  build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_acceleration_structures.clear_and_keep_capacity();

  for (int64_t blas_index : instances_.index_range()) {
    VkAccelerationStructureInstanceKHR &instance = instances_[blas_index];
    const VKBottomLevelAS &blas = unwrap(*blas_per_instance_[blas_index]);
    if (blas.vk_device_address() == 0) {
      CLOG_ERROR(&LOG,
                 "Cannot add blas to top level acceleration structure as the blas "
                 "doesn't have a device address.");
      return false;
    }
    instance.accelerationStructureReference = blas.vk_device_address();
    build_acceleration_structure_info_.src_acceleration_structures.add(blas.vk_buffer());
  }

  /* Create the instances buffer and upload the instance data. */
  VKContext &context = *VKContext::get();
  size_t instances_buffer_size = instances_.size() * sizeof(VkAccelerationStructureInstanceKHR);
  if (!instances_buffer_.is_allocated()) {
    instances_buffer_.create(
        instances_buffer_size,
        VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        0.8f,
        false,
        name_get());
  }

  if (!instances_buffer_.is_allocated() || instances_buffer_.device_address_get() == 0) {
    CLOG_ERROR(&LOG, "Could not allocate TLAS instance data.");
    return false;
  }

  /* Update the instances buffer. */
  if (instances_buffer_size != 0) {
    if (instances_buffer_size < 65536) {
      /* Only use udpate_render_graph for buffers < 64Kb. */
      /* Make a copy of the instances data as the update render graph takes ownership and needs to
       * be a guarded allocation. */
      void *copy_of_data = MEM_new_uninitialized(instances_buffer_size, __func__);
      memcpy(copy_of_data, instances_.data(), instances_buffer_size);
      instances_buffer_.update_render_graph(context, copy_of_data);
    }
    else {
      /* Create a staging buffer otherwise. */
      VKStagingBuffer staging_buffer(instances_buffer_, VKStagingBuffer::Direction::HostToDevice);
      VKBuffer &buffer = staging_buffer.host_buffer_get();
      if (buffer.is_allocated() && buffer.is_mapped()) {
        buffer.update_immediately(instances_.data());
        buffer.flush_mapped_memory();
        staging_buffer.copy_to_device(context);
      }
      else {
        CLOG_ERROR(&LOG, "Could not stage TLAS instance data.");
        return false;
      }
    }
  }

  build_acceleration_structure_info_.src_buffers.add(instances_buffer_.resource());

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;
  VkAccelerationStructureKHR old_acceleration_structure = vk_acceleration_structure_;

  if (!do_update) {
    /* Initialize the geometry data with the instances. */
    node_data.vk_acceleration_structure_build_range_infos.append({max_primitive_count_, 0, 0, 0});
    VkAccelerationStructureGeometryKHR vk_acceleration_structure_geometry = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        nullptr,
        VK_GEOMETRY_TYPE_INSTANCES_KHR};
    vk_acceleration_structure_geometry.geometry.instances = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
        nullptr,
        VK_FALSE,
        {instances_buffer_.device_address_get()}};
    vk_acceleration_structure_geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    node_data.vk_acceleration_structure_geometries.append(vk_acceleration_structure_geometry);
  }
  else {
    node_data.vk_acceleration_structure_build_geometry_info.mode =
        VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
        old_acceleration_structure;
  }

  VkAccelerationStructureBuildGeometryInfoKHR build_geometry_infos = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
      do_update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR :
                  VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      do_update ? old_acceleration_structure : VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      uint32_t(node_data.vk_acceleration_structure_geometries.size()),
      node_data.vk_acceleration_structure_geometries.data(),
      nullptr,
      {0}};

  /* Determine acceleration structure + scratch space */
  VkAccelerationStructureBuildSizesInfoKHR vk_acceleration_structure_build_sizes_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  device.functions.vkGetAccelerationStructureBuildSizesKHR(
      device.vk_handle(),
      VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
      &build_geometry_infos,
      &max_primitive_count_,
      &vk_acceleration_structure_build_sizes_info);

  /* update_instance() cannot change the primitive count or geometry layout. Refit in place so
   * the render graph can order the write against the previous frame's ray queries. */
  if (!do_update &&
      !create_acceleration_structure(buffer_,
                                     vk_acceleration_structure_build_sizes_info.accelerationStructureSize,
                                     VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
                                     name_get(),
                                     vk_acceleration_structure_,
                                     vk_device_address_))
  {
    return false;
  }

  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  build_acceleration_structure_info_.dst_acceleration_structure = buffer_.resource();
  const VkDeviceSize scratch_size = do_update ?
                                        vk_acceleration_structure_build_sizes_info.updateScratchSize :
                                        vk_acceleration_structure_build_sizes_info.buildScratchSize;
  if (!enqueue_acceleration_structure_build(
          build_acceleration_structure_info_, scratch_buffer_, scratch_size, name_get()))
  {
    return false;
  }
  is_dirty_ = false;
  return true;
}

void VKTopLevelAS::bind(int slot)
{
  VKContext &context = *VKContext::get();
  context.state_manager_get().toplevelas_bind(*this, slot);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bottom level acceleration structure
 * \{ */

VKBottomLevelAS::VKBottomLevelAS(const char *name) : BottomLevelAS(name)
{
  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;
  node_data.vk_acceleration_structure_build_geometry_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      0,
      nullptr,
      nullptr,
      {0}};
}

VKBottomLevelAS::~VKBottomLevelAS()
{
  VKDiscardPool &discard_pool = VKDiscardPool::discard_pool_get();
  if (vk_acceleration_structure_) {
    discard_pool.discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
  }
  if (buffer_->is_allocated()) {
    buffer_->free();
  }
}

void VKBottomLevelAS::add_geometry(IndexBuf &index_buffer_, VertBuf &vertex_buffer_)
{
  add_geometry(index_buffer_, vertex_buffer_, false);
}

void VKBottomLevelAS::add_geometry(IndexBuf &index_buffer_,
                                   VertBuf &vertex_buffer_,
                                   const bool allow_update)
{
  BLI_assert_msg(vk_acceleration_structure_ == VK_NULL_HANDLE,
                 "Call update() to refit an already built BLAS.");

  allow_update_ |= allow_update;

  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();
  if (build_acceleration_structure_info_.node_data.vk_acceleration_structure_geometries.size() >=
      acceleration_structure_properties.maxGeometryCount)
  {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the number of "
               "geometries is larger than the GPU can handle.");
    geometry_rejected_ = true;
    return;
  }

  VKVertexBuffer &vertex_buffer = unwrap(vertex_buffer_);
  VKIndexBuffer &index_buffer = unwrap(index_buffer_);
  index_buffer.ensure_updated();
  vertex_buffer.ensure_updated();

  if (!vertex_buffer.has_device_address()) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the vertex buffer "
               "doesn't have a device address. This could be an out of memory issue.");
    geometry_rejected_ = true;
    return;
  }
  if (!index_buffer.has_device_address()) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the index buffer "
               "doesn't have a device address. This could be an out of memory issue.");
    geometry_rejected_ = true;
    return;
  }
  const VkFormat vertex_format = vertex_buffer.to_vk_format();
  if (vertex_format == VK_FORMAT_UNDEFINED) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the format of the "
               "vertex buffer cannot be determined.");
    geometry_rejected_ = true;
    return;
  }

  build_acceleration_structure_info_.node_data.vk_acceleration_structure_geometries.append(
      {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
       nullptr,
       VK_GEOMETRY_TYPE_TRIANGLES_KHR,
       {
           {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            nullptr,
            vertex_format,
            {vertex_buffer.device_address_get()},
            vertex_buffer.format.stride,
            vertex_buffer.vertex_len - 1,
            index_buffer.vk_index_type(),
            {index_buffer.device_address_get()},
            {0}},
       },
       VK_GEOMETRY_OPAQUE_BIT_KHR});
  const uint32_t num_primitives = uint32_t(index_buffer.index_len_get() / 3);
  build_acceleration_structure_info_.node_data.vk_acceleration_structure_build_range_infos.append(
      {num_primitives,
       index_buffer.index_start_get() * (index_buffer.is_32bit() ? 4u : 2u),
       index_buffer.index_base_get(),
       0});
  max_primitive_count_per_geometry_.append(num_primitives);

  build_acceleration_structure_info_.src_buffers.add(index_buffer.resource());
  build_acceleration_structure_info_.src_buffers.add(vertex_buffer.resource());
}

void VKBottomLevelAS::add_geometry(VertBuf &vertex_buffer_, const bool allow_update)
{
  BLI_assert_msg(vk_acceleration_structure_ == VK_NULL_HANDLE,
                 "Call update() to refit an already built BLAS.");

  allow_update_ |= allow_update;

  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();
  if (build_acceleration_structure_info_.node_data.vk_acceleration_structure_geometries.size() >=
      acceleration_structure_properties.maxGeometryCount)
  {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the number of "
               "geometries is larger than the GPU can handle.");
    geometry_rejected_ = true;
    return;
  }

  VKVertexBuffer &vertex_buffer = unwrap(vertex_buffer_);
  vertex_buffer.ensure_updated();

  if (vertex_buffer.vertex_len < 3) {
    geometry_rejected_ = true;
    return;
  }
  if (!vertex_buffer.has_device_address()) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the vertex buffer "
               "doesn't have a device address. This could be an out of memory issue.");
    geometry_rejected_ = true;
    return;
  }
  const VkFormat vertex_format = vertex_buffer.to_vk_format();
  if (vertex_format == VK_FORMAT_UNDEFINED) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the format of the "
               "vertex buffer cannot be determined.");
    geometry_rejected_ = true;
    return;
  }

  build_acceleration_structure_info_.node_data.vk_acceleration_structure_geometries.append(
      {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
       nullptr,
       VK_GEOMETRY_TYPE_TRIANGLES_KHR,
       {
           {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            nullptr,
            vertex_format,
            {vertex_buffer.device_address_get()},
            vertex_buffer.format.stride,
            uint32_t(vertex_buffer.vertex_len - 1),
            VK_INDEX_TYPE_NONE_KHR,
            {0},
            {0}},
       },
       VK_GEOMETRY_OPAQUE_BIT_KHR});
  const uint32_t num_primitives = uint32_t(vertex_buffer.vertex_len / 3);
  build_acceleration_structure_info_.node_data.vk_acceleration_structure_build_range_infos.append(
      {num_primitives, 0, 0, 0});
  max_primitive_count_per_geometry_.append(num_primitives);

  build_acceleration_structure_info_.src_buffers.add(vertex_buffer.resource());
}

bool VKBottomLevelAS::build()
{
  BLI_assert(vk_acceleration_structure_ == VK_NULL_HANDLE);
  if (geometry_rejected_ || max_primitive_count_per_geometry_.is_empty()) {
    return false;
  }
  VKDevice &device = VKBackend::get().device;

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;

  /* A deformable mesh is still traced for many samples between refits. Keep the
   * traversal preference independent of whether the structure can be updated. */
  VkBuildAccelerationStructureFlagsKHR build_flags =
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
  if (allow_update_) {
    build_flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
  }
  else {
    build_flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
  }
#ifdef VK_KHR_ray_tracing_position_fetch
  if (device.extensions_get().ray_tracing_position_fetch) {
    build_flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DATA_ACCESS_BIT_KHR;
  }
#endif
  node_data.vk_acceleration_structure_build_geometry_info.flags = build_flags;

  VkAccelerationStructureBuildGeometryInfoKHR build_geometry_infos = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      build_flags,
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      uint32_t(node_data.vk_acceleration_structure_geometries.size()),
      node_data.vk_acceleration_structure_geometries.data(),
      nullptr,
      {0}};

  /* Determine acceleration structure + scratch space */
  VkAccelerationStructureBuildSizesInfoKHR vk_acceleration_structure_build_sizes_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  device.functions.vkGetAccelerationStructureBuildSizesKHR(
      device.vk_handle(),
      VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
      &build_geometry_infos,
      max_primitive_count_per_geometry_.data(),
      &vk_acceleration_structure_build_sizes_info);

  VkDeviceAddress address = 0;
  if (!create_acceleration_structure(*buffer_,
                                     vk_acceleration_structure_build_sizes_info.accelerationStructureSize,
                                     VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                                     name_get(),
                                     vk_acceleration_structure_,
                                     address))
  {
    return false;
  }

  update_scratch_size_ = vk_acceleration_structure_build_sizes_info.updateScratchSize;
  node_data.vk_acceleration_structure_build_geometry_info.mode =
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure = VK_NULL_HANDLE;
  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  build_acceleration_structure_info_.dst_acceleration_structure = buffer_->resource();
  VKBuffer scratch;
  if (!enqueue_acceleration_structure_build(
          build_acceleration_structure_info_,
          scratch,
          vk_acceleration_structure_build_sizes_info.buildScratchSize,
          name_get()))
  {
    VKDiscardPool::discard_pool_get().discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
    vk_device_address_ = 0;
    buffer_->free();
    return false;
  }
  /* A pending Workbench TLAS still holds the BLAS pointer if extraction fails. */
  vk_device_address_ = address;
  return true;
}

bool VKBottomLevelAS::update(IndexBuf &index_buffer_, VertBuf &vertex_buffer_)
{
  if (vk_acceleration_structure_ == VK_NULL_HANDLE || !allow_update_) {
    return false;
  }

  VKVertexBuffer &vertex_buffer = unwrap(vertex_buffer_);
  VKIndexBuffer &index_buffer = unwrap(index_buffer_);
  index_buffer.ensure_updated();
  vertex_buffer.ensure_updated();
  if (!vertex_buffer.has_device_address() || !index_buffer.has_device_address()) {
    return false;
  }

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;
  if (node_data.vk_acceleration_structure_geometries.is_empty()) {
    return false;
  }

  node_data.vk_acceleration_structure_geometries[0]
      .geometry.triangles.vertexData.deviceAddress = vertex_buffer.device_address_get();
  node_data.vk_acceleration_structure_geometries[0]
      .geometry.triangles.indexData.deviceAddress = index_buffer.device_address_get();

  build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_buffers.add(index_buffer.resource());
  build_acceleration_structure_info_.src_buffers.add(vertex_buffer.resource());

  node_data.vk_acceleration_structure_build_geometry_info.mode =
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
      vk_acceleration_structure_;
  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  build_acceleration_structure_info_.dst_acceleration_structure = buffer_->resource();
  return enqueue_acceleration_structure_build(
      build_acceleration_structure_info_, update_scratch_, update_scratch_size_, name_get());
}

bool VKBottomLevelAS::update(VertBuf &vertex_buffer_)
{
  if (vk_acceleration_structure_ == VK_NULL_HANDLE || !allow_update_) {
    return false;
  }

  VKVertexBuffer &vertex_buffer = unwrap(vertex_buffer_);
  vertex_buffer.ensure_updated();
  if (!vertex_buffer.has_device_address()) {
    return false;
  }

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;
  if (node_data.vk_acceleration_structure_geometries.is_empty()) {
    return false;
  }

  VkAccelerationStructureGeometryTrianglesDataKHR &triangles =
      node_data.vk_acceleration_structure_geometries[0].geometry.triangles;
  triangles.vertexData.deviceAddress = vertex_buffer.device_address_get();
  triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
  triangles.indexData.deviceAddress = 0;

  build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_buffers.add(vertex_buffer.resource());

  node_data.vk_acceleration_structure_build_geometry_info.mode =
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
      vk_acceleration_structure_;
  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  build_acceleration_structure_info_.dst_acceleration_structure = buffer_->resource();
  return enqueue_acceleration_structure_build(
      build_acceleration_structure_info_, update_scratch_, update_scratch_size_, name_get());
}

bool VKBottomLevelAS::apply_compaction(VkAccelerationStructureKHR new_as,
                                       std::unique_ptr<VKBuffer> new_buffer)
{
  VKDevice &device = VKBackend::get().device;
  VkAccelerationStructureDeviceAddressInfoKHR addr_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, new_as};
  const VkDeviceAddress new_addr = device.functions.vkGetAccelerationStructureDeviceAddressKHR(
      device.vk_handle(), &addr_info);
  if (new_addr == 0) {
    if (new_as != VK_NULL_HANDLE) {
      VKDiscardPool::discard_pool_get().discard_acceleration_structure(new_as);
    }
    new_buffer->free();
    return false;
  }
  if (vk_acceleration_structure_ != VK_NULL_HANDLE) {
    VKDiscardPool::discard_pool_get().discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
  }
  if (buffer_->is_allocated()) {
    buffer_->free();
  }
  vk_acceleration_structure_ = new_as;
  buffer_ = std::move(new_buffer);
  vk_device_address_ = new_addr;
  compacted_ = true;
  return true;
}

/** \} */

}  // namespace blender::gpu

void GPU_ray_tracing_blas_compact(blender::Span<blender::gpu::BottomLevelAS *> blases)
{
  using namespace blender;
  using namespace blender::gpu;
  VKContext *context = VKContext::get();
  if (blases.is_empty() || context == nullptr) {
    return;
  }
  VKDevice &device = VKBackend::get().device;
  if (device.submission_failed() || device.functions.vkCreateQueryPool == nullptr ||
      device.functions.vkDestroyQueryPool == nullptr ||
      device.functions.vkCmdWriteAccelerationStructuresPropertiesKHR == nullptr ||
      device.functions.vkCmdCopyAccelerationStructureKHR == nullptr)
  {
    return;
  }

  Vector<VKBottomLevelAS *> candidates;
  candidates.reserve(blases.size());
  for (BottomLevelAS *blas : blases) {
    if (blas != nullptr && blas->can_compact()) {
      candidates.append(static_cast<VKBottomLevelAS *>(blas));
    }
  }
  if (candidates.is_empty()) {
    return;
  }

  VkQueryPoolCreateInfo qp_info = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qp_info.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
  qp_info.queryCount = uint32_t(candidates.size());
  VkQueryPool query_pool = VK_NULL_HANDLE;
  if (device.functions.vkCreateQueryPool(device.vk_handle(), &qp_info, nullptr, &query_pool) !=
      VK_SUCCESS)
  {
    return;
  }

  struct CompactQueryPayload {
    VkQueryPool query_pool = VK_NULL_HANDLE;
    Vector<VkAccelerationStructureKHR> handles;
  };
  auto *query_payload = new CompactQueryPayload();
  query_payload->query_pool = query_pool;
  query_payload->handles.reserve(candidates.size());

  render_graph::VKResourceAccessInfo query_access;
  query_access.buffers.reserve(candidates.size());
  for (VKBottomLevelAS *blas : candidates) {
    query_payload->handles.append(blas->vk_acceleration_structure());
    query_access.buffers.append({blas->vk_buffer(), VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR});
  }

  context->rendering_end();
  {
    render_graph::VKRTDispatchNode::CreateInfo ci(query_access);
    ci.rt_node.user_data = query_payload;
    ci.rt_node.free_fn = [](void *data) { delete static_cast<CompactQueryPayload *>(data); };
    ci.rt_node.record_fn = [](VkCommandBuffer vk_cmd, void *data) {
      const auto *p = static_cast<const CompactQueryPayload *>(data);
      const VolkDeviceTable &funcs = VKBackend::get().device.functions;
      VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
      funcs.vkCmdPipelineBarrier(vk_cmd,
                                 VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 0,
                                 1,
                                 &barrier,
                                 0,
                                 nullptr,
                                 0,
                                 nullptr);
      funcs.vkCmdResetQueryPool(vk_cmd, p->query_pool, 0, uint32_t(p->handles.size()));
      funcs.vkCmdWriteAccelerationStructuresPropertiesKHR(
          vk_cmd,
          uint32_t(p->handles.size()),
          p->handles.data(),
          VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
          p->query_pool,
          0);
    };
    context->render_graph().add_node(ci);
  }

  /* Submit only the active render graph and wait on its timeline rather than draining the
   * entire GPU via GPU_finish(). */
  const TimelineValue query_timeline = context->flush_render_graph(
      RenderGraphFlushFlags::SUBMIT | RenderGraphFlushFlags::RENEW_RENDER_GRAPH);
  const bool queried = query_timeline != 0 && device.wait_for_timeline(query_timeline);

  Vector<VkDeviceSize> compacted_sizes(candidates.size(), 0);
  if (queried) {
    device.functions.vkGetQueryPoolResults(
        device.vk_handle(),
        query_pool,
        0,
        uint32_t(compacted_sizes.size()),
        compacted_sizes.size() * sizeof(VkDeviceSize),
        compacted_sizes.data(),
        sizeof(VkDeviceSize),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
  }
  VKDiscardPool::discard_pool_get().discard_query_pool(query_pool);
  if (!queried) {
    return;
  }

  struct PendingCompact {
    VKBottomLevelAS *blas;
    VkAccelerationStructureKHR new_as;
    std::unique_ptr<VKBuffer> new_buffer;
    VkDeviceSize old_size;
    VkDeviceSize new_size;
  };
  Vector<PendingCompact> pending;
  pending.reserve(candidates.size());
  for (const int i : candidates.index_range()) {
    const VkDeviceSize old_size = candidates[i]->buffer_size_bytes();
    const VkDeviceSize new_size = compacted_sizes[i];
    if (new_size == 0 || new_size >= old_size) {
      continue;
    }
    auto new_buf = std::make_unique<VKBuffer>();
    new_buf->create(new_size,
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                    VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                    0,
                    1.0f,
                    false,
                    "CompactedBLAS");
    if (!new_buf->is_allocated()) {
      continue;
    }
    VkAccelerationStructureCreateInfoKHR create_info = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        nullptr,
        0,
        new_buf->vk_handle(),
        0,
        new_size,
        VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        0};
    VkAccelerationStructureKHR new_as = VK_NULL_HANDLE;
    if (device.functions.vkCreateAccelerationStructureKHR(
            device.vk_handle(), &create_info, nullptr, &new_as) != VK_SUCCESS)
    {
      new_buf->free();
      continue;
    }
    pending.append({candidates[i], new_as, std::move(new_buf), old_size, new_size});
  }

  uint64_t before_bytes = 0;
  uint64_t after_bytes = 0;
  if (!pending.is_empty()) {
    struct CompactCopyPayload {
      Vector<VkCopyAccelerationStructureInfoKHR> copies;
    };
    auto *copy_payload = new CompactCopyPayload();
    copy_payload->copies.reserve(pending.size());

    render_graph::VKResourceAccessInfo copy_access;
    copy_access.buffers.reserve(pending.size() * 2);
    for (const PendingCompact &item : pending) {
      VkCopyAccelerationStructureInfoKHR copy_info = {
          VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
      copy_info.src = item.blas->vk_acceleration_structure();
      copy_info.dst = item.new_as;
      copy_info.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
      copy_payload->copies.append(copy_info);

      copy_access.buffers.append(
          {item.blas->vk_buffer(), VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR});
      copy_access.buffers.append(
          {item.new_buffer->resource(),
           VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_SHADER_WRITE_BIT});
    }

    context->rendering_end();
    {
      render_graph::VKRTDispatchNode::CreateInfo ci(copy_access);
      ci.rt_node.user_data = copy_payload;
      ci.rt_node.free_fn = [](void *data) { delete static_cast<CompactCopyPayload *>(data); };
      ci.rt_node.record_fn = [](VkCommandBuffer vk_cmd, void *data) {
        const auto *p = static_cast<const CompactCopyPayload *>(data);
        const VolkDeviceTable &funcs = VKBackend::get().device.functions;
        VkMemoryBarrier pre_barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        pre_barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        pre_barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        funcs.vkCmdPipelineBarrier(vk_cmd,
                                   VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                   VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                   0,
                                   1,
                                   &pre_barrier,
                                   0,
                                   nullptr,
                                   0,
                                   nullptr);
        for (const VkCopyAccelerationStructureInfoKHR &copy_info : p->copies) {
          funcs.vkCmdCopyAccelerationStructureKHR(vk_cmd, &copy_info);
        }
        VkMemoryBarrier post_barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        post_barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        post_barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        funcs.vkCmdPipelineBarrier(vk_cmd,
                                   VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                   VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   0,
                                   1,
                                   &post_barrier,
                                   0,
                                   nullptr,
                                   0,
                                   nullptr);
      };
      context->render_graph().add_node(ci);
    }

    for (PendingCompact &item : pending) {
      if (item.blas->apply_compaction(item.new_as, std::move(item.new_buffer))) {
        before_bytes += item.old_size;
        after_bytes += item.new_size;
      }
      else {
        VKDiscardPool::discard_pool_get().discard_acceleration_structure(item.new_as);
        if (item.new_buffer) {
          item.new_buffer->free();
        }
      }
    }
  }

  if (std::getenv("EEVEE_PT_DEBUG_RESET") && before_bytes > 0) {
    printf("PTDBG blas_compact count=%d before_MB=%.1f after_MB=%.1f saved_MB=%.1f\n",
           int(pending.size()),
           double(before_bytes) / (1024.0 * 1024.0),
           double(after_bytes) / (1024.0 * 1024.0),
           double(before_bytes - after_bytes) / (1024.0 * 1024.0));
  }
}
