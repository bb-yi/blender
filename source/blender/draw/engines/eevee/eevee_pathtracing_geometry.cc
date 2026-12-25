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
                                                         const int triangle_count,
                                                         const bool allow_update)
{
  /* Geometry build nodes retain the vertex input until GPU execution completes.
   * Non-indexed triangle vertices map 1:1 to sequential primitive indices in the BLAS. */
  GPU_vertbuf_use(&vertices);
  if (blas) {
    BLI_assert(blas_allow_update);
    BLI_assert(cached_tri_count == triangle_count);
    blas->update(vertices);
    return;
  }

  blas_allow_update = allow_update;
  blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("PathTracingObjectBLAS"));
  blas->add_geometry(vertices, allow_update);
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
                (prev.visibility_mask & 0xFFu) != (curr.visibility_mask & 0xFFu);
    }
  }
  /* Compact all newly built static BLASes in one batch before building the TLAS
   * or sharing handles with HWRT shadows. */
  Vector<gpu::BottomLevelAS *> to_compact;
  for (const auto &item : geometry_.items()) {
    if (item.value.blas && item.value.blas->can_compact()) {
      to_compact.append(item.value.blas.get());
    }
  }
  if (!to_compact.is_empty()) {
    GPU_ray_tracing_blas_compact(to_compact);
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
          *blas, instance.object_to_world, uint8_t(instance.visibility_mask & 0xFFu), uint32_t(i));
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
      tlas_->update_instance(
          {i}, instance.object_to_world, uint8_t(instance.visibility_mask & 0xFFu));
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
