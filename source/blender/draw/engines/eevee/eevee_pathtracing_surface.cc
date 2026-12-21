/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>

#include "GPU_batch.hh"
#include "GPU_capabilities.hh"
#include "GPU_framebuffer.hh"
#include "GPU_material.hh"

#include "draw_manager.hh"
#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"
#include "eevee_pathtracing_ray_flags.h"

namespace blender::eevee {

GPUMaterial *PathTracingModule::surface_shader_get(blender::Material *material)
{
  if (!enabled_ || skip_sync_) {
    return nullptr;
  }
  const SyncedMaterialEntry *entry = synced_material_cache_.lookup_ptr(material);
  if (!entry || !entry->record.surface_grid.z) {
    return nullptr;
  }
  const bool deferred = inst_.is_viewport() && !inst_.is_viewport_image_render;
  GPUMaterial *shader = inst_.shaders.material_shader_get(material,
                                                          material->nodetree,
                                                          MAT_PIPE_PT_SURFACE,
                                                          MAT_GEOM_MESH,
                                                          MAT_PROBE_NONE,
                                                          deferred,
                                                          nullptr,
                                                          false);
  const GPUMaterialStatus status = shader ? GPU_material_status(shader) : GPU_MAT_FAILED;
  inst_.telemetry.material_sync_add(
      status == GPU_MAT_QUEUED, false, false, status == GPU_MAT_FAILED, material->id.name + 2);
  if (status == GPU_MAT_SUCCESS) {
    inst_.manager->register_material_resources(shader);
    return shader;
  }
  if (status == GPU_MAT_QUEUED) {
    surface_compile_pending_ = true;
    inst_.materials.queued_shaders_count++;
  }
  else {
    inst_.info_append_i18n("PT surface evaluation failed for material {}", material->id.name + 2);
  }
  return nullptr;
}

void PathTracingModule::sync_surface(const ObjectHandle &handle,
                                     int slot,
                                     gpu::Batch *batch,
                                     GPUMaterial *material)
{
  if (sync_mesh_instance_ < 0 || sync_mesh_instance_ >= instances_.size()) {
    return;
  }
  const ObjectGeometry &geometry = geometry_.lookup(instance_meshes_[sync_mesh_instance_]);
  if (slot >= geometry.material_triangles.size()) {
    return;
  }
  const uint count = geometry.material_triangles[slot];
  if (!count) {
    return;
  }
  const int count_instances = std::min<int>(handle.instances_count(),
                                            instances_.size() - sync_mesh_instance_);
  for (const int i : IndexRange(count_instances)) {
    const uint index = instances_[sync_mesh_instance_ + i].material_offset + slot;
    if (index >= materials_.size() || !materials_[index].surface_grid.z) {
      continue;
    }
    surface_batches_.append({batch, material, handle.res_handle.sub_handle(i).index(), index, count});
  }
}

/* A triangular lattice stores N(N+1)/2 texels. The attachmentless viewport must fit
 * all bounding squares of one material slot in a single draw. */
static constexpr uint surface_detail_budget = (64u << 20) / sizeof(uint4);
static constexpr uint surface_extent = 4096;

void PathTracingModule::allocate_surfaces()
{
  /* Reserve one sample for every triangle before distributing the rest. Small objects at
   * the start of the sync must not starve all later materials of their texture data. */
  uint64_t minimum = 0;
  for (const SurfaceBatch &entry : surface_batches_) {
    uint4 &grid = materials_[entry.material_index].surface_grid;
    const bool two_sided = GPU_material_flag_get(entry.material, GPU_MATFLAG_BACKFACING);
    if (two_sided) {
      grid.z |= PT_SURFACE_TWO_SIDED;
    }
    minimum += uint64_t(entry.triangles) * (two_sided ? 2u : 1u);
  }
  /* Keep at least half the base budget for interpolation on sparse geometry. Otherwise a
   * densely instanced mesh would collapse every low-poly surface to its triangle centroids.
   * Bound growth by the SSBO limit, 1/16 of total memory and a quarter of free memory. */
  const uint64_t max_samples = GPU_max_storage_buffer_size() / sizeof(uint4);
  uint64_t capacity = std::min<uint64_t>(surface_detail_budget, max_samples);
  const uint64_t desired = minimum + surface_detail_budget / 2;
  if (desired > capacity && GPU_mem_stats_supported()) {
    int total_kb, free_kb;
    GPU_mem_stats_get(&total_kb, &free_kb);
    const uint64_t total = uint64_t(std::max(total_kb, 0)) * 1024 / sizeof(uint4);
    const uint64_t available = uint64_t(std::max(free_kb, 0)) * 1024 / sizeof(uint4);
    const uint64_t reuse = surface_samples_.size();
    const uint64_t limit = std::min({max_samples, total / 16, std::max(reuse, available / 4)});
    capacity = std::max(capacity, std::min(desired, limit));
  }
  uint remaining = uint(capacity);
  int skipped = 0;
  for (const SurfaceBatch &entry : surface_batches_) {
    uint4 &grid = materials_[entry.material_index].surface_grid;
    const uint sides = (grid.z & PT_SURFACE_TWO_SIDED) ? 2u : 1u;
    if (entry.triangles > remaining / sides || entry.triangles > surface_extent * surface_extent) {
      skipped++;
      continue;
    }
    remaining -= entry.triangles * sides;
    grid.y = 1u;
  }
  if (skipped) {
    inst_.info_append_i18n("PT surface sample budget exceeded for {} batches", skipped);
  }
  const uint extra = remaining / std::max(uint(surface_batches_.size() - skipped), 1u);
  uint offset = 0;
  for (const SurfaceBatch &entry : surface_batches_) {
    uint4 &grid = materials_[entry.material_index].surface_grid;
    if (!grid.y) {
      continue;
    }
    /* Invert the triangular number. A large plane can spend its share on fine
     * detail, without allocating a full-size tile for every mesh triangle. */
    const uint sides = (grid.z & PT_SURFACE_TWO_SIDED) ? 2u : 1u;
    const uint texels = 1u + extra / (entry.triangles * sides);
    const uint side = uint(std::sqrt(2.0 * double(texels) + 0.25) - 0.5);
    const uint columns = uint(std::ceil(std::sqrt(double(entry.triangles))));
    grid.y = std::min(side, surface_extent / columns);
    grid.x = offset;
    offset += entry.triangles * sides * (grid.y * (grid.y + 1u) / 2u);
  }
  BLI_assert(offset <= capacity);
  surface_samples_.resize(std::max(1u, offset));
}

void PathTracingModule::evaluate_surfaces(draw::View &view)
{
  if (surface_batches_.is_empty()) {
    return;
  }
  constexpr int extent = surface_extent;
  bool topology_changed = false;
  gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
  surface_fb_.ensure(GPU_ATTACHMENT_NONE);
  surface_fb_.ensure(int2(extent));
  surface_pass_.init();
  surface_pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);
  surface_pass_.framebuffer_set(&surface_fb_);
  for (const SurfaceBatch &entry : surface_batches_) {
    const uint4 grid = materials_[entry.material_index].surface_grid;
    if (!grid.y) {
      continue;
    }
    if (!entry.batch->elem || entry.batch->elem->index_len_get() != entry.triangles * 3u) {
      /* A subdivided draw batch can have different topology than the PT mesh. Never use
       * its unrelated corner indices to look up a BLAS hit. */
      materials_[entry.material_index].surface_grid.y = 0;
      material_buf_[entry.material_index] = materials_[entry.material_index];
      topology_changed = true;
      inst_.info_append_i18n("PT material batch differs from traced geometry");
      continue;
    }
    surface_pass_.material_set(*inst_.manager, entry.material, false, inst_.anisotropic_filtering);
    surface_pass_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    surface_pass_.bind_resources(inst_.uniform_data);
    surface_pass_.bind_resources(inst_.sampling);
    surface_pass_.bind_ssbo("pt_surface_samples", &surface_samples_);
    surface_pass_.push_constant("pt_surface_offset", int(grid.x));
    surface_pass_.push_constant("pt_surface_resource", int(entry.resource));
    surface_pass_.push_constant("pt_surface_side", int(grid.y));
    surface_pass_.push_constant("pt_surface_columns", extent / int(grid.y));
    surface_pass_.push_constant("pt_surface_pixel_size", float2(2.0f / float(extent)));
    surface_pass_.push_constant("hit_eval_index_start", int(entry.batch->elem->index_start_get()));
    const int sides = (grid.z & PT_SURFACE_TWO_SIDED) ? 2 : 1;
    for (int side = 0; side < sides; side++) {
      surface_pass_.push_constant("pt_surface_sides", sides);
      surface_pass_.push_constant("pt_surface_face", side);
      surface_pass_.draw_expand(entry.batch, GPU_PRIM_TRIS, 1, 1, entry.triangles * 3u, 0);
    }
  }
  if (topology_changed) {
    material_buf_.push_update();
  }
  surface_pass_.barrier(GPU_BARRIER_SHADER_STORAGE);
  surface_fb_.bind();
  GPU_framebuffer_viewport_set(surface_fb_, 0, 0, extent, extent);
  inst_.manager->submit(surface_pass_, view);
  if (previous) {
    GPU_framebuffer_bind(previous);
  }
  /* Reuse the result across viewport navigation and all samples of this sync. */
  surface_batches_.clear();
}

}  // namespace blender::eevee
