/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <cstdio>
#include <cstdlib>

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"

namespace blender::eevee {

void PathTracingModule::ObjectGeometry::upload_triangles(gpu::VertBuf &vertices,
                                                         const int triangle_count)
{
  /* Geometry build nodes retain the vertex input until GPU execution completes. Only the
   * sequential index buffer is needed again on a subsequent refit. */
  GPU_vertbuf_use(&vertices);
  if (blas) {
    /* Mesh and hair both use a fixed, sequential index buffer. With the same number of
     * triangles, a deformation only changes their positions and their bounds. */
    BLI_assert(cached_tri_count == triangle_count);
    blas->update(*index_buffer, vertices);
    return;
  }

  const int vertex_count = triangle_count * 3;
  Vector<uint32_t> indices(vertex_count);
  for (const int i : indices.index_range()) {
    indices[i] = uint32_t(i);
  }
  index_buffer = gpu::IndexBufPtr(GPU_indexbuf_build_from_memory(
      GPU_PRIM_TRIS, indices.data(), triangle_count, 0, vertex_count - 1, false));
  GPU_indexbuf_use(index_buffer.get());
  blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("PathTracingObjectBLAS"));
  blas->add_geometry(*index_buffer, vertices, true);
  blas->build();
  cached_tri_count = triangle_count;
}

bool PathTracingModule::sync_acceleration_structure()
{
  /* An instance index is also its shader-visible material/primitive record index. Refit only
   * if every slot still references the same BLAS, including duplicates and hair. */
  BLI_assert(instance_meshes_.size() == instances_.size());
  bool rebuild = !tlas_ || tlas_instances_.size() != instances_.size();
  bool update = primitives_dirty_;
  if (!rebuild) {
    for (const int i : instances_.index_range()) {
      if (tlas_instances_[i] != geometry_.lookup(instance_meshes_[i]).blas.get()) {
        rebuild = true;
        break;
      }
      const InstanceRecord &prev = instance_buf_[i];
      const InstanceRecord &curr = instances_[i];
      update |= prev.object_to_world != curr.object_to_world ||
                prev.visibility_mask != curr.visibility_mask;
    }
  }
  if (rebuild) {
    if (tlas_) {
      retired_tlas_.append({std::move(tlas_), 4});
    }
    tlas_instances_.clear();
    tlas_ = gpu::TopLevelASPtr(GPU_ray_tracing_tlas_alloc("EEVEEPathTracingTLAS"));
    for (const int i : instances_.index_range()) {
      const gpu::BottomLevelAS *blas = geometry_.lookup(instance_meshes_[i]).blas.get();
      const InstanceRecord &instance = instances_[i];
      const gpu::InstanceID slot = tlas_->add_instance(
          *blas, instance.object_to_world, uint8_t(instance.visibility_mask), uint32_t(i));
      if (slot.id != i) {
        inst_.raytracing.report_hardware_shadow_error("failed to allocate PT instance");
        tlas_.reset();
        tlas_instances_.clear();
        return false;
      }
      tlas_instances_.append(blas);
    }
  }
  else if (update) {
    for (const int i : instances_.index_range()) {
      const InstanceRecord &instance = instances_[i];
      tlas_->update_instance({i}, instance.object_to_world, uint8_t(instance.visibility_mask));
    }
  }
  if (rebuild || update) {
    tlas_->build();
  }
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf("PTDBG tlas=%s instances=%d unique_geometry=%d upload_triangles=%d\n",
           rebuild ? "build" : (update ? "update" : "reuse"),
           int(instances_.size()),
           int(geometry_.size()),
           int(primitives_dirty_));
  }
  return true;
}

}  // namespace blender::eevee
