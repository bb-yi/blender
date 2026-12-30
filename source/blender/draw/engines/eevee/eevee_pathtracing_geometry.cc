/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "BKE_mesh.hh"
#include "BLI_bounds.hh"
#include "BLI_math_vector.hh"
#include "BLI_task.hh"
#include "BLI_time.hh"

#include "GPU_vertex_format.hh"

#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"
#include "eevee_pathtracing_ray_flags.h"

namespace blender::eevee {

bool PathTracingModule::ObjectGeometry::upload_triangles(gpu::VertBuf &vertices,
                                                         const int triangle_count,
                                                         const bool allow_update)
{
  /* Geometry build nodes retain the vertex input until GPU execution completes.
   * Non-indexed triangle vertices map 1:1 to sequential primitive indices in the BLAS. */
  GPU_vertbuf_use(&vertices);
  if (blas) {
    BLI_assert(blas_allow_update);
    BLI_assert(cached_tri_count == triangle_count);
    return blas->update(vertices);
  }

  blas_allow_update = allow_update;
  blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("PathTracingObjectBLAS"));
  blas->add_geometry(vertices, allow_update);
  if (!blas->build()) {
    return false;
  }
  cached_tri_count = triangle_count;
  return true;
}

bool PathTracingModule::ObjectGeometry::upload_indexed_triangles(gpu::IndexBuf &indices,
                                                                 gpu::VertBuf &vertices,
                                                                 const int triangle_count,
                                                                 const bool allow_update)
{
  /* Indexed triangle buffers preserve sequential triangle order so primitive_index matches
   * local_primitives/local_tri_aux 1:1 while cutting ribbon vertex storage by ~3x. */
  GPU_vertbuf_use(&vertices);
  GPU_indexbuf_use(&indices);
  if (blas) {
    BLI_assert(blas_allow_update);
    BLI_assert(cached_tri_count == triangle_count);
    return blas->update(indices, vertices);
  }

  blas_allow_update = allow_update;
  blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("PathTracingIndexedBLAS"));
  blas->add_geometry(indices, vertices, allow_update);
  if (!blas->build()) {
    return false;
  }
  cached_tri_count = triangle_count;
  return true;
}

