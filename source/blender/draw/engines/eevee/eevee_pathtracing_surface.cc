/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>

#include "BKE_material.hh"
#include "BKE_mesh.hh"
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
  const bool hwrt_shadow_surface = scene_only_ && inst_.raytracing.use_hardware_shadows();
  if ((!enabled_ && !hwrt_shadow_surface) || (skip_sync_ && !refresh_view_surfaces_)) {
    return nullptr;
  }
  SyncedMaterialEntry *entry = synced_material_cache_.lookup_ptr(material);
  if (!entry || !entry->record.surface_grid.z) {
    return nullptr;
  }
  if (hwrt_shadow_surface && !enabled_) {
    if ((entry->record.flags & PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP) != 0u) {
      return nullptr;
    }
    if ((entry->record.flags & PT_MAT_FLAG_TRANSPARENT_SHADOW) == 0u) {
      return nullptr;
    }
    const uint ch = entry->record.surface_grid.z;
    const bool needs_shadow_surface =
        (ch & (PT_SURFACE_TRANSMISSION | PT_SURFACE_ALPHA)) != 0u ||
        ((ch & PT_SURFACE_COLOR) != 0u && entry->record.params.z > 1.0e-4f);
    if (!needs_shadow_surface) {
      return nullptr;
    }
  }
  if (skip_sync_ && !entry->view_dependent) {
    return nullptr;
  }
  const bool deferred = !inst_.is_viewport_image_render;
  ShaderModule::MaterialShaderRequest request;
  request.pipeline_type = MAT_PIPE_PT_SURFACE;
  request.geometry_type = MAT_GEOM_MESH;
  request.node_tree_info = &inst_.materials.node_tree_info_get(material);
  request.probe_capture = MAT_PROBE_NONE;
  request.deferred_compilation = deferred;
  request.use_outline = false;
  GPUMaterial *shader = inst_.shaders.material_shader_get(material, material->nodetree, request);
  const GPUMaterialStatus status = shader ? GPU_material_status(shader) : GPU_MAT_FAILED;
  inst_.telemetry.material_sync_add(
      status == GPU_MAT_QUEUED, false, false, status == GPU_MAT_FAILED, material->id.name + 2);
  if (status == GPU_MAT_SUCCESS) {
    if (!skip_sync_) {
      const bool view_dep = GPU_material_flag_get(shader, GPU_MATFLAG_VIEW_DEPENDENT) &&
                            entry->camera_view_dependent;
      const bool inst_dep = view_dep ||
                            GPU_material_flag_get(shader,
                                                  GPU_MATFLAG_OBJECT_INFO |
                                                      GPU_MATFLAG_LIGHTPROBE_ACCESS |
                                                      GPU_MATFLAG_RAYCAST);
      if (view_dep || inst_dep) {
        entry->view_dependent |= view_dep;
        entry->instance_dependent |= inst_dep;
        const uint32_t mat_uid = material->id.orig_id ? material->id.orig_id->session_uid :
                                                        material->id.session_uid;
        if (PersistentMaterialEntry *pers = persistent_material_cache_.lookup_ptr(mat_uid)) {
          pers->entry.view_dependent |= view_dep;
          pers->entry.instance_dependent |= inst_dep;
        }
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
  if (incremental_transform_sync_) {
    const int replay_idx = incremental_replay_surfaces_.size();
    incremental_replay_surfaces_.append({handle, slot, batch, material});
    incremental_replay_order_.append({IncrementalReplayKind::Surface, replay_idx});
    return;
  }
  if (skip_sync_ &&
      (!refresh_view_surfaces_ || !GPU_material_flag_get(material, GPU_MATFLAG_VIEW_DEPENDENT)))
  {
    return;
  }
  if (!skip_sync_ && (sync_mesh_instance_ < 0 || sync_mesh_instance_ >= instances_.size())) {
    return;
  }

  /* View-only redraws must evaluate the same Light Path branch as the original bake. */
  const blender::Material *slot_mat = inst_.materials.material_override ?
                                          inst_.materials.material_override :
                                          BKE_object_material_get_eval(handle.object, slot + 1);
  const SyncedMaterialEntry *mat_entry = slot_mat ? synced_material_cache_.lookup_ptr(slot_mat) :
                                                    nullptr;
  const bool inst_dep = mat_entry && mat_entry->instance_dependent;
  const bool cam_view_dep = mat_entry && mat_entry->camera_view_dependent &&
                            GPU_material_flag_get(material, GPU_MATFLAG_VIEW_DEPENDENT);
  const int ray_type = (scene_only_ || (mat_entry && mat_entry->camera_ray_transparent)) ?
                           RAY_TYPE_SHADOW :
                           RAY_TYPE_CAMERA;
  auto append_batch = [&](int i,
                          const draw::ObjectKey &key,
                          uint index,
                          uint count,
                          bool is_static_clean,
                          float priority,
                          bool in_frustum) {
    surface_batches_.append({batch,
                             material,
                             handle.res_handle.sub_handle(i).index(),
                             index,
                             count,
                             key,
                             slot,
                             is_static_clean,
                             inst_dep,
                             ray_type,
                             priority,
                             cam_view_dep,
                             in_frustum});
  };

  if (skip_sync_) {
    if (!cam_view_dep) {
      return;
    }
    for (const int i : IndexRange(handle.instances_count())) {
      const draw::ObjectKey key(handle, i);
      const SyncedSurfaceObject *obj = surface_object_map_.lookup_ptr(key);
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
      append_batch(i, key, index, count, false, 1.0f, true);
    }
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
  const bool mat_dirty = mat_entry && mat_entry->material_dirty;
  const uint recalc_mask = inst_dep ? (ID_RECALC_GEOMETRY | ID_RECALC_TRANSFORM | ID_RECALC_SHADING) :
                                      (ID_RECALC_GEOMETRY | ID_RECALC_SHADING);
  const bool ob_dirty = geom_updated || mat_dirty || ((handle.recalc & recalc_mask) != 0);
  const CameraData &cam = inst_.camera.data_get();
  const float3 cam_pos = cam.viewinv.location();
  const float4x4 viewproj = cam.winmat * cam.viewmat;
  auto calc_priority = [&](int inst_i, uint mat_idx, bool &r_in_frustum) -> float {
    const float4x4 o2w = handle.object_to_world(inst_i);
    const float3 lcenter = (geometry.local_min + geometry.local_max) * 0.5f;
    const float lrad = std::max(math::length(geometry.local_max - geometry.local_min) * 0.5f, 1e-3f);
    const float3 wcenter = math::transform_point(o2w, lcenter);
    const float scale = std::max({math::length(o2w[0].xyz()),
                                  math::length(o2w[1].xyz()),
                                  math::length(o2w[2].xyz()),
                                  1e-3f});
    const float wrad = lrad * scale;
    const float dist = std::max(math::length(wcenter - cam_pos), 1e-3f);
    const float solid_angle = (wrad * wrad) / (dist * dist);
    bool in_frustum = false;
    for (int c = 0; c < 8; c++) {
      const float3 lc((c & 1) ? geometry.local_max.x : geometry.local_min.x,
                      (c & 2) ? geometry.local_max.y : geometry.local_min.y,
                      (c & 4) ? geometry.local_max.z : geometry.local_min.z);
      const float4 clip = viewproj * float4(math::transform_point(o2w, lc), 1.0f);
      if (clip.w > 1e-4f) {
        const float2 ndc = clip.xy() / clip.w;
        if (fabsf(ndc.x) <= 1.1f && fabsf(ndc.y) <= 1.1f) {
          in_frustum = true;
          break;
        }
      }
    }
    r_in_frustum = in_frustum;
    const uint ch = materials_[mat_idx].surface_grid.z;
    const float boost = (ch & (PT_SURFACE_ALPHA | PT_SURFACE_EMISSION)) ? 4.0f : 1.0f;
    return (in_frustum ? 1000.0f : 1.0f) * solid_angle * boost;
  };
  for (const int i : IndexRange(count_instances)) {
    const uint index = instances_[sync_mesh_instance_ + i].material_offset + slot;
    if (index >= materials_.size() || !materials_[index].surface_grid.z) {
      continue;
    }
    if (!inst_dep && !synced_surface_material_indices_.add(index)) {
      continue;
    }
    bool in_frustum = false;
    const float priority = calc_priority(i, index, in_frustum);
    append_batch(i, draw::ObjectKey(handle, i), index, count, !ob_dirty, priority, in_frustum);
  }
}

/* A triangular lattice stores N(N+1)/2 texels. The attachmentless viewport must fit
 * all bounding squares of one material slot in a single draw. */
static constexpr uint surface_detail_budget_compact = (64u << 20) / sizeof(uint4);
static constexpr uint surface_detail_budget_auto = (128u << 20) / sizeof(uint4);
static constexpr uint surface_detail_budget_high = (256u << 20) / sizeof(uint4);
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
    if (entry.camera_view_dependent) {
      grid.z |= PT_SURFACE_VIEW_DEPENDENT;
      has_view_dependent_surfaces_ = true;
    }
    minimum += uint64_t(entry.triangles) * (two_sided ? 2u : 1u);
  }
  const uint64_t max_samples = GPU_max_storage_buffer_size() / sizeof(uint4);
  /* Keep at least half the base budget for interpolation on sparse geometry. Otherwise a
   * densely instanced mesh would collapse every low-poly surface to its triangle centroids.
   * Scale adaptively from 128 MiB up to 256 MiB by VRAM & scene scale. */
  const uint64_t base_budget = surface_detail_budget_auto;
  const uint64_t growth_cap = surface_detail_budget_high;
  uint64_t capacity = std::min<uint64_t>(base_budget, max_samples);
  const uint64_t desired = minimum + base_budget / 2;
  if (desired > capacity && GPU_mem_stats_supported()) {
    int total_kb, free_kb;
    GPU_mem_stats_get(&total_kb, &free_kb);
    const uint64_t total = uint64_t(std::max(total_kb, 0)) * 1024 / sizeof(uint4);
    const uint64_t available = uint64_t(std::max(free_kb, 0)) * 1024 / sizeof(uint4);
    const uint64_t reuse = surface_samples_.capacity();
    const uint64_t mem_limit = std::min(
        {max_samples, total / 16, std::max(reuse, available / 4)});
    const uint64_t limit = std::min(growth_cap, std::max(base_budget, mem_limit));
    capacity = std::max(capacity, std::min(desired, limit));
  }
  Vector<int> order(surface_batches_.size());
  for (int i = 0; i < surface_batches_.size(); i++) {
    order[i] = i;
  }
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
    return surface_batches_[a].priority > surface_batches_[b].priority;
  });
  uint64_t per_obj_reserve = 0;
  if (minimum > capacity) {
    for (const SurfaceBatch &entry : surface_batches_) {
      const uint sides =
          (materials_[entry.material_index].surface_grid.z & PT_SURFACE_TWO_SIDED) ? 2u : 1u;
      per_obj_reserve += sides;
    }
    per_obj_reserve = std::min<uint64_t>(per_obj_reserve, capacity / 8);
  }
  uint remaining = uint(capacity - per_obj_reserve);
  int skipped = 0;
  for (const int oi : order) {
    const SurfaceBatch &entry = surface_batches_[oi];
    uint4 &grid = materials_[entry.material_index].surface_grid;
    const uint sides = (grid.z & PT_SURFACE_TWO_SIDED) ? 2u : 1u;
    if (entry.triangles > remaining / sides || entry.triangles > surface_extent * surface_extent) {
      skipped++;
      continue;
    }
    remaining -= entry.triangles * sides;
    grid.y = 1u;
  }
  remaining += uint(per_obj_reserve);
  if (skipped) {
    for (const int oi : order) {
      const SurfaceBatch &entry = surface_batches_[oi];
      uint4 &grid = materials_[entry.material_index].surface_grid;
      if (grid.y) {
        continue;
      }
      const uint sides = (grid.z & PT_SURFACE_TWO_SIDED) ? 2u : 1u;
      if (remaining >= sides) {
        remaining -= sides;
        grid.z |= PT_SURFACE_PER_OBJECT;
        grid.y = 1u;
        skipped--;
      }
    }
  }
  if (skipped) {
    inst_.info_append_i18n("PT surface sample budget exceeded for {} batches", skipped);
  }
  double weight_left = 0.0;
  for (const int oi : order) {
    const SurfaceBatch &entry = surface_batches_[oi];
    const uint4 &grid = materials_[entry.material_index].surface_grid;
    if (!grid.y || (grid.z & PT_SURFACE_PER_OBJECT) != 0u) {
      continue;
    }
    const bool offscreen_capped = (skipped > 0 || desired > capacity) && !entry.in_frustum;
    if (!offscreen_capped) {
      weight_left += std::max(double(entry.priority), 1e-4);
    }
  }
  uint budget_left = remaining;
  uint offset = 0;
  for (const int oi : order) {
    const SurfaceBatch &entry = surface_batches_[oi];
    uint4 &grid = materials_[entry.material_index].surface_grid;
    if (!grid.y) {
      continue;
    }
    const uint sides = (grid.z & PT_SURFACE_TWO_SIDED) ? 2u : 1u;
    if ((grid.z & PT_SURFACE_PER_OBJECT) != 0u) {
      grid.y = 1u;
      grid.x = offset;
      offset += sides;
      continue;
    }
    const bool offscreen_capped = (skipped > 0 || desired > capacity) && !entry.in_frustum;
    uint side = 1u;
    if (!offscreen_capped && budget_left > 0u && weight_left > 0.0) {
      /* Priority-weighted water-filling: hero/in-frustum surfaces retain lattice detail
       * instead of collapsing to side=1 when many minor surfaces share the budget. */
      const double w = std::max(double(entry.priority), 1e-4);
      const uint share = std::min<uint>(
          budget_left, uint(std::floor(double(budget_left) * std::min(1.0, w / weight_left))));
      const uint texels = 1u + share / (entry.triangles * sides);
      side = uint(std::sqrt(2.0 * double(texels) + 0.25) - 0.5);
      const uint columns = uint(std::ceil(std::sqrt(double(entry.triangles))));
      side = std::max(1u, std::min(side, surface_extent / columns));
      weight_left = std::max(0.0, weight_left - w);
    }
    uint extra_used = entry.triangles * sides * ((side * (side + 1u) / 2u) - 1u);
    if (extra_used > budget_left) {
      side = 1u;
      extra_used = 0u;
    }
    budget_left -= extra_used;
    grid.y = side;
    grid.x = offset;
    offset += entry.triangles * sides * (grid.y * (grid.y + 1u) / 2u);
  }
  BLI_assert(offset <= capacity);
  const int64_t target_size = std::max<int64_t>(1, int64_t(offset));
  if (target_size != surface_samples_.capacity()) {
    surface_samples_.set_capacity(target_size);
    /* A second sync may arrive before evaluation. No old allocation can be reused. */
    surface_cache_valid_ = false;
  }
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
      next_alloc.add_overwrite(key, {grid, entry.triangles, entry.material, entry.ray_type});
      const bool needs_lighting =
          surface_lighting_dirty_ &&
          GPU_material_flag_get(entry.material,
                                GPU_MATFLAG_LIGHTPROBE_ACCESS | GPU_MATFLAG_SHADER_TO_RGBA |
                                    GPU_MATFLAG_GLSL_LIGHT_ACCESS | GPU_MATFLAG_NPR_FOREACH_LIGHT);
      const bool can_skip = surface_cache_valid_ && !surface_global_dirty_ && !needs_lighting &&
                            entry.is_static_clean &&
                            !((grid.z & PT_SURFACE_VIEW_DEPENDENT) && view_changed);
      if (can_skip) {
        if (const CachedSurfaceAlloc *prev = prev_surface_alloc_.lookup_ptr(key)) {
          if (prev->grid == grid && prev->triangles == entry.triangles &&
              prev->material == entry.material && prev->ray_type == entry.ray_type)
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
    const bool per_object = (grid.z & PT_SURFACE_PER_OBJECT) != 0u;
    if (!entry.batch->elem ||
        (per_object ? (entry.batch->elem->index_len_get() < 3u) :
                      (entry.batch->elem->index_len_get() != entry.triangles * 3u)))
    {
      /* A subdivided draw batch can have different topology than the PT mesh. Never use
       * its unrelated corner indices to look up a BLAS hit. */
      materials_[entry.material_index].surface_grid.y = 0;
      material_buf_[entry.material_index] = materials_[entry.material_index];
      topology_changed = true;
      if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
        const SyncedSurfaceObject *obj = surface_object_map_.lookup_ptr(entry.object_key);
        const ObjectGeometry *geom = obj ? geometry_.lookup_ptr(obj->geom_key) : nullptr;
        const Mesh *mesh = geom ? geom->mesh : nullptr;
        printf("PTDBG topology_mismatch mesh=%s material=%s slot=%d batch_triangles=%u "
               "expected_triangles=%u mesh_triangles=%d slots=%d per_object=%d\n",
               mesh ? mesh->id.name + 2 : "<unknown>",
               GPU_material_get_name(entry.material),
               entry.slot,
               entry.batch->elem ? entry.batch->elem->index_len_get() / 3u : 0u,
               entry.triangles,
               geom ? geom->cached_tri_count : 0,
               geom ? geom->cached_totcol : 0,
               int(per_object));
      }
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
    surface_pass_.push_constant("pt_surface_ray_type", entry.ray_type);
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
      surface_pass_.draw_expand(
          entry.batch, GPU_PRIM_TRIS, 1, 1, per_object ? 3u : (entry.triangles * 3u), 0);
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
    surface_lighting_dirty_ = false;
  }
  /* No batch or shader pointer may survive the draw manager's current sync. */
  surface_batches_.clear();
}

}  // namespace blender::eevee
