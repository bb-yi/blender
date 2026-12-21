/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "GPU_batch.hh"
#include "GPU_framebuffer.hh"
#include "GPU_material.hh"

#include "draw_manager.hh"
#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"

namespace blender::eevee {

bool PathTracingModule::needs_surface_samples(const blender::Material *material) const
{
  if (!enabled_) {
    return false;
  }
  const SyncedMaterialEntry *entry = synced_material_cache_.lookup_ptr(material);
  return entry && (entry->record.surface_grid.z & 3u) != 0u;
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
  const uint index = instances_[sync_mesh_instance_].material_offset + slot;
  if (index >= materials_.size() || (materials_[index].surface_grid.z & 3u) == 0u) {
    return;
  }
  surface_batches_.append({batch, material, handle.res_handle.sub_handle(0).index(), index, count});
}

static constexpr uint surface_extent = 2048;

void PathTracingModule::allocate_surfaces()
{
  /* Reserve one sample for every triangle before distributing the rest. Small objects at
   * the start of the sync must not starve all later materials of their texture data. */
  uint remaining = surface_extent * surface_extent;
  for (const SurfaceBatch &entry : surface_batches_) {
    if (entry.triangles > remaining) {
      inst_.info_append_i18n("PT surface sample budget exceeded");
      continue;
    }
    remaining -= entry.triangles;
    materials_[entry.material_index].surface_grid.y = 1u;
  }
  const uint extra = remaining / std::max(uint(surface_batches_.size()), 1u);
  uint offset = uint(checker_params_.size());
  for (const SurfaceBatch &entry : surface_batches_) {
    uint4 &grid = materials_[entry.material_index].surface_grid;
    if (!grid.y) {
      continue;
    }
    const uint budget = entry.triangles + std::min(extra, 256u << 10);
    while (grid.y < 256u && entry.triangles * grid.y * grid.y * 4u <= budget) {
      grid.y *= 2u;
    }
    grid.x = offset;
    offset += entry.triangles * grid.y * grid.y;
  }
  surface_samples_.resize(std::max(1u, offset));
  if (!checker_params_.is_empty() &&
      !GPU_storagebuf_update_sub(surface_samples_, 0, checker_params_.size() * sizeof(float4),
                                 checker_params_.data()))
  {
    inst_.info_append_i18n("PT checker parameter upload failed");
    for (MaterialRecord &material : materials_) {
      material.surface_grid.z &= ~4u;
    }
  }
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
    surface_pass_.draw_expand(entry.batch, GPU_PRIM_TRIS, 2, 1, entry.triangles * 3u, 0);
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