bool PathTracingModule::upload_mesh_geometry(ObjectGeometry &geometry,
                                            const GeometryKey &key,
                                            const Mesh &mesh,
                                            double *r_vertices_end)
{
  const Span<float3> positions = mesh.vert_positions();
  const Span<int> corner_verts = mesh.corner_verts();
  const Span<int3> corner_tris = mesh.corner_tris();
  const int triangle_count = int(corner_tris.size());
  if (!geometry.blas_allow_update) {
    const GeometryKey owner_key = static_mesh_inputs_.lookup_or_add(
        MeshPositionKey{positions, corner_verts, corner_tris}, key);
    if (owner_key != key) {
      const ObjectGeometry &owner = geometry_.lookup(owner_key);
      BLI_assert(owner.blas && !owner.blas_allow_update);
      geometry.blas = owner.blas;
      geometry.cached_tri_count = owner.cached_tri_count;
      geometry.local_min = owner.local_min;
      geometry.local_max = owner.local_max;
      if (r_vertices_end) {
        *r_vertices_end = BLI_time_now_seconds();
      }
      return true;
    }
  }
  /* A static indexed BLAS uses 12 bytes per vertex plus at most 12 per triangle.
   * Refit uses the fixed non-indexed format, since the connectivity and index width can
   * change even if triangle_count stays constant. Promotion always recreates the BLAS. */
  const bool indexed = !geometry.blas_allow_update &&
                       positions.size() < int64_t(triangle_count) * 2;
  const int vertex_count = indexed ? int(positions.size()) : triangle_count * 3;
  const GPUVertFormat format = GPU_vertformat_from_attribute(
      "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  gpu::VertBufPtr vertices(GPU_vertbuf_create_with_format(format));
  vertices->allocate(vertex_count);
  MutableSpan<float3> verts = vertices->data<float3>();
  GPUIndexBufBuilder builder;
  MutableSpan<uint32_t> indices;
  if (indexed) {
    verts.copy_from(positions);
    GPU_indexbuf_init(&builder, GPU_PRIM_TRIS, triangle_count, vertex_count);
    indices = GPU_indexbuf_get_data(&builder);
  }
  /* Only bound vertices referenced by triangles. Each worker fills the same BLAS indices as
   * the primitive table below, regardless of the order in which the ranges finish. */
  const Bounds<float3> local_bounds = threading::parallel_reduce(
      corner_tris.index_range(),
      512,
      Bounds<float3>(float3(1e30f), float3(-1e30f)),
      [&](const IndexRange range, Bounds<float3> local) {
        for (const int tri_index : range) {
          const int3 &tri = corner_tris[tri_index];
          for (int k = 0; k < 3; k++) {
            const int vi = corner_verts[tri[k]];
            const float3 &p = positions[vi];
            if (indexed) {
              indices[tri_index * 3 + k] = uint32_t(vi);
            }
            else {
              verts[tri_index * 3 + k] = p;
            }
            local.min = math::min(local.min, p);
            local.max = math::max(local.max, p);
          }
        }
        return local;
      },
      [](const Bounds<float3> &a, const Bounds<float3> &b) { return bounds::merge(a, b); });
  geometry.local_min = local_bounds.min;
  geometry.local_max = local_bounds.max;
  if (r_vertices_end) {
    *r_vertices_end = BLI_time_now_seconds();
  }
  if (indexed) {
    gpu::IndexBufPtr ibuf(GPU_indexbuf_build_ex(&builder, 0, vertex_count - 1, false));
    return geometry.upload_indexed_triangles(*ibuf, *vertices, triangle_count, false);
  }
  return geometry.upload_triangles(*vertices, triangle_count, geometry.blas_allow_update);
}

bool PathTracingModule::sync_acceleration_structure()
{
  /* An instance index is also its shader-visible material/primitive record index. Refit only
   * if every slot still references the same BLAS, including duplicates and hair. */
  BLI_assert(instance_meshes_.size() == instances_.size());
  bool rebuild = !tlas_ || tlas_instances_.size() != instances_.size();
  /* An in-place BLAS update can move the bounds without changing the instance. */
  bool update = primitives_dirty_ || curve_segs_dirty_;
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
  if ((rebuild || update) && !tlas_->build()) {
    return false;
  }
  base_instance_count_ = int(instances_.size());
  base_tlas_instances_ = tlas_instances_;
  base_instance_meshes_ = instance_meshes_;
  has_shell_instances_ = false;
  shell_sync_id_ = 0;
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf("PTDBG tlas=%s instances=%d unique_geometry=%d upload_triangles=%d\n",
           rebuild ? "build" : (update ? "update" : "reuse"),
           int(instances_.size()),
           int(geometry_.size()),
           int(primitives_dirty_));
  }
  return true;
}

