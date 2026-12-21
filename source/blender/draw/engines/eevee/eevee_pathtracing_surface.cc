/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>

#include "GPU_batch.hh"
#include "GPU_framebuffer.hh"
#include "GPU_material.hh"

#include "draw_manager.hh"
#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"

namespace blender::eevee {

bool PathTracingModule::needs_surface_samples(const blender::Material *material) const
{
  if (!enabled_ || skip_sync_) {
    return false;
  }
  const SyncedMaterialEntry *entry = synced_material_cache_.lookup_ptr(material);
  return entry && entry->record.surface_grid.z != 0u;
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
  if (index >= materials_.size() || !materials_[index].surface_grid.z) {
    return;
  }
  surface_batches_.append({batch, material, handle.res_handle.sub_handle(0).index(), index, count});
}

/* A triangular lattice stores N(N+1)/2 texels. Keep the 64 MiB SSBO budget and
 * use an attachmentless viewport large enough for the bounding squares. */
static constexpr uint surface_capacity = (64u << 20) / sizeof(uint4);
static constexpr uint surface_extent = 4096;

void PathTracingModule::allocate_surfaces()
{
  /* Reserve one sample for every triangle before distributing the rest. Small objects at
   * the start of the sync must not starve all later materials of their texture data. */
  uint remaining = surface_capacity;
  for (const SurfaceBatch &entry : surface_batches_) {
    if (entry.triangles > remaining) {
      inst_.info_append_i18n("PT surface sample budget exceeded");
      continue;
    }
    remaining -= entry.triangles;
    materials_[entry.material_index].surface_grid.y = 1u;
  }
  const uint extra = remaining / std::max(uint(surface_batches_.size()), 1u);
  uint offset = 0;
  for (const SurfaceBatch &entry : surface_batches_) {
    uint4 &grid = materials_[entry.material_index].surface_grid;
    if (!grid.y) {
      continue;
    }
    /* Invert the triangular number. A large plane can spend its share on fine
     * detail, without allocating a full-size tile for every mesh triangle. */
    const uint texels = 1u + extra / entry.triangles;
    const uint side = uint(std::sqrt(2.0 * double(texels) + 0.25) - 0.5);
    const uint columns = uint(std::ceil(std::sqrt(double(entry.triangles))));
    grid.y = std::min(side, surface_extent / columns);
    grid.x = offset;
    offset += entry.triangles * (grid.y * (grid.y + 1u) / 2u);
  }
  BLI_assert(offset <= surface_capacity);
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
    surface_pass_.draw_expand(entry.batch, GPU_PRIM_TRIS, 1, 1, entry.triangles * 3u, 0);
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
