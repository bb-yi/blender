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
#include "eevee_pathtracing_ray_flags.h"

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
  base_instance_count_ = int(instances_.size());
  base_tlas_instances_ = tlas_instances_;
  has_shell_instances_ = false;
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
  Vector<const HardwareRaytraceSceneEntry *> shells;
  for (const HardwareRaytraceSceneEntry &entry : inst_.sync.hardware_raytrace_scene_entries()) {
    if (entry.shell_batch != nullptr && entry.casts_shadow && entry.batch != nullptr &&
        entry.batch->verts[0] != nullptr)
    {
      shells.append(&entry);
    }
  }
  if (shells.is_empty()) {
    if (has_shell_instances_) {
      const int64_t len = std::max(1, base_instance_count_);
      instance_buf_.resize(len);
      pt_forward_casters_buf_.resize(len);
      pt_forward_proxies_buf_.resize(len);
      if (base_material_count_ > 0) {
        material_buf_.resize(base_material_count_);
        material_buf_.push_update();
        data_buf_.material_count = uint(base_material_count_);
      }
      shadow_replay_entries_.resize(base_replay_entry_count_);
      if (!base_shadow_replay_map_.is_empty()) {
        shadow_replay_map_.resize(std::max<int64_t>(1, base_shadow_replay_map_.size()));
        std::copy_n(base_shadow_replay_map_.data(),
                    base_shadow_replay_map_.size(),
                    shadow_replay_map_.data());
        shadow_replay_map_.push_update();
      }
      has_transparent_shadows_ = base_has_transparent_shadows_;
      if (tlas_) {
        retired_tlas_.append({std::move(tlas_), 4});
      }
      tlas_instances_ = base_tlas_instances_;
      tlas_ = gpu::TopLevelASPtr(GPU_ray_tracing_tlas_alloc("EEVEEPathTracingTLAS"));
      for (const int i : tlas_instances_.index_range()) {
        const InstanceRecord &ir = instance_buf_[i];
        tlas_->add_instance(
            *tlas_instances_[i], ir.object_to_world, uint8_t(ir.visibility_mask & 0xFFu), uint32_t(i));
      }
      tlas_->build();
      instance_buf_.push_update();
      pt_forward_casters_buf_.push_update();
      pt_forward_proxies_buf_.push_update();
      data_buf_.instance_count = uint(base_instance_count_);
      data_buf_.push_update();
      has_shell_instances_ = false;
    }
    return;
  }

  shell_sync_id_++;
  const int total_instances = base_instance_count_ + int(shells.size());
  instance_buf_.resize(std::max(1, total_instances));
  pt_forward_casters_buf_.resize(std::max(1, total_instances));
  pt_forward_proxies_buf_.resize(std::max(1, total_instances));
  shadow_replay_entries_.resize(base_replay_entry_count_);
  Vector<uint32_t> replay_map = base_shadow_replay_map_;
  if (replay_map.size() < base_material_count_) {
    replay_map.resize(base_material_count_, 0xFFFFFFFFu);
  }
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
    if (layout_match) {
      if (has_elem) {
        sg.blas->update(*elem, *positions);
      }
      else {
        sg.blas->update(*positions);
      }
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
      sg.blas->build();
      sg.vertex_count = vertex_count;
      sg.index_count = index_count;
      sg.index_start = index_start;
      sg.index_base = index_base;
      sg.has_elem = has_elem;
    }
    sg.last_used_sync = shell_sync_id_;
    shell_blases.append(sg.blas.get());

    const int dst = base_instance_count_ + i;
    const bool transparent_shell = (entry.shadow_tint_material != nullptr) ||
                                   ((entry.shadow_material.flags &
                                     (GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA |
                                      GPU_HARDWARE_RAYTRACE_DYNAMIC_SHADOW_TINT)) != 0u);
    uint shell_mat_offset = 0u;
    if (transparent_shell && entry.shadow_tint_material != nullptr) {
      shell_mat_offset = uint(base_material_count_ + shell_materials.size());
      MaterialRecord sm = {};
      sm.base_color = float4(1.0f);
      sm.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
      sm.extra_params = float4(0.0f, 0.0f, 0.0f, 1.0f);
      sm.tex_indices0 = int4(-1);
      sm.tex_indices1 = int4(-1);
      sm.flags = PT_MAT_FLAG_TRANSPARENT_SHADOW | PT_MAT_FLAG_SHADOW_MATERIAL_ALPHA;
      shell_materials.append(sm);
      const uint32_t replay_id = uint32_t(shadow_replay_entries_.size());
      ShadowReplayEntry re;
      re.batch = batch;
      re.material = entry.shadow_tint_material;
      re.resource_handle = entry.resource_handle;
      re.pt_instance_id = uint32_t(dst);
      re.material_slot = entry.material_slot;
      re.triangles = has_elem ? int(index_count / 3u) : int(vertex_count / 3u);
      re.is_shell = true;
      re.material_alpha = true;
      re.dynamic_tint = false;
      shadow_replay_entries_.append(re);
      replay_map.append(replay_id);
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
    instance_buf_[dst] = ir;

    ForwardCasterEntry caster = {};
    caster.identity = uint4(ir.flags, ir.blocker_shadow_set & 0xFFu, 0u, 0u);
    pt_forward_casters_buf_[dst] = caster;

    ForwardProxyEntry proxy = {};
    proxy.color_alpha = float4(1.0f);
    proxy.params = float4(0.5f, 0.0f, 0.0f, 1.5f);
    proxy.flags_cutoff = float4(float(entry.shadow_material.flags), 0.0f, 0.0f, 0.0f);
    pt_forward_proxies_buf_[dst] = proxy;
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
  shadow_replay_map_.resize(std::max<int64_t>(1, replay_map.size()));
  if (!replay_map.is_empty()) {
    std::copy_n(replay_map.data(), replay_map.size(), shadow_replay_map_.data());
  }
  else {
    shadow_replay_map_[0] = 0xFFFFFFFFu;
  }
  shadow_replay_map_.push_update();

  /* Retire stale shell BLASes. */
  Vector<ShellKey> stale_shells;
  for (const auto &item : shell_geometry_.items()) {
    if (item.value.last_used_sync != shell_sync_id_) {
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
    tlas_ = gpu::TopLevelASPtr(GPU_ray_tracing_tlas_alloc("EEVEEPathTracingTLAS"));
    for (const int i : tlas_instances_.index_range()) {
      const InstanceRecord &ir = instance_buf_[i];
      tlas_->add_instance(
          *tlas_instances_[i], ir.object_to_world, uint8_t(ir.visibility_mask & 0xFFu), uint32_t(i));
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
  tlas_->build();
  instance_buf_.push_update();
  pt_forward_casters_buf_.push_update();
  pt_forward_proxies_buf_.push_update();
  data_buf_.instance_count = uint(total_instances);
  data_buf_.push_update();
  has_shell_instances_ = true;
}

}  // namespace blender::eevee
