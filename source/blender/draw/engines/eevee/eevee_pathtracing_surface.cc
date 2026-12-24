/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>

#include "BKE_material.hh"
#include "BLI_time.hh"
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
  if (!enabled_ || (skip_sync_ && !refresh_view_surfaces_)) {
    return nullptr;
  }
  SyncedMaterialEntry *entry = synced_material_cache_.lookup_ptr(material);
  if (!entry || !entry->record.surface_grid.z) {
    return nullptr;
  }
  if (skip_sync_ && !entry->view_dependent) {
    return nullptr;
  }
  const bool deferred = inst_.is_viewport() && !inst_.is_viewport_image_render;
  ShaderModule::MaterialShaderRequest request;
  request.pipeline_type = MAT_PIPE_PT_SURFACE;
  request.geometry_type = MAT_GEOM_MESH;
  request.probe_capture = MAT_PROBE_NONE;
  request.deferred_compilation = deferred;
  request.use_outline = false;
  GPUMaterial *shader = inst_.shaders.material_shader_get(material, material->nodetree, request);
  const GPUMaterialStatus status = shader ? GPU_material_status(shader) : GPU_MAT_FAILED;
  inst_.telemetry.material_sync_add(
      status == GPU_MAT_QUEUED, false, false, status == GPU_MAT_FAILED, material->id.name + 2);
  if (status == GPU_MAT_SUCCESS) {
    if (!skip_sync_ && GPU_material_flag_get(shader, GPU_MATFLAG_VIEW_DEPENDENT)) {
      entry->view_dependent = true;
      const uint32_t mat_uid = material->id.orig_id ? material->id.orig_id->session_uid :
                                                      material->id.session_uid;
      if (PersistentMaterialEntry *pers = persistent_material_cache_.lookup_ptr(mat_uid)) {
        pers->entry.view_dependent = true;
      }
    }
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
  if (skip_sync_) {
    if (!refresh_view_surfaces_ || !GPU_material_flag_get(material, GPU_MATFLAG_VIEW_DEPENDENT)) {
      return;
    }
    for (const int i : IndexRange(handle.instances_count())) {
      const SyncedSurfaceObject *obj = surface_object_map_.lookup_ptr(draw::ObjectKey(handle, i));
      if (!obj) {
        continue;
      }
      const ObjectGeometry *geometry = geometry_.lookup_ptr(obj->geom_key);
      if (!geometry || slot >= geometry->material_triangles.size()) {
        continue;
      }
      const uint count = geometry->material_triangles[slot];
      if (!count) {
        continue;
      }
      const uint index = obj->material_offset + slot;
      if (index >= materials_.size() || !materials_[index].surface_grid.y ||
          !(materials_[index].surface_grid.z & PT_SURFACE_VIEW_DEPENDENT))
      {
        continue;
      }
      surface_batches_.append({batch, material, handle.res_handle.sub_handle(i).index(), index, count});
    }
    return;
  }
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
  const bool geom_updated = (geometry.geometry_update_sync == sync_id_);
  const blender::Material *slot_mat = inst_.materials.material_override ?
                                          inst_.materials.material_override :
                                          BKE_object_material_get_eval(handle.object, slot + 1);
  const SyncedMaterialEntry *mat_entry = slot_mat ? synced_material_cache_.lookup_ptr(slot_mat) :
                                                    nullptr;
  const bool mat_dirty = mat_entry && mat_entry->material_dirty;
  const bool ob_dirty = geom_updated || mat_dirty ||
                        ((handle.recalc &
                          (ID_RECALC_GEOMETRY | ID_RECALC_TRANSFORM | ID_RECALC_SHADING)) != 0);
  for (const int i : IndexRange(count_instances)) {
    const uint index = instances_[sync_mesh_instance_ + i].material_offset + slot;
    if (index >= materials_.size() || !materials_[index].surface_grid.z) {
      continue;
    }
    surface_batches_.append({batch,
                             material,
                             handle.res_handle.sub_handle(i).index(),
                             index,
                             count,
                             draw::ObjectKey(handle, i),
                             slot,
                             !ob_dirty});
  }
}