void PathTracingModule::sync_shadow_shells()
{
  if (!enabled_ && !scene_only_) {
    return;
  }
  /* Shell positions are generated once per hardware scene sync. Reuse the matching
   * TLAS and buffers across samples, including when there are no shell casters. */
  const uint64_t generation = inst_.sync.hardware_raytrace_sync_generation();
  if (shell_sync_id_ == generation) {
    return;
  }
  Vector<const HardwareRaytraceSceneEntry *> shells;
  for (const HardwareRaytraceSceneEntry &entry : inst_.sync.hardware_raytrace_scene_entries()) {
    if (entry.shell_batch != nullptr && entry.casts_shadow && entry.batch != nullptr &&
        entry.batch->verts[0] != nullptr)
    {
      shells.append(&entry);
    }
  }
  auto allocate_shell_tlas = [&]() {
    tlas_ = gpu::TopLevelASPtr(GPU_ray_tracing_tlas_alloc("EEVEEPathTracingTLAS"));
    for (const int i : tlas_instances_.index_range()) {
      const InstanceRecord &ir = instance_buf_[i];
      const gpu::InstanceID slot = tlas_->add_instance(
          *tlas_instances_[i], ir.object_to_world, uint8_t(ir.visibility_mask & 0xFFu), uint32_t(i));
      if (slot.id != i) {
        return false;
      }
    }
    return true;
  };
  if (shells.is_empty()) {
    if (has_shell_instances_) {
      const int64_t len = std::max(1, base_instance_count_);
      instance_buf_.resize(len);
      if (base_material_count_ > 0) {
        material_buf_.resize(base_material_count_);
        material_buf_.push_update();
        data_buf_.material_count = uint(base_material_count_);
      }
      has_transparent_shadows_ = base_has_transparent_shadows_;
      if (tlas_) {
        retired_tlas_.append({std::move(tlas_), 4});
      }
      tlas_instances_ = base_tlas_instances_;
      if (!allocate_shell_tlas() || !tlas_->build()) {
        fail_upload("failed to restore TLAS after removing shadow shells");
        return;
      }
      instance_buf_.push_update();
      data_buf_.instance_count = uint(base_instance_count_);
      data_buf_.push_update();
      has_shell_instances_ = false;
    }
    shell_sync_id_ = generation;
    return;
  }

  const int total_instances = base_instance_count_ + int(shells.size());
  instance_buf_.resize(std::max(1, total_instances));
  Vector<MaterialRecord> shell_materials;
  bool any_transparent_shell = false;

  Vector<const gpu::BottomLevelAS *> shell_blases;
  shell_blases.reserve(shells.size());
  for (const int i : shells.index_range()) {
    const HardwareRaytraceSceneEntry &entry = *shells[i];
    gpu::Batch *batch = entry.batch;
    gpu::VertBuf *positions = batch->verts[0];
    gpu::IndexBuf *elem = batch->elem;
    GPU_vertbuf_use(positions);
    const uint32_t vertex_count = uint32_t(GPU_vertbuf_get_vertex_len(positions));
    const bool has_elem = (elem != nullptr);
    const uint32_t index_count = has_elem ? uint32_t(elem->index_len_get()) : 0u;
    const uint32_t index_start = has_elem ? uint32_t(elem->index_start_get()) : 0u;
    const int32_t index_base = has_elem ? int32_t(elem->index_base_get()) : 0;

    const ShellKey key{entry.object_key, entry.material_slot};
    ShellGeometry &sg = shell_geometry_.lookup_or_add(key, ShellGeometry{});
    const bool layout_match = sg.blas && sg.has_elem == has_elem &&
                              sg.vertex_count == vertex_count &&
                              sg.index_count == index_count &&
                              sg.index_start == index_start &&
                              sg.index_base == index_base;
    bool ready;
    if (layout_match) {
      ready = has_elem ? sg.blas->update(*elem, *positions) : sg.blas->update(*positions);
    }
    else {
      if (sg.blas) {
        retired_geometry_.append({std::move(sg.blas), 4});
      }
      sg.blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("PathTracingShellBLAS"));
      if (has_elem) {
        sg.blas->add_geometry(*elem, *positions, true);
      }
      else {
        sg.blas->add_geometry(*positions, true);
      }
      ready = sg.blas->build();
      sg.vertex_count = vertex_count;
      sg.index_count = index_count;
      sg.index_start = index_start;
      sg.index_base = index_base;
      sg.has_elem = has_elem;
    }
    if (!ready) {
      retired_geometry_.append({std::move(sg.blas), 4});
      shell_geometry_.remove(key);
      fail_upload("failed to build shadow shell BLAS");
      return;
    }
    sg.last_used_sync = generation;
    shell_blases.append(sg.blas.get());

    const int dst = base_instance_count_ + i;
    const bool skip_shell = (entry.shadow_material.flags & GPU_HARDWARE_RAYTRACE_NO_SHADOW) != 0u;
    const float shell_alpha = std::clamp(entry.shadow_material.alpha, 0.0f, 1.0f);
    const bool transparent_shell = skip_shell || (shell_alpha < 0.999f);
    uint shell_mat_offset = 0u;
    if (transparent_shell) {
      shell_mat_offset = uint(base_material_count_ + shell_materials.size());
      MaterialRecord sm = {};
      sm.base_color = float4(1.0f);
      sm.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
      sm.extra_params = float4(0.0f, 0.0f, 0.0f, skip_shell ? 0.0f : shell_alpha);
      sm.tex_indices0 = int4(-1);
      sm.tex_indices1 = int4(-1);
      sm.flags = PT_MAT_FLAG_TRANSPARENT_SHADOW | PT_MAT_FLAG_HAS_ALPHA |
                 (skip_shell ? PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP : 0u);
      shell_materials.append(sm);
      any_transparent_shell = true;
    }
    InstanceRecord ir = {};
    ir.object_to_world = entry.object_to_world;
    ir.prev_object_to_world = entry.object_to_world;
    ir.primitive_offset = 0u;
    ir.primitive_count = has_elem ? (index_count / 3u) : (vertex_count / 3u);
    ir.material_offset = shell_mat_offset;
    ir.object_id = 0u;
    ir.visibility_mask = (transparent_shell ? 0x02u : 0x01u) | PT_INST_FLAG_SHADOW_SHELL;
    ir.flags = entry.resource_handle.index();
    ir.blocker_shadow_set = entry.shadow_blocker_set & 0xFFu;
    ir._pad_emissive_link = uint2(0xFFFFFFFFu, 0u);
    instance_buf_[dst] = ir;
  }

  has_transparent_shadows_ = base_has_transparent_shadows_ || any_transparent_shell;
  if (!shell_materials.is_empty()) {
    const int total_mats = base_material_count_ + int(shell_materials.size());
    material_buf_.resize(std::max(1, total_mats));
    for (const int s : shell_materials.index_range()) {
      material_buf_[base_material_count_ + s] = shell_materials[s];
    }
    material_buf_.push_update();
    data_buf_.material_count = uint(total_mats);
  }
  else if (int(material_buf_.size()) != std::max(1, base_material_count_) && base_material_count_ > 0) {
    material_buf_.resize(base_material_count_);
    material_buf_.push_update();
    data_buf_.material_count = uint(base_material_count_);
  }

  /* Retire stale shell BLASes. */
  Vector<ShellKey> stale_shells;
  for (const auto &item : shell_geometry_.items()) {
    if (item.value.last_used_sync != generation) {
      stale_shells.append(item.key);
    }
  }
  for (const ShellKey &k : stale_shells) {
    if (ShellGeometry *sg = shell_geometry_.lookup_ptr(k)) {
      if (sg->blas) {
        retired_geometry_.append({std::move(sg->blas), 4});
      }
    }
    shell_geometry_.remove(k);
  }

  bool rebuild_tlas = !tlas_ || tlas_instances_.size() != total_instances;
  if (!rebuild_tlas) {
    for (const int i : base_tlas_instances_.index_range()) {
      if (tlas_instances_[i] != base_tlas_instances_[i]) {
        rebuild_tlas = true;
        break;
      }
    }
  }
  if (!rebuild_tlas) {
    for (const int i : shell_blases.index_range()) {
      if (tlas_instances_[base_instance_count_ + i] != shell_blases[i]) {
        rebuild_tlas = true;
        break;
      }
    }
  }

  if (rebuild_tlas) {
    if (tlas_) {
      retired_tlas_.append({std::move(tlas_), 4});
    }
    tlas_instances_ = base_tlas_instances_;
    for (const gpu::BottomLevelAS *sblas : shell_blases) {
      tlas_instances_.append(sblas);
    }
    if (!allocate_shell_tlas()) {
      fail_upload("failed to allocate shadow shell TLAS instances");
      return;
    }
  }
  else {
    for (const int i : shells.index_range()) {
      const int dst = base_instance_count_ + i;
      const InstanceRecord &ir = instance_buf_[dst];
      tlas_->update_instance(
          {dst}, ir.object_to_world, uint8_t(ir.visibility_mask & 0xFFu));
    }
  }
  if (!tlas_->build()) {
    fail_upload("failed to build shadow shell TLAS");
    return;
  }
  instance_buf_.push_update();
  data_buf_.instance_count = uint(total_instances);
  data_buf_.push_update();
  has_shell_instances_ = true;
  shell_sync_id_ = generation;
}

}  // namespace blender::eevee