/* A triangular lattice stores N(N+1)/2 texels. The attachmentless viewport must fit
 * all bounding squares of one material slot in a single draw. */
static constexpr uint surface_detail_budget = (64u << 20) / sizeof(uint4);
static constexpr uint surface_extent = 4096;

void PathTracingModule::allocate_surfaces()
{
  if (surface_batches_.is_empty()) {
    prev_surface_alloc_.clear();
    surface_cache_valid_ = true;
    surface_global_dirty_ = false;
  }
  /* Reserve one sample for every triangle before distributing the rest. Small objects at
   * the start of the sync must not starve all later materials of their texture data. */
  uint64_t minimum = 0;
  for (const SurfaceBatch &entry : surface_batches_) {
    uint4 &grid = materials_[entry.material_index].surface_grid;
    const bool two_sided = GPU_material_flag_get(entry.material, GPU_MATFLAG_BACKFACING);
    if (two_sided) {
      grid.z |= PT_SURFACE_TWO_SIDED;
    }
    if (GPU_material_flag_get(entry.material, GPU_MATFLAG_VIEW_DEPENDENT)) {
      grid.z |= PT_SURFACE_VIEW_DEPENDENT;
      has_view_dependent_surfaces_ = true;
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
  const int64_t target_size = std::max<int64_t>(1, int64_t(offset));
  if (target_size != prev_surface_samples_size_) {
    surface_global_dirty_ = true;
  }
  surface_samples_.resize(target_size);
  prev_surface_samples_size_ = target_size;
}

void PathTracingModule::evaluate_surfaces(draw::View &view)
{
  if (surface_batches_.is_empty()) {
    return;
  }
  const CameraData &cam = inst_.camera.data_get();
  const bool view_changed =
      !has_surface_view_ || cam.viewmat != last_surface_viewmat_ ||
      cam.winmat != last_surface_winmat_ || cam.uv_scale != last_surface_uv_scale_ ||
      cam.uv_bias != last_surface_uv_bias_ ||
      inst_.film.film_extent_get() != last_surface_film_extent_ ||
      inst_.film.render_extent_original_get() != last_surface_render_extent_;
  const bool view_only_refresh = refresh_view_surfaces_;
  Vector<const SurfaceBatch *> batches_to_draw;
  batches_to_draw.reserve(surface_batches_.size());
  int skipped_count = 0;
  if (!view_only_refresh) {
    Map<SurfaceCacheKey, CachedSurfaceAlloc> next_alloc;
    next_alloc.reserve(surface_batches_.size());
    for (const SurfaceBatch &entry : surface_batches_) {
      const uint4 grid = materials_[entry.material_index].surface_grid;
      if (!grid.y) {
        continue;
      }
      const SurfaceCacheKey key{entry.object_key, entry.slot};
      next_alloc.add_overwrite(key, {grid, entry.triangles, entry.material});
      const bool can_skip = surface_cache_valid_ && !surface_global_dirty_ &&
                            entry.is_static_clean &&
                            !((grid.z & PT_SURFACE_VIEW_DEPENDENT) && view_changed);
      if (can_skip) {
        if (const CachedSurfaceAlloc *prev = prev_surface_alloc_.lookup_ptr(key)) {
          if (prev->grid == grid && prev->triangles == entry.triangles &&
              prev->material == entry.material)
          {
            skipped_count++;
            continue;
          }
        }
      }
      batches_to_draw.append(&entry);
    }
    prev_surface_alloc_ = std::move(next_alloc);
  }
  else {
    for (const SurfaceBatch &entry : surface_batches_) {
      const uint4 grid = materials_[entry.material_index].surface_grid;
      if (!grid.y) {
        continue;
      }
      batches_to_draw.append(&entry);
    }
  }
  if (batches_to_draw.is_empty()) {
    if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
      printf("PTDBG surfaces mode=%s drawn=0 skipped=%d total=%d\n",
             view_only_refresh ? "view" : "sync",
             skipped_count,
             int(surface_batches_.size()));
    }
    if (!view_only_refresh) {
      surface_cache_valid_ = true;
      surface_global_dirty_ = false;
    }
    refresh_view_surfaces_ = false;
    surface_batches_.clear();
    return;
  }

  /* The framebuffer has no attachments. A 2x2 derivative quad per sample needs
   * additional raster space, but the triangular sample storage stays unchanged. */
  const int extent = has_view_dependent_surfaces_ ? 2 * surface_extent : surface_extent;
  bool topology_changed = false;
  int drawn_count = 0;
  gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
  surface_fb_.ensure(GPU_ATTACHMENT_NONE);
  surface_fb_.ensure(int2(extent));
  surface_pass_.init();
  surface_pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);
  surface_pass_.framebuffer_set(&surface_fb_);
  for (const SurfaceBatch *entry_ptr : batches_to_draw) {
    const SurfaceBatch &entry = *entry_ptr;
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
    drawn_count++;
    surface_pass_.material_set(*inst_.manager, entry.material, false, inst_.anisotropic_filtering);
    surface_pass_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    surface_pass_.bind_resources(inst_.uniform_data);
    surface_pass_.bind_resources(inst_.sampling);
    /* PT surface capture can evaluate view-dependent Eevee nodes, including
     * ShaderNodeLightProbeColor. Keep the same sphere and volume probe resources
     * available as the deferred and NPR surface passes. */
    surface_pass_.bind_resources(inst_.sphere_probes);
    surface_pass_.bind_resources(inst_.volume_probes);
    surface_pass_.bind_ssbo("pt_surface_samples", &surface_samples_);
    surface_pass_.push_constant("pt_surface_offset", int(grid.x));
    surface_pass_.push_constant("pt_surface_resource", int(entry.resource));
    surface_pass_.push_constant("pt_surface_side", int(grid.y));
    int pitch = 1;
    if (grid.z & PT_SURFACE_VIEW_DEPENDENT) {
      for (const GPUMaterialTexture &texture : GPU_material_textures(entry.material)) {
        if (texture.sampler_state.filtering & GPU_SAMPLER_FILTERING_MIPMAP) {
          pitch = 2;
          break;
        }
      }
    }
    surface_pass_.push_constant("pt_surface_pitch", pitch);
    surface_pass_.push_constant("pt_surface_columns", extent / (pitch * int(grid.y)));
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
  if (drawn_count > 0) {
    surface_pass_.barrier(GPU_BARRIER_SHADER_STORAGE);
    surface_fb_.bind();
    GPU_framebuffer_viewport_set(surface_fb_, 0, 0, extent, extent);
    inst_.manager->submit(surface_pass_, view);
    if (previous) {
      GPU_framebuffer_bind(previous);
    }
  }
  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf("PTDBG surfaces mode=%s drawn=%d skipped=%d total=%d\n",
           view_only_refresh ? "view" : "sync",
           drawn_count,
           skipped_count,
           int(surface_batches_.size()));
  }
  last_surface_viewmat_ = cam.viewmat;
  last_surface_winmat_ = cam.winmat;
  last_surface_uv_scale_ = cam.uv_scale;
  last_surface_uv_bias_ = cam.uv_bias;
  last_surface_film_extent_ = inst_.film.film_extent_get();
  last_surface_render_extent_ = inst_.film.render_extent_original_get();
  has_surface_view_ = true;
  refresh_view_surfaces_ = false;
  if (!view_only_refresh) {
    surface_cache_valid_ = !topology_changed;
    surface_global_dirty_ = false;
  }
  /* No batch or shader pointer may survive the draw manager's current sync. */
  surface_batches_.clear();
}

}  // namespace blender::eevee
