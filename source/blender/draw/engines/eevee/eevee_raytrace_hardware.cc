/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * PT-native hardware shadow and raycast scene binding and dispatch.
 */

#include "BLI_time.hh"
#include "BKE_mesh_types.hh"
#include "DRW_render.hh"
#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "GPU_debug.hh"
#include "GPU_index_buffer.hh"
#include "MEM_guardedalloc.h"

#include "draw_subdivision.hh"
#include "eevee_instance.hh"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace blender::eevee {

static_assert(sizeof(HardwareShadowTintHit) == 96);
static_assert(sizeof(HardwareShadowTintRay) == 64);

static bool hardware_perf_logging_enabled()
{
  return std::getenv("BLENDER_EEVEE_HWRT_PERF_LOG") != nullptr;
}

RayTraceModule::~RayTraceModule() = default;

void RayTraceModule::bind_hardware_material_scene(PassMain::Sub &pass, GPUMaterial *material)
{
  gpu::Shader *shader = GPU_material_get_shader(material);
  if (shader == nullptr || GPU_shader_get_tlas_binding(shader, "hardware_scene_as") < 0) {
    return;
  }
  const bool uses_raycast = GPU_shader_get_uniform(shader, "hardware_raycast_source_batch") >= 0 ||
                            GPU_shader_get_ssbo_binding(shader, "hardware_raycast_attributes") >= 0 ||
                            GPU_material_flag_get(material, GPU_MATFLAG_HARDWARE_RAYCAST);
  const bool uses_shadows = GPU_shader_get_uniform(shader, "forward_shadow_options") >= 0;
  const bool uses_queries = GPU_shader_get_ssbo_binding(shader, "material_shadow_hits") >= 0;
  if (uses_queries) {
    /* MaterialShadowQuery includes LightRenderData even for pre-shaded NPR surfaces.
     * Such materials do not otherwise request a front-light evaluation pass. */
    pass.bind_resources(inst_.lights);
    material_shadow_shaders_.add(shader);
    pass.bind_ssbo("material_shadow_hits", &material_shadow_hits_);
    pass.bind_ssbo("material_shadow_heads", &material_shadow_heads_);
    pass.bind_ssbo("material_shadow_count", &material_shadow_count_);
    pass.push_constant("material_shadow_phase", &material_shadow_phase_);
  }
  const bool uses_forward = uses_shadows && GPU_shader_get_ssbo_binding(shader, "forward_receiver_words") >= 0;
  const bool uses_attributes = GPU_shader_get_ssbo_binding(shader, "hardware_raycast_attributes") >= 0;
  hardware_material_passes_.append(
      {&pass, uses_raycast, uses_forward, uses_forward && GPU_material_has_shader_info_cast_shadow(material),
       uses_attributes ? GPU_material_raycast_attributes(material) : Span<UString>()});
  if (uses_attributes) {
    pass.bind_ssbo("hardware_raycast_attributes", &hardware_raycast_attributes_);
    pass.push_constant("hardware_raycast_attributes_ready", &hardware_raycast_attributes_ready_);
  }
  bind_hardware_scene(pass, uses_shadows);
  if (uses_raycast) {
    if (GPU_shader_get_uniform(shader, "hardware_raycast_source_batch") >= 0) {
      pass.push_constant("hardware_raycast_source_batch", 0);
    }
  }
  if (uses_forward) {
    pass.bind_ssbo("forward_receiver_words", &forward_receiver_words_);
    pass.bind_ssbo("forward_receiver_header", &forward_receiver_header_);
    pass.bind_texture("forward_receiver_visibility", &forward_visibility_ref_);
    if (GPU_shader_get_sampler_binding(shader, "forward_receiver_overlap") >= 0) {
      pass.bind_texture("forward_receiver_overlap", &forward_overlap_ref_);
    }
  }
}

void RayTraceModule::resolve_hardware_material_demand()
{
  forward_cast_overlap_ = false;
  /* Shared material sub-passes can be registered without any geometry using them. */
  for (const HardwareMaterialPass &material : hardware_material_passes_) {
    if (!material.pass->is_empty()) {
      has_hardware_raycast_ |= material.uses_raycast;
      has_forward_hardware_shadows_ |= material.uses_shadows;
      forward_cast_overlap_ |= material.uses_cast_shadow;
      for (UString name : material.raycast_attributes) {
        if (!name.is_empty()) {
          hardware_raycast_attribute_names_.append_non_duplicates(name);
        }
      }
    }
  }
  std::ranges::sort(hardware_raycast_attribute_names_, {}, &UString::ref);
  /* Resolve demand before constructing any additional shadow material proxies. */
  if (inst_.path_tracing.enabled() && !has_forward_hardware_shadows_ &&
      material_shadow_shaders_.is_empty() &&
      !inst_.pipelines.deferred.uses_hardware_shadow_prepass() &&
      !inst_.pipelines.native_shadow_requirement)
  {
    hardware_shadows_requested_ = false;
  }
}

void RayTraceModule::add_shadow_shell_geometry(GPUMaterial *material, gpu::Batch *batch,
                                               gpu::VertBuf *positions, ResourceHandle handle)
{
  if (shell_geometry_ps_.is_empty()) {
    shell_geometry_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    shell_geometry_ps_.bind_resources(inst_.uniform_data);
    shell_geometry_ps_.bind_resources(inst_.sampling);
  }
  PassMain::Sub &pass = shell_geometry_ps_.sub(GPU_material_get_name(material));
  pass.state_set(DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
  pass.material_set(*inst_.manager, material, false, inst_.anisotropic_filtering);
  pass.bind_ssbo("hardware_shell_positions", positions);
  if (GPU_material_flag_get(material, GPU_MATFLAG_RENDER_TEXTURE)) {
    pass.bind_resources(inst_.render_textures);
  }
  pass.draw(batch, ResourceHandleRange(handle));
}

void RayTraceModule::prepare_hardware_material_scene()
{
  const bool has_shadow_shell_draws = inst_.sync.prepare_shadow_shell_batches();
  if (!hardware_shadow_error_.empty()) {
    return;
  }
  if (has_shadow_shell_draws) {
    View shell_view("Shadow Shell Geometry");
    const CameraData &camera = inst_.camera.data_get();
    shell_view.sync(camera.viewmat, camera.winmat);
    shell_view.visibility_test(false);
    gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
    shell_geometry_fb_.ensure(int2(1));
    shell_geometry_fb_.bind();
    inst_.manager->submit(shell_geometry_ps_, shell_view);
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_VERTEX_ATTRIB_ARRAY |
                       GPU_BARRIER_BUFFER_UPDATE);
    GPU_flush();
    if (previous) {
      GPU_framebuffer_bind(previous);
    }
  }
  const bool hardware_shadows = this->use_hardware_shadows();
  const bool volume_shadows = inst_.volume.use_hardware_shadows();
  if (hardware_shadows && inst_.path_tracing.can_use_pt_hardware_shadows()) {
    inst_.path_tracing.sync_shadow_shells();
  }
  if (!hardware_shadows && !has_hardware_raycast_ && hardware_material_passes_.is_empty() &&
      !volume_shadows)
  {
    return;
  }
  {
    PathTracingModule::PTShadowForwardBindings pt_b;
    const bool ready = inst_.path_tracing.fill_pt_shadow_forward_bindings(pt_b);
    pt_forward_bindings_.tlas = pt_b.tlas;
    pt_forward_bindings_.instances = pt_b.instances;
    pt_forward_bindings_.primitives = pt_b.primitives;
    pt_forward_bindings_.tri_aux = pt_b.tri_aux;
    pt_forward_bindings_.materials = pt_b.materials;
    pt_forward_bindings_.shadow_replay_map = pt_b.shadow_replay_map;
    pt_forward_bindings_.shadow_alpha = pt_b.shadow_alpha;
    pt_forward_bindings_.shadow_geometry_flags = pt_b.shadow_geometry_flags;
    if (!ready) {
      report_hardware_shadow_error("unable to bind the PT shadow acceleration structure");
      return;
    }
    const uint64_t generation = inst_.sync.hardware_raytrace_sync_generation();
    if (hardware_raycast_attribute_generation_ != generation) {
      hardware_raycast_attributes_ = nullptr;
      hardware_raycast_attributes_ready_ = 0;
      if (!hardware_raycast_attribute_names_.is_empty()) {
        bool geometry_dirty = false;
        for (const HardwareRaytraceSceneEntry &entry : inst_.sync.hardware_raytrace_scene_entries())
        {
          if (entry.visible_raycast && (entry.recalc & ID_RECALC_GEOMETRY) != 0) {
            geometry_dirty = true;
            break;
          }
        }
        hardware_raycast_attributes_ = inst_.path_tracing.update_raycast_attributes(
            hardware_raycast_attribute_names_, geometry_dirty);
        hardware_raycast_attributes_ready_ = hardware_raycast_attributes_ != nullptr;
      }
      hardware_raycast_attribute_generation_ = generation;
    }
    if (!hardware_raycast_attributes_ready_) {
      hardware_raycast_attributes_ = pt_forward_bindings_.shadow_alpha;
    }
    if (hardware_material_passes_.is_empty() && !volume_shadows) {
      return;
    }
    forward_visibility_dummy_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1);
    forward_visibility_ref_ = forward_visibility_dummy_;
    forward_overlap_ref_ = forward_visibility_dummy_;
    forward_material_replay_ = hardware_shadows && has_forward_hardware_shadows_ &&
                               (forward_cast_overlap_ ||
                                !inst_.path_tracing.shadow_replay_entries().is_empty());
    const SceneEEVEE &options = inst_.scene->eevee;
    hardware_forward_shadow_options_ = float4(
        hardware_shadows ? 1.0f : 0.0f,
        float(pt_forward_bindings_.shadow_geometry_flags),
        inst_.path_tracing.enabled() ? 1.0f : options.hardware_raytracing_shadow_transparency,
        inst_.path_tracing.enabled() ? 1.0f : options.hardware_raytracing_shadow_color_intensity);
    hardware_forward_shadow_samples_ = clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
    hardware_forward_shadow_frame_ = uint(inst_.sampling.sample_index());
    return;
  }
}

void RayTraceModule::add_forward_receiver(GPUMaterial *material, gpu::Batch *batch, ResourceHandleRange range)
{
  if (!hardware_shadows_requested() || !material) {
    return;
  }
  gpu::Shader *shader = GPU_material_get_shader(material);
  if (!shader || GPU_shader_get_ssbo_binding(shader, "forward_receiver_words") < 0) {
    return;
  }
  if (forward_receivers_ps_.is_empty()) {
    ForwardLayer::bind_surface_resources(inst_, forward_receivers_ps_);
    forward_receivers_ps_.bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
  }
  forward_receiver_shaders_.add(shader);
  PassMain::Sub &pass = forward_receivers_ps_.sub(GPU_material_get_name(material));
  const blender::Material *blender_mat = GPU_material_get_material(material);
  DRWState state = DRW_STATE_CLIP_CONTROL_UNIT_RANGE;
  int cull_mode = MA_SURFACE_CULL_NONE;
  if (blender_mat != nullptr) {
    const SurfaceDrawState draw_state = GPU_material_is_outline_shell(material) ?
                                            surface_draw_state_outline_shell(*blender_mat) :
                                            surface_draw_state_body(*blender_mat);
    cull_mode = int(draw_state.cull_method);
    /* Keep all possible layers. StorageOnlyDraw masks out the test at submission time
     * when a transparent prepass in this layer can move depth away from the camera. */
    if (ELEM(draw_state.ztest_mode, MA_ZTEST_LESS_EQUAL, MA_ZTEST_LESS, MA_ZTEST_EQUAL) &&
        !GPU_material_has_depth_offset_output(material))
    {
      state |= inst_.film.depth.test_state;
    }
  }
  pass.state_set(state);
  pass.material_set(*inst_.manager, material, true, inst_.anisotropic_filtering);
  if (GPU_material_is_outline_shell(material) && blender_mat != nullptr &&
      (blender_mat->outline_shell_flag & MA_OUTLINE_SHELL_SELF_OCCLUSION))
  {
    pass.bind_resources(inst_.outline_shell);
  }
  if (GPU_material_principled_npr_v2_has(material)) {
    pass.bind_texture(NPR_SHADOW_OBJECT_ID_TEX_SLOT, &inst_.render_buffers.object_id_tx);
    pass.bind_texture(NPR_SHADOW_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
  }
  pass.push_constant("surface_cull_mode", cull_mode);
  bind_hardware_material_scene(pass, material);
  pass.draw(batch, range);
}

void RayTraceModule::poll_async_material_shadow_counts()
{
  uint data[4] = {};
  for (int s = 0; s < kMaterialShadowAsyncSlots; s++) {
    if (!material_shadow_async_in_flight_[s] || material_shadow_async_pending_flush_[s]) {
      continue;
    }
    if (GPU_storagebuf_try_read(material_shadow_async_count_[s], data)) {
      material_shadow_async_in_flight_[s] = false;
      if (data[0] != 0u) {
        material_shadow_zero_confirmed_.add_overwrite(material_shadow_async_pass_[s], false);
        inst_.sampling.reset();
      }
      material_shadow_async_pass_[s] = 0;
    }
  }
}

void RayTraceModule::poll_async_shadow_tint_overflows()
{
  uint overflow_data[kShadowTintOverflowMaxTiles] = {};
  for (int s = 0; s < 6; s++) {
    if (!shadow_tint_overflow_in_flight_[s] || shadow_tint_overflow_pending_flush_[s]) {
      continue;
    }
    if (GPU_storagebuf_try_read(shadow_tint_overflow_ring_[s], overflow_data)) {
      shadow_tint_overflow_in_flight_[s] = false;
      for (const uint v : overflow_data) {
        if (v != 0u) {
          shadow_tint_force_sync_frames_ = 2;
          inst_.sampling.reset();
          break;
        }
      }
    }
  }
}

void RayTraceModule::poll_async_volume_shadow_overflows()
{
  uint overflow_data[4] = {};
  for (int s = 0; s < 6; s++) {
    if (!volume_shadow_overflow_in_flight_[s] || volume_shadow_overflow_pending_flush_[s]) {
      continue;
    }
    if (GPU_storagebuf_try_read(volume_shadow_overflow_ring_[s], overflow_data)) {
      volume_shadow_overflow_in_flight_[s] = false;
      if (overflow_data[0] != 0u) {
        const uint max_hits = uint(std::min<size_t>(128ull << 20, GPU_max_storage_buffer_size()) /
                                   sizeof(HardwareShadowTintHit));
        volume_shadow_hit_capacity_ = std::min(
            max_hits,
            std::max(volume_shadow_hit_capacity_ * 2u, uint(std::bit_ceil(overflow_data[0]))));
        volume_shadow_force_sync_frames_ = 1;
        inst_.sampling.reset();
      }
    }
  }
}

void RayTraceModule::flush_async_readbacks()
{
  for (int s = 0; s < kMaterialShadowAsyncSlots; s++) {
    if (material_shadow_async_pending_flush_[s]) {
      material_shadow_async_count_[s].async_flush_to_host();
      material_shadow_async_pending_flush_[s] = false;
    }
  }
  for (int s = 0; s < 6; s++) {
    if (shadow_tint_overflow_pending_flush_[s]) {
      shadow_tint_overflow_ring_[s].async_flush_to_host();
      shadow_tint_overflow_pending_flush_[s] = false;
    }
  }
  for (int s = 0; s < 6; s++) {
    if (volume_shadow_overflow_pending_flush_[s]) {
      volume_shadow_overflow_ring_[s].async_flush_to_host();
      volume_shadow_overflow_pending_flush_[s] = false;
    }
  }
}

template<typename Pass>
void RayTraceModule::submit_material_pass(Pass &pass, View &view, bool depth_test, uint64_t pass_key)
{
  material_shadow_phase_ = 0;
  if (!use_hardware_shadows() || material_shadow_shaders_.is_empty() || pass.is_empty() ||
      !pass.uses_any_shader(material_shadow_shaders_)) {
    inst_.manager->submit(pass, view);
    return;
  }
  poll_async_material_shadow_counts();
  inst_.uniform_data.push_update();
  Vector<int> materials;
  {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    for (const int index : entries.index_range()) {
      if (entries[index].material && entries[index].batch) {
        materials.append(index);
      }
    }
  }
  if (materials.is_empty()) {
    inst_.manager->submit(pass, view);
    return;
  }
  if (size_t(materials.size()) != material_shadow_tint_count_) {
    material_shadow_tint_count_ = size_t(materials.size());
    material_shadow_zero_confirmed_.clear();
    volume_shadow_indirect_confirmed_.clear();
  }
  const bool log_perf = hardware_perf_logging_enabled();
  const double start = log_perf ? BLI_time_now_seconds() : 0.0;
  const uint64_t key = pass_key != 0 ? pass_key : uint64_t(reinterpret_cast<uintptr_t>(&pass));
  const bool can_speculate =
      inst_.is_viewport() && !inst_.is_viewport_image_render &&
      std::getenv("BLENDER_EEVEE_HWRT_SYNC_MATERIAL_PASS") == nullptr &&
      std::getenv("BLENDER_EEVEE_HWRT_VERIFY_REPLAY") == nullptr &&
      material_shadow_zero_confirmed_.lookup_default(key, false);
  if (can_speculate) {
    int async_slot = -1;
    for (int k = 0; k < kMaterialShadowAsyncSlots; k++) {
      const int candidate = (material_shadow_async_cursor_ + k) % kMaterialShadowAsyncSlots;
      if (!material_shadow_async_in_flight_[candidate]) {
        async_slot = candidate;
        material_shadow_async_cursor_ = (candidate + 1) % kMaterialShadowAsyncSlots;
        break;
      }
    }
    if (async_slot >= 0) {
      material_shadow_count_[0] = 0;
      material_shadow_count_[1] = 0;
      material_shadow_count_[2] = 0;
      material_shadow_count_[3] = 0;
      material_shadow_count_.push_update();
      material_shadow_phase_ = 2;
      inst_.manager->submit(pass, view);
      PassSimple copy_ps("Shadow.CopyMaterialCount");
      copy_ps.init();
      copy_ps.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
      copy_ps.shader_set(inst_.shaders.static_shader_get(RAY_MATERIAL_SHADOW_COPY));
      copy_ps.bind_ssbo("src_count", &material_shadow_count_);
      copy_ps.bind_ssbo("dst_count", &material_shadow_async_count_[async_slot]);
      copy_ps.dispatch(int3(1, 1, 1));
      copy_ps.barrier(GPU_BARRIER_SHADER_STORAGE);
      inst_.manager->submit(copy_ps);
      material_shadow_async_in_flight_[async_slot] = true;
      material_shadow_async_pending_flush_[async_slot] = true;
      material_shadow_async_pass_[async_slot] = key;
      material_shadow_phase_ = 0;
      if (log_perf) {
        std::fprintf(stderr,
                     "EEVEE HWRT material pass=%s queries=0 replays=0 peak_hits=0 speculative=1 "
                     "elapsed_ms=%.3f\n",
                     pass.debug_name,
                     (BLI_time_now_seconds() - start) * 1000.0);
      }
      return;
    }
  }
  {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    shadow_tint_entries_.resize(entries.size());
    for (const int index : materials.index_range()) {
      const int entry = materials[index];
      shadow_tint_entries_[entry] = uint2(index, entries[entry].resource_handle.index());
    }
  }
  shadow_tint_entries_.push_update();
  material_shadow_ray_[0] = {};
  material_shadow_ray_[0].range.x = 1u;
  material_shadow_ray_.push_update();
  const uint max_hits = uint(std::min<size_t>(128ull << 20, GPU_max_storage_buffer_size()) /
                             sizeof(HardwareShadowTintHit));
  uint capacity = std::min(max_hits, uint(material_shadow_hits_.capacity()));
  uint peak_hits = 0;
  int viewport[4], saved_scissor[4];
  GPU_framebuffer_viewport_get(GPU_framebuffer_active_get(), viewport);
  GPU_scissor_get(saved_scissor);
  const bool was_scissored = GPU_scissor_test_get();
  const int2 extent(viewport[2], viewport[3]);
  const int4 region = was_scissored ? int4(saved_scissor) : int4(viewport);
  const draw::StorageOnlyDraw selection{material_shadow_shaders_, depth_test};
  int queries = 0, replays = 0;
  auto restore_tile = [&](const int4 tile) {
    GPU_framebuffer_viewport_set(GPU_framebuffer_active_get(), UNPACK4(viewport));
    GPU_scissor(UNPACK4(tile));
    GPU_scissor_test(was_scissored || tile != region);
  };
  auto shade_tile = [&](const int4 tile) {
    material_shadow_phase_ = 1;
    for (;;) {
      material_shadow_hits_.ensure_capacity(capacity);
      const uint buckets = std::bit_floor(capacity);
      material_shadow_heads_.ensure_capacity(buckets);
      material_shadow_count_[0] = 0;
      material_shadow_count_[1] = capacity;
      material_shadow_count_[2] = buckets - 1;
      material_shadow_count_[3] = 0;
      material_shadow_count_.push_update();
      for (int iteration = 0;; iteration++) {
        restore_tile(tile);
        inst_.manager->submit(pass, view, &selection);
        GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
        material_shadow_count_.read();
        const uint count = material_shadow_count_[0];
        peak_hits = std::max(peak_hits, count);
        const uint committed = material_shadow_count_[3];
        queries++;
        if (count == committed) {
          material_shadow_phase_ = 2;
          restore_tile(tile);
          inst_.manager->submit(pass, view);
          if (!inst_.is_viewport() || inst_.is_viewport_image_render ||
              std::getenv("BLENDER_EEVEE_HWRT_VERIFY_REPLAY") != nullptr)
          {
            GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
            material_shadow_count_.read();
            if (material_shadow_count_[0] != count) {
              report_hardware_shadow_error(
                  (std::string("a material requested a shadow hit outside its replay in ") +
                   pass.debug_name)
                      .c_str());
            }
          }
          return true;
        }
        if (count > max_hits) {
          if (log_perf) {
            std::fprintf(stderr, "EEVEE HWRT shadow replay split pass=%s rect=%d,%d,%d,%d hits=%u limit=%u\n",
                         pass.debug_name, UNPACK4(tile), count, max_hits);
          }
          return false;
        }
        if (iteration >= 16) {
          report_hardware_shadow_error((std::string("shadow hit queries did not converge in ") +
                                        pass.debug_name).c_str());
          return true;
        }
        if (count > capacity) {
          capacity = std::min(max_hits, std::bit_ceil(count));
          break;
        }
        GPUHardwareRaytraceShadowTintCapture capture;
        capture.hit_capacity = int(count);
        replays++;
        evaluate_shadow_tint(view,
                             nullptr,
                             nullptr,
                             extent,
                             materials,
                             capture,
                             0,
                             0.0f,
                             -1,
                             false,
                             nullptr,
                             false,
                             nullptr);
        if (committed == 0) {
          material_shadow_heads_.clear_to_zero();
        }
        PassSimple build("Shadow.IndexMaterialHits");
        build.init();
        build.shader_set(inst_.shaders.static_shader_get(RAY_MATERIAL_SHADOW_INDEX));
        build.bind_ssbo("material_shadow_hits", &material_shadow_hits_);
        build.bind_ssbo("material_shadow_heads", &material_shadow_heads_);
        build.push_constant("index_range", int3(committed, count, buckets - 1));
        build.dispatch(int3(divide_ceil_u(count - committed, 64u), 1, 1));
        build.barrier(GPU_BARRIER_SHADER_STORAGE);
        inst_.manager->submit(build);
        material_shadow_count_[3] = count;
        material_shadow_count_.push_update();
      }
    }
  };
  Vector<int4, 8> tiles;
  tiles.append(region);
  int64_t &tile_limit = material_shadow_tile_pixels_.lookup_or_add(&pass, INT64_MAX);
  while (!tiles.is_empty() && hardware_shadow_error_.empty()) {
    const int4 tile = tiles.pop_last();
    const int64_t pixels = int64_t(tile.z) * tile.w;
    if (pixels <= 0) {
      continue;
    }
    const bool attempted = pixels <= tile_limit;
    if (attempted && shade_tile(tile)) {
      continue;
    }
    const int axis = tile.z >= tile.w ? 0 : 1;
    if (tile[axis + 2] <= 1) {
      report_hardware_shadow_error((std::string("a single pixel exceeds the material shadow replay budget in ") +
                                    pass.debug_name).c_str());
      break;
    }
    int4 first = tile, second = tile;
    first[axis + 2] /= 2;
    second[axis] += first[axis + 2];
    second[axis + 2] -= first[axis + 2];
    /* Only a measured overflow can lower the limit. An odd split can leave a sibling
     * one row larger than the hint. Learning from that split would halve the budget
     * repeatedly, eventually replaying the entire pass for individual pixels. */
    if (attempted) {
      tile_limit = int64_t(second.z) * second.w;
    }
    tiles.append(second);
    tiles.append(first);
  }
  /* Reuse a safe subdivision instead of replaying oversized parents on every redraw.
   * Gradually merge sparse tiles when the view changes. Each draw still checks for overflow. */
  if (tile_limit < int64_t(region.z) * region.w && peak_hits < max_hits / 4) {
    tile_limit *= 2;
  }
  GPU_framebuffer_viewport_set(GPU_framebuffer_active_get(), UNPACK4(viewport));
  GPU_scissor(UNPACK4(saved_scissor));
  GPU_scissor_test(was_scissored);
  material_shadow_phase_ = 0;
  if (inst_.is_viewport() && !inst_.is_viewport_image_render) {
    material_shadow_zero_confirmed_.add_overwrite(key, peak_hits == 0);
  }
  if (log_perf) {
    std::fprintf(stderr,
                 "EEVEE HWRT material pass=%s queries=%d replays=%d peak_hits=%u speculative=0 "
                 "elapsed_ms=%.3f\n",
                 pass.debug_name,
                 queries,
                 replays,
                 peak_hits,
                 (BLI_time_now_seconds() - start) * 1000.0);
  }
}

void RayTraceModule::bind_hardware_shadow_replay(PassSimple &pass)
{
  pass.bind_ssbo("material_shadow_hits", &material_shadow_hits_);
  pass.bind_ssbo("material_shadow_heads", &material_shadow_heads_);
  pass.bind_ssbo("material_shadow_count", &material_shadow_count_);
  pass.push_constant("material_shadow_phase", &material_shadow_phase_);
}

void RayTraceModule::submit_volume_scatter_pass(View &view,
                                                PassSimple &pass,
                                                const int3 grid_size,
                                                const int depth_start)
{
  material_shadow_phase_ = 0;
  if (!use_hardware_shadows()) {
    inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
    return;
  }
  poll_async_material_shadow_counts();
  poll_async_volume_shadow_overflows();
  Vector<int> materials;
  {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    for (const int index : entries.index_range()) {
      if (entries[index].material && entries[index].batch) {
        materials.append(index);
      }
    }
  }
  if (materials.is_empty()) {
    inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
    return;
  }
  if (size_t(materials.size()) != material_shadow_tint_count_) {
    material_shadow_tint_count_ = size_t(materials.size());
    material_shadow_zero_confirmed_.clear();
    volume_shadow_indirect_confirmed_.clear();
  }

  const bool log_perf = hardware_perf_logging_enabled();
  const double start = log_perf ? BLI_time_now_seconds() : 0.0;
  const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(&pass)) ^
                       (uint64_t(uint32_t(depth_start) + 1u) << 48) ^ 0x564F4C554D455348ull;
  const bool can_speculate =
      inst_.is_viewport() && !inst_.is_viewport_image_render &&
      std::getenv("BLENDER_EEVEE_HWRT_SYNC_MATERIAL_PASS") == nullptr &&
      std::getenv("BLENDER_EEVEE_HWRT_VERIFY_REPLAY") == nullptr &&
      material_shadow_zero_confirmed_.lookup_default(key, false);
  if (can_speculate) {
    int async_slot = -1;
    for (int k = 0; k < kMaterialShadowAsyncSlots; k++) {
      const int candidate = (material_shadow_async_cursor_ + k) % kMaterialShadowAsyncSlots;
      if (!material_shadow_async_in_flight_[candidate]) {
        async_slot = candidate;
        material_shadow_async_cursor_ = (candidate + 1) % kMaterialShadowAsyncSlots;
        break;
      }
    }
    if (async_slot >= 0) {
      inst_.uniform_data.push_update();
      material_shadow_count_[0] = 0;
      material_shadow_count_[1] = 0;
      material_shadow_count_[2] = 0;
      material_shadow_count_[3] = 0;
      material_shadow_count_.push_update();
      material_shadow_phase_ = 2;
      inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
      PassSimple copy_ps("Volume.CopyMaterialCount");
      copy_ps.init();
      copy_ps.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
      copy_ps.shader_set(inst_.shaders.static_shader_get(RAY_MATERIAL_SHADOW_COPY));
      copy_ps.bind_ssbo("src_count", &material_shadow_count_);
      copy_ps.bind_ssbo("dst_count", &material_shadow_async_count_[async_slot]);
      copy_ps.dispatch(int3(1, 1, 1));
      copy_ps.barrier(GPU_BARRIER_SHADER_STORAGE);
      inst_.manager->submit(copy_ps);
      material_shadow_async_in_flight_[async_slot] = true;
      material_shadow_async_pending_flush_[async_slot] = true;
      material_shadow_async_pass_[async_slot] = key;
      material_shadow_phase_ = 0;
      if (log_perf) {
        std::fprintf(stderr,
                     "EEVEE HWRT volume count=0 speculative=1 elapsed_ms=%.3f\n",
                     (BLI_time_now_seconds() - start) * 1000.0);
      }
      return;
    }
  }

  const uint max_hits = uint(std::min<size_t>(128ull << 20, GPU_max_storage_buffer_size()) /
                             sizeof(HardwareShadowTintHit));
  const int2 extent = inst_.render_buffers.extent_get();
  const bool can_indirect =
      inst_.is_viewport() && !inst_.is_viewport_image_render &&
      std::getenv("BLENDER_EEVEE_HWRT_SYNC_MATERIAL_PASS") == nullptr &&
      std::getenv("BLENDER_EEVEE_HWRT_VERIFY_REPLAY") == nullptr &&
      volume_shadow_force_sync_frames_ == 0 &&
      volume_shadow_indirect_confirmed_.lookup_default(key, false);
  if (can_indirect) {
    int async_slot = -1;
    for (int k = 0; k < 6; k++) {
      const int candidate = (volume_shadow_overflow_cursor_ + k) % 6;
      if (!volume_shadow_overflow_in_flight_[candidate]) {
        async_slot = candidate;
        volume_shadow_overflow_cursor_ = (candidate + 1) % 6;
        break;
      }
    }
    if (async_slot >= 0) {
      inst_.uniform_data.push_update();
      {
        const Span<PathTracingModule::ShadowReplayEntry> entries =
            inst_.path_tracing.shadow_replay_entries();
        shadow_tint_entries_.resize(entries.size());
        for (const int index : materials.index_range()) {
          const int entry = materials[index];
          shadow_tint_entries_[entry] = uint2(index, entries[entry].resource_handle.index());
        }
      }
      shadow_tint_entries_.push_update();
      material_shadow_ray_[0] = {};
      material_shadow_ray_[0].range.x = 1u;
      material_shadow_ray_.push_update();
      shadow_tint_bounds_buf_.push_update();
      shadow_tint_bounds_overflow_.push_update();

      const uint capacity = std::min(
          max_hits, std::max(volume_shadow_hit_capacity_, uint(material_shadow_hits_.capacity())));
      const uint buckets = std::bit_floor(capacity);
      material_shadow_hits_.ensure_capacity(capacity);
      material_shadow_heads_.ensure_capacity(buckets);
      material_shadow_count_[0] = 0;
      material_shadow_count_[1] = capacity;
      material_shadow_count_[2] = buckets - 1;
      material_shadow_count_[3] = 0;
      material_shadow_count_.push_update();
      GPU_storagebuf_clear_to_zero(volume_shadow_overflow_ring_[async_slot]);

      material_shadow_phase_ = 1;
      inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
      GPUHardwareRaytraceShadowTintCapture capture;
      capture.hit_capacity = int(capacity);
      evaluate_shadow_tint(view,
                           nullptr,
                           nullptr,
                           extent,
                           materials,
                           capture,
                           0,
                           0.0f,
                           /*tile_index=*/0,
                           /*reuse_passes=*/false,
                           nullptr,
                           /*use_indirect_bounds=*/false,
                           &volume_shadow_overflow_ring_[async_slot]);
      material_shadow_heads_.clear_to_zero();
      PassSimple build("Volume.IndexMaterialHitsIndirect");
      build.init();
      build.shader_set(inst_.shaders.static_shader_get(RAY_MATERIAL_SHADOW_INDEX_INDIRECT));
      build.bind_ssbo("material_shadow_hits", &material_shadow_hits_);
      build.bind_ssbo("material_shadow_heads", &material_shadow_heads_);
      build.bind_ssbo("material_shadow_count", &material_shadow_count_);
      build.dispatch(shadow_tint_hit_dispatch_);
      build.barrier(GPU_BARRIER_SHADER_STORAGE);
      inst_.manager->submit(build);
      material_shadow_phase_ = 2;
      inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
      volume_shadow_overflow_in_flight_[async_slot] = true;
      volume_shadow_overflow_pending_flush_[async_slot] = true;
      material_shadow_phase_ = 0;
      if (log_perf) {
        std::fprintf(stderr,
                     "EEVEE HWRT volume indirect=1 capacity=%u elapsed_ms=%.3f\n",
                     capacity,
                     (BLI_time_now_seconds() - start) * 1000.0);
      }
      return;
    }
  }

  inst_.uniform_data.push_update();
  {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    shadow_tint_entries_.resize(entries.size());
    for (const int index : materials.index_range()) {
      const int entry = materials[index];
      shadow_tint_entries_[entry] = uint2(index, entries[entry].resource_handle.index());
    }
  }
  shadow_tint_entries_.push_update();
  material_shadow_ray_[0] = {};
  material_shadow_ray_[0].range.x = 1u;
  material_shadow_ray_.push_update();

  uint capacity = std::min(max_hits, uint(material_shadow_hits_.capacity()));
  for (int attempt = 0; attempt < 2; attempt++) {
    material_shadow_hits_.ensure_capacity(capacity);
    const uint buckets = std::bit_floor(capacity);
    material_shadow_heads_.ensure_capacity(buckets);
    material_shadow_count_[0] = 0;
    material_shadow_count_[1] = capacity;
    material_shadow_count_[2] = buckets - 1;
    material_shadow_count_[3] = 0;
    material_shadow_count_.push_update();
    material_shadow_phase_ = 1;
    inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
    material_shadow_count_.read();
    const uint count = material_shadow_count_[0];
    if (count == 0u) {
      if (volume_shadow_force_sync_frames_ > 0) {
        volume_shadow_force_sync_frames_--;
      }
      if (inst_.is_viewport() && !inst_.is_viewport_image_render) {
        material_shadow_zero_confirmed_.add_overwrite(key, true);
      }
      if (log_perf) {
        std::fprintf(stderr,
                     "EEVEE HWRT volume count=0 speculative=0 elapsed_ms=%.3f\n",
                     (BLI_time_now_seconds() - start) * 1000.0);
      }
      material_shadow_phase_ = 0;
      return;
    }
    if (count > capacity && count <= max_hits && attempt == 0) {
      capacity = std::min(max_hits, std::bit_ceil(count));
      continue;
    }
    if (volume_shadow_force_sync_frames_ > 0) {
      volume_shadow_force_sync_frames_--;
    }
    if (inst_.is_viewport() && !inst_.is_viewport_image_render) {
      material_shadow_zero_confirmed_.add_overwrite(key, false);
      volume_shadow_indirect_confirmed_.add_overwrite(key, true);
      volume_shadow_hit_capacity_ = std::min(
          max_hits, std::max(volume_shadow_hit_capacity_, std::max(65536u, uint(std::bit_ceil(count)))));
    }
    if (log_perf) {
      std::fprintf(stderr,
                   "EEVEE HWRT volume count=%u speculative=0 elapsed_ms=%.3f\n",
                   count,
                   (BLI_time_now_seconds() - start) * 1000.0);
    }
    const uint usable = std::min(count, capacity);
    if (count > max_hits) {
      inst_.info_append_i18n(
          "Warning: volume transparent shadow replay exceeded buffer capacity ({} > {})",
          count,
          max_hits);
    }
    GPUHardwareRaytraceShadowTintCapture capture;
    capture.hit_capacity = int(usable);
    evaluate_shadow_tint(view,
                         nullptr,
                         nullptr,
                         extent,
                         materials,
                         capture,
                         0,
                         0.0f,
                         -1,
                         false,
                         nullptr,
                         false,
                         nullptr);
    material_shadow_heads_.clear_to_zero();
    PassSimple build("Volume.IndexMaterialHits");
    build.init();
    build.shader_set(inst_.shaders.static_shader_get(RAY_MATERIAL_SHADOW_INDEX));
    build.bind_ssbo("material_shadow_hits", &material_shadow_hits_);
    build.bind_ssbo("material_shadow_heads", &material_shadow_heads_);
    build.push_constant("index_range", int3(0, int(usable), int(buckets - 1)));
    build.dispatch(int3(divide_ceil_u(usable, 64u), 1, 1));
    build.barrier(GPU_BARRIER_SHADER_STORAGE);
    inst_.manager->submit(build);
    material_shadow_count_[3] = usable;
    material_shadow_count_.push_update();
    material_shadow_phase_ = 2;
    inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
    material_shadow_phase_ = 0;
    return;
  }
  material_shadow_phase_ = 0;
}

template void RayTraceModule::submit_material_pass(PassMain &, View &, bool, uint64_t);
template void RayTraceModule::submit_material_pass(PassSortable &, View &, bool, uint64_t);

bool RayTraceModule::prepare_forward_shadows(
    View &view, gpu::Texture *depth, int2 extent, int4 tile, bool depth_test)
{
  if (!forward_material_replay_ || !inst_.lights.hardware_shadow_layer_count()) {
    return true;
  }
  const int64_t pixels = int64_t(tile.z) * tile.w;
  const int64_t budget_words = std::min<size_t>(128ull << 20, GPU_max_storage_buffer_size()) / sizeof(uint);
  const int64_t max_records = (budget_words - pixels) / 9;
  if (max_records < pixels) {
    return false;
  }
  if (forward_receivers_ps_.is_empty()) {
    report_hardware_shadow_error("unable to collect forward receiver fragments within the replay budget");
    return false;
  }
  gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
  const draw::StorageOnlyDraw selection{forward_receiver_shaders_, depth_test};
  forward_receivers_fb_.ensure(GPU_ATTACHMENT_TEXTURE(depth));
  forward_receivers_fb_.bind();
  GPU_scissor(UNPACK4(tile));
  GPU_scissor_test(true);
  hardware_forward_shadow_options_.x = 2;
  forward_header_dummy_.ensure_2d_array(gpu::TextureFormat::UINT_32, int2(1), 1);
  const int64_t previous_records = (forward_receiver_words_.capacity() - pixels) / 9;
  uint capacity = uint(std::clamp(previous_records, pixels, max_records)), count;
  int attempts = 0;
  do {
    attempts++;
    forward_receiver_words_.ensure_capacity(pixels + int64_t(capacity) * 9);
    forward_receiver_words_.clear_to_zero();
    forward_receiver_header_[0] = 0;
    forward_receiver_header_[1] = uint(tile.z);
    forward_receiver_header_[2] = uint(pixels);
    forward_receiver_header_[3] = capacity;
    forward_receiver_header_[4] = tile.x;
    forward_receiver_header_[5] = tile.y;
    forward_receiver_header_.push_update();
    inst_.manager->submit(forward_receivers_ps_, view, &selection);
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
    forward_receiver_header_.read();
    count = forward_receiver_header_[0];
    if (count > max_records) {
      break;
    }
    if (count <= capacity) {
      break;
    }
    capacity = count;
  } while (true);
  GPU_scissor_test(false);
  if (previous) {
    GPU_framebuffer_bind(previous);
  }
  hardware_forward_shadow_options_.x = 1;
  if (hardware_perf_logging_enabled()) {
    std::fprintf(stderr,
                 "EEVEE HWRT forward_receivers tile=%d,%d,%d,%d receivers=%u capacity=%u "
                 "attempts=%d split=%d\n",
                 UNPACK4(tile),
                 count,
                 capacity,
                 attempts,
                 int(count > max_records));
  }
  if (count > max_records) {
    return false;
  }
  if (count == 0) {
    return true;
  }
  const int width = std::min(extent.x, int(count));
  const int2 packed(width, int(divide_ceil_u(count, width)));
  if (packed.y > GPU_max_texture_size()) {
    return false;
  }
  constexpr auto usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  auto &hit = forward_hit_;
  hit.world_position.acquire_2d(packed, gpu::TextureFormat::SFLOAT_32_32_32_32, usage);
  hit.normal.acquire_2d(packed, gpu::TextureFormat::SFLOAT_16_16_16_16, usage);
  hit.identity.acquire_2d(packed, gpu::TextureFormat::UINT_32_32_32_32, usage);
  if (hit.world_position.is_valid() && hit.normal.is_valid() && hit.identity.is_valid()) {
    PassSimple unpack("Forward.UnpackReceivers");
    unpack.init();
    unpack.shader_set(inst_.shaders.static_shader_get(RAY_FORWARD_RECEIVERS));
    unpack.bind_ssbo("receiver_words", &forward_receiver_words_);
    unpack.bind_ssbo("receiver_header", &forward_receiver_header_);
    unpack.bind_image("receiver_position", &hit.world_position);
    unpack.bind_image("receiver_normal", &hit.normal);
    unpack.bind_image("receiver_identity", &hit.identity);
    unpack.dispatch(int3(math::divide_ceil(packed, int2(8)), 1));
    unpack.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(unpack);
    render_hardware_shadows(view, depth, packed, false, &hit);
  }
  hit.world_position.release();
  hit.normal.release();
  hit.identity.release();
  if (!hit.shadows_valid) {
    report_hardware_shadow_error("failed to resolve forward receiver visibility");
    return false;
  }
  forward_visibility_ref_ = hit.shadow_visibility;
  if (forward_cast_overlap_) {
    forward_overlap_ref_ = forward_overlap_tx_;
  }
  hardware_forward_shadow_options_.x = 3;
  return true;
}

void RayTraceModule::finish_forward_shadows(View &view)
{
  if (hardware_forward_shadow_options_.x == 3) {
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
    forward_receiver_header_.read();
    const uint count = forward_receiver_header_[0];
    if ((count & 0x80000000u) != 0u) {
      report_hardware_shadow_error("a forward fragment was missing from the receiver pass");
    }
    if ((count & 0x40000000u) != 0u) {
      report_hardware_shadow_error("a forward material requests shadows at a displaced receiver position or normal");
    }
    inst_.shadows.log_consumer(view, "forward", "per_fragment_ray_visibility");
    hardware_forward_shadow_options_.x = 1;
  }
  forward_visibility_ref_ = forward_visibility_dummy_;
  forward_overlap_ref_ = forward_visibility_dummy_;
  forward_overlap_tx_.free();
  forward_hit_.shadow_visibility.release();
  forward_hit_.shadows_valid = false;
}

void RayTraceModule::evaluate_shadow_tint(
    View &view,
    gpu::Texture *depth,
    gpu::Texture *visibility,
    int2 full_extent,
    Span<int> entries,
    const GPUHardwareRaytraceShadowTintCapture &capture,
    int layer,
    float saturation,
    int tile_index,
    bool reuse_passes,
    gpu::Texture *overlap,
    bool use_indirect_bounds,
    gpu::StorageBuf **overflow_buf)
{
  /* The traversal submitted an external Vulkan command buffer. The shared queue orders it
   * before these render-graph consumers, which read its compactable hit list. */
  GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  if (!reuse_passes) {
    hit_eval_count_buf_.resize(entries.size());
    hit_eval_offset_buf_.resize(entries.size());
    hit_eval_cursor_buf_.resize(entries.size());
    hit_eval_indirect_buf_.resize(entries.size());
  }

  const bool direct_order = entries.size() == 1;
  if (!direct_order) {
    shadow_tint_order_.ensure_capacity(capture.hit_capacity);
  }
  shadow_tint_replay_hits_ = capture.hits;
  shadow_tint_replay_rays_ = capture.rays;
  shadow_tint_replay_count_ = capture.count;
  gpu::StorageBuf **hits = visibility ? &shadow_tint_replay_hits_ : &material_shadow_hits_;
  gpu::StorageBuf **rays = visibility ? &shadow_tint_replay_rays_ : &material_shadow_ray_;
  gpu::StorageBuf **count = visibility ? &shadow_tint_replay_count_ : &material_shadow_count_;
  const bool indirect = tile_index >= 0;
  if (indirect) {
    gpu::StorageBuf **target_overflow =
        overflow_buf ? overflow_buf : &shadow_tint_tile_overflow_;
    shadow_tint_dispatch_ps_.init();
    shadow_tint_dispatch_ps_.shader_set(inst_.shaders.static_shader_get(RAY_SHADOW_TINT_DISPATCH));
    shadow_tint_dispatch_ps_.push_constant("shadow_tint_capacity", capture.hit_capacity);
    shadow_tint_dispatch_ps_.push_constant("shadow_tint_tile_index", tile_index);
    shadow_tint_dispatch_ps_.push_constant("shadow_tint_tile_extent", capture.extent);
    shadow_tint_dispatch_ps_.push_constant("shadow_tint_use_bounds", int(use_indirect_bounds));
    shadow_tint_dispatch_ps_.bind_ssbo("shadow_tint_count", count);
    shadow_tint_dispatch_ps_.bind_ssbo("shadow_tint_tile_overflow", target_overflow);
    shadow_tint_dispatch_ps_.bind_ssbo("shadow_tint_hit_dispatch", &shadow_tint_hit_dispatch_);
    shadow_tint_dispatch_ps_.bind_ssbo("shadow_tint_resolve_dispatch", &shadow_tint_resolve_dispatch_);
    shadow_tint_dispatch_ps_.bind_ssbo("shadow_tint_bounds_buf", &shadow_tint_bounds_buf_);
    shadow_tint_dispatch_ps_.bind_ssbo("shadow_tint_bounds_overflow", &shadow_tint_bounds_overflow_);
    shadow_tint_dispatch_ps_.dispatch(int3(1));
    shadow_tint_dispatch_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
    inst_.manager->submit(shadow_tint_dispatch_ps_);
  }
  auto bind_hits = [&](PassSimple &pass) {
    pass.push_constant("shadow_tint_capacity", capture.hit_capacity);
    pass.bind_ssbo("shadow_tint_count", count);
    pass.bind_ssbo("shadow_tint_hits", hits);
    pass.bind_ssbo("shadow_tint_rays", rays);
    pass.bind_ssbo("shadow_tint_entries", &shadow_tint_entries_);
  };
  const int3 dispatch = int3(divide_ceil_u(capture.hit_capacity, 64), 1, 1);
  auto dispatch_hits = [&](PassSimple &pass) {
    if (indirect) {
      pass.dispatch(shadow_tint_hit_dispatch_);
    }
    else {
      pass.dispatch(dispatch);
    }
  };
  if (!direct_order) {
    hit_eval_count_buf_.clear_to_zero();
    if (!reuse_passes) {
      shadow_tint_count_ps_.init();
      shadow_tint_count_ps_.shader_set(inst_.shaders.static_shader_get(RAY_SHADOW_TINT_COUNT));
      bind_hits(shadow_tint_count_ps_);
      shadow_tint_count_ps_.bind_ssbo("hit_eval_count_buf", &hit_eval_count_buf_);
      dispatch_hits(shadow_tint_count_ps_);
      shadow_tint_count_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
    }
    inst_.manager->submit(shadow_tint_count_ps_);
  }

  if (!reuse_passes) {
    hit_eval_prefix_ps_.init();
    hit_eval_prefix_ps_.shader_set(inst_.shaders.static_shader_get(RAY_HIT_EVAL_PREFIX));
    hit_eval_prefix_ps_.push_constant("scene_entry_count", int(entries.size()));
    if (direct_order) {
      hit_eval_prefix_ps_.bind_ssbo("hit_eval_count_buf", count);
    }
    else {
      hit_eval_prefix_ps_.bind_ssbo("hit_eval_count_buf", &hit_eval_count_buf_);
    }
    hit_eval_prefix_ps_.bind_ssbo("hit_eval_offset_buf", &hit_eval_offset_buf_);
    hit_eval_prefix_ps_.bind_ssbo("hit_eval_cursor_buf", &hit_eval_cursor_buf_);
    hit_eval_prefix_ps_.bind_ssbo("hit_eval_indirect_draw_buf", &hit_eval_indirect_buf_);
    hit_eval_prefix_ps_.dispatch(int3(1));
    hit_eval_prefix_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
  }
  inst_.manager->submit(hit_eval_prefix_ps_);

  if (!direct_order) {
    if (!reuse_passes) {
      shadow_tint_compact_ps_.init();
      shadow_tint_compact_ps_.shader_set(inst_.shaders.static_shader_get(RAY_SHADOW_TINT_COMPACT));
      bind_hits(shadow_tint_compact_ps_);
      shadow_tint_compact_ps_.bind_ssbo("hit_eval_offset_buf", &hit_eval_offset_buf_);
      shadow_tint_compact_ps_.bind_ssbo("hit_eval_cursor_buf", &hit_eval_cursor_buf_);
      shadow_tint_compact_ps_.bind_ssbo("shadow_tint_order", &shadow_tint_order_);
      dispatch_hits(shadow_tint_compact_ps_);
      shadow_tint_compact_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
    }
    inst_.manager->submit(shadow_tint_compact_ps_);
  }
  GPU_storagebuf_sync_as_indirect_buffer(hit_eval_indirect_buf_);

  gpu::FrameBuffer *previous_fb = GPU_framebuffer_active_get();
  if (!reuse_passes) {
    if (depth && GPU_texture_width(depth) == full_extent.x && GPU_texture_height(depth) == full_extent.y) {
      hit_eval_fb_.ensure(GPU_ATTACHMENT_TEXTURE(depth));
    }
    else {
      hit_eval_fb_.ensure(GPU_ATTACHMENT_NONE);
      hit_eval_fb_.ensure(full_extent);
    }
    hit_eval_ps_.init();
    hit_eval_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);
    hit_eval_ps_.framebuffer_set(&hit_eval_fb_);
    for (const int i : entries.index_range()) {
      const PathTracingModule::ShadowReplayEntry &re =
          inst_.path_tracing.shadow_replay_entries()[entries[i]];
      gpu::Batch *batch = re.batch;
      GPUMaterial *tint_material = re.material;
      ResourceHandle resource_handle = re.resource_handle;
      /* Replay passes are recorded after Manager::end_sync has drained deferred textures. */
      hit_eval_ps_.material_set(
          *inst_.manager, tint_material, false, inst_.anisotropic_filtering);
      hit_eval_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
      hit_eval_ps_.bind_resources(inst_.uniform_data);
      hit_eval_ps_.bind_resources(inst_.sampling);
      hit_eval_ps_.bind_ssbo("shadow_tint_hits", hits);
      hit_eval_ps_.bind_ssbo("shadow_tint_order", &shadow_tint_order_);
      hit_eval_ps_.bind_ssbo("shadow_tint_entries", &shadow_tint_entries_);
      hit_eval_ps_.bind_ssbo("shadow_tint_rays", rays);
      hit_eval_ps_.push_constant("shadow_tint_grid", full_extent);
      hit_eval_ps_.push_constant("shadow_tint_direct_order", direct_order);
      hit_eval_ps_.push_constant("hit_eval_index_start",
                                 batch->elem ? int(batch->elem->index_start_get()) : 0);
      hit_eval_ps_.draw_expand_indirect(batch,
                                        GPU_PRIM_TRIS,
                                        1,
                                        &hit_eval_indirect_buf_,
                                        uint32_t(sizeof(DrawCommandArray) * i),
                                        ResourceIDRange(resource_handle).first);
    }
    hit_eval_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  hit_eval_fb_.bind();
  GPU_framebuffer_viewport_set(hit_eval_fb_, 0, 0, UNPACK2(full_extent));
  inst_.manager->submit(hit_eval_ps_, view);
  if (previous_fb) {
    GPU_framebuffer_bind(previous_fb);
  }

  if (!visibility) {
    return;
  }
  shadow_tint_resolve_ps_.init();
  shadow_tint_resolve_ps_.shader_set(inst_.shaders.static_shader_get(RAY_SHADOW_TINT_RESOLVE));
  shadow_tint_resolve_ps_.push_constant(
      "shadow_tint_rect", int4(capture.offset, capture.extent));
  shadow_tint_resolve_ps_.push_constant("shadow_tint_samples", capture.samples);
  shadow_tint_resolve_ps_.push_constant("shadow_tint_layer", layer);
  shadow_tint_resolve_ps_.push_constant("shadow_tint_saturation", saturation);
  shadow_tint_resolve_ps_.push_constant("shadow_tint_use_bounds", int(use_indirect_bounds));
  shadow_tint_resolve_ps_.bind_ssbo("shadow_tint_hits", hits);
  shadow_tint_resolve_ps_.bind_ssbo("shadow_tint_rays", rays);
  shadow_tint_resolve_ps_.bind_ssbo("shadow_tint_bounds_buf", &shadow_tint_bounds_buf_);
  shadow_tint_resolve_ps_.bind_image("shadow_tint_visibility", visibility);
  if (!overlap) {
    shadow_tint_overlap_dummy_.ensure_2d_array(gpu::TextureFormat::UNORM_8, int2(1), 1,
                                               GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
    overlap = shadow_tint_overlap_dummy_;
  }
  shadow_tint_resolve_ps_.bind_image("shadow_tint_overlap", overlap);
  if (indirect) {
    shadow_tint_resolve_ps_.dispatch(shadow_tint_resolve_dispatch_);
  }
  else {
    shadow_tint_resolve_ps_.dispatch(int3(math::divide_ceil(capture.extent, int2(8)), 1));
  }
  shadow_tint_resolve_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  inst_.manager->submit(shadow_tint_resolve_ps_);
}

/* Project a conservative enclosure of the same influence sphere used by light culling.
 * A box crossing the eye plane needs full XY coverage; the kernel still tests receiver depth. */
static int4 local_shadow_receiver_rect(const View &view, int2 extent, float3 center, float radius)
{
  const int4 full(int2(0), extent);
  for (const float4 &plane : view.frustum_planes_get()) {
    if (math::dot(plane.xyz(), center) + plane.w < -radius) {
      return int4(0);
    }
  }
  const float4x4 matrix = view.persmat();
  float2 lo(1.0f), hi(-1.0f);
  for (const int corner : IndexRange(8)) {
    const float3 sign((corner & 1) ? 1 : -1, (corner & 2) ? 1 : -1, (corner & 4) ? 1 : -1);
    const float4 clip = matrix * float4(center + sign * radius, 1.0f);
    if (!(clip.w > 1e-6f)) {
      return full;
    }
    const float2 ndc = clip.xy() / clip.w;
    lo = math::min(lo, ndc);
    hi = math::max(hi, ndc);
  }
  const float2 scale = float2(extent) * 0.5f;
  const int2 begin = math::clamp(int2(math::floor((math::clamp(lo, float2(-1), float2(1)) + 1.0f) * scale)) - 1,
                                 int2(0), extent);
  const int2 end = math::clamp(int2(math::ceil((math::clamp(hi, float2(-1), float2(1)) + 1.0f) * scale)) + 1,
                               int2(0), extent);
  return int4(begin, math::max(end - begin, int2(0)));
}

void RayTraceModule::render_hardware_shadows(View &view,
                                             gpu::Texture *depth_tx,
                                             int2 extent,
                                             bool from_prepass,
                                             ForwardShadowReceivers *hit,
                                             bool batch_deferred_tiles,
                                             PassMain * /*pt_receivers*/,
                                             gpu::Texture *receiver_mask_tx)
{
  poll_async_shadow_tint_overflows();
  bool &ready = hit ? hit->shadows_valid : hardware_shadow_ready_;
  ready = false;
  const int lights_len = inst_.lights.light_count();
  const int layers = inst_.lights.hardware_shadow_layer_count();
  const bool request_overlap = hit ? forward_cast_overlap_ :
                               !hit && inst_.pipelines.hardware_shadow_classifies_receivers() &&
                                   inst_.pipelines.has_hardware_cast_shadow_overlap;
  Texture &overlap = hit ? forward_overlap_tx_ : hardware_shadow_overlap_tx_;
  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  auto reset_overlap = [&]() {
    const float zero = 0.0f;
    hardware_shadow_overlap_tx_.ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ, &zero);
  };
  const float unoccluded[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  if (!use_hardware_shadows() || layers == 0 ||
      inst_.sync.hardware_raytrace_scene_entries().is_empty())
  {
    if (hit) {
      hit->shadow_visibility.acquire_2d_array(int2(1), 1, gpu::TextureFormat::SFLOAT_16_16_16_16);
      hit->shadow_visibility.clear(float4(1.0f));
      return;
    }
    reset_overlap();
    hardware_shadow_visibility_tx_.ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1,
        GPU_TEXTURE_USAGE_SHADER_READ, unoccluded);
    return;
  }

  if (!inst_.path_tracing.can_use_pt_hardware_shadows()) {
    if (!hit && !request_overlap) {
      reset_overlap();
    }
    if (hit) {
      hit->shadow_visibility.acquire_2d_array(int2(1), 1, gpu::TextureFormat::SFLOAT_16_16_16_16);
      hit->shadow_visibility.clear(float4(1.0f));
    }
    else {
      hardware_shadow_visibility_tx_.ensure_2d_array(
          gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1,
          GPU_TEXTURE_USAGE_SHADER_READ, unoccluded);
    }
    if (!inst_.path_tracing.has_pt_hardware_shadow_pipeline()) {
      report_hardware_shadow_error("PT-native hardware shadow pipeline is unavailable");
    }
    else {
      ready = true;
    }
    return;
  }

  {
    std::optional<ScopedTelemetrySample> shadow_sample;
    if (batch_deferred_tiles) {
      shadow_sample.emplace(inst_.telemetry, TelemetryStageId::MainDeferredHardwareShadows);
    }
    if (!hit && !request_overlap) {
      reset_overlap();
    }
    if (hit) {
      hit->shadow_visibility.acquire_2d_array(
          extent, layers, gpu::TextureFormat::SFLOAT_16_16_16_16, usage);
    }
    else {
      hardware_shadow_visibility_tx_.ensure_2d_array(
          gpu::TextureFormat::SFLOAT_16_16_16_16, extent, layers, usage);
    }
    Texture &visibility = hit ? static_cast<Texture &>(hit->shadow_visibility) :
                                hardware_shadow_visibility_tx_;
    if (!visibility.is_valid()) {
      if (request_overlap) {
        reset_overlap();
      }
      report_hardware_shadow_error("insufficient memory for the shadow visibility buffer");
      hardware_shadow_visibility_tx_.ensure_2d_array(
          gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ, unoccluded);
      return;
    }
    visibility.clear(float4(1.0f));
    bool write_overlap = false;
    if (request_overlap) {
      overlap.ensure_2d_array(gpu::TextureFormat::UNORM_8, extent, layers, usage);
      write_overlap = overlap.is_valid();
      if (write_overlap) {
        overlap.clear(float4(0.0f));
      }
      else {
        reset_overlap();
        report_hardware_shadow_error("insufficient memory for self/cast shadow classification");
        return;
      }
    }
    const bool log_perf = hardware_perf_logging_enabled();
    const double start = log_perf ? BLI_time_now_seconds() : 0.0;
    const SceneEEVEE &options = inst_.scene->eevee;
    const float saturation = inst_.path_tracing.enabled() ?
                                 1.0f :
                                 options.hardware_raytracing_shadow_color_intensity;
    const int sample_count = clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
    const Span<PathTracingModule::ShadowReplayEntry> replay_entries =
        inst_.path_tracing.shadow_replay_entries();
    Vector<int> tint_entries;
    /* The hit shader fetches the original resource handle per hit. Instances that share
     * both the index/attribute streams and the shader can use one indirect draw. */
    Map<std::pair<gpu::Batch *, GPUMaterial *>, int> draw_indices;
    if (!replay_entries.is_empty()) {
      shadow_tint_entries_.resize(replay_entries.size());
    }
    int hits_per_ray = 0;
    bool replay_capacity_proven = true;
    for (const int i : replay_entries.index_range()) {
      const PathTracingModule::ShadowReplayEntry &re = replay_entries[i];
      if (!re.material || !re.batch) {
        continue;
      }
      const int draw_index = draw_indices.lookup_or_add({re.batch, re.material},
                                                        int(tint_entries.size()));
      if (draw_index == tint_entries.size()) {
        tint_entries.append(i);
      }
      shadow_tint_entries_[i] = uint2(draw_index, re.resource_handle.index());
      /* Each instance can generate its own hits, including those in the same draw. */
      const int triangles = re.triangles > 0 ? re.triangles : 8;
      replay_capacity_proven &= re.batch->elem && triangles <= 8 - hits_per_ray;
      hits_per_ray = std::min(8, hits_per_ray + std::min(triangles, 8));
    }
    bool success = true;
    int tint_tiles = 0, tint_readbacks = 0, tint_overflows = 0, async_overflow_used = 0;
    if (hits_per_ray == 0) {
      success = inst_.path_tracing.render_hardware_shadows(
          view,
          depth_tx,
          visibility.gpu_texture(),
          write_overlap ? overlap.gpu_texture() : nullptr,
          extent,
          from_prepass,
          hit ? hit->world_position.gpu_texture() : nullptr,
          hit ? hit->normal.gpu_texture() : nullptr,
          hit ? hit->identity.gpu_texture() : nullptr,
          write_overlap,
          nullptr,
          -1,
          int4(0),
          0.0f,
          receiver_mask_tx);
    }
    else {
      shadow_tint_entries_.push_update();

      const size_t tint_record_bytes = sizeof(HardwareShadowTintHit) + sizeof(uint);
      const int tint_packed_hits = replay_capacity_proven ? hits_per_ray : 2;
      const size_t tint_budget = std::min<size_t>(128u * 1024u * 1024u, GPU_max_storage_buffer_size());
      struct PendingTintTile {
        int light_index;
        int shadow_layer;
        int samples;
        int hit_capacity;
        int ray_capacity;
        size_t budget;
        size_t record_bytes;
        int4 rect;
        int4 receiver_rect;
        float influence_radius;
      };
      Vector<PendingTintTile> pending_tint_tiles;
      auto split_tile = [](Vector<int4> &work, int4 tile) {
        const int axis = tile.z >= tile.w ? 0 : 1;
        int4 first = tile, second = tile;
        first[axis + 2] /= 2;
        second[axis] += first[axis + 2];
        second[axis + 2] -= first[axis + 2];
        work.append(second);
        work.append(first);
      };
      for (const int li : IndexRange(lights_len)) {
        const LightData &light = inst_.lights.sync_light(li);
        if (light.hwrt_shadow_layer < 0) {
          continue;
        }
        int4 receiver_rect(int2(0), extent);
        float influence_radius = 0.0f;
        if (!hit && !is_sun_light(light.type) && material_shadow_shaders_.is_empty() &&
            !inst_.pipelines.has_hardware_receiver_depth && !inst_.pipelines.has_raycast)
        {
          const float radius = light.local.local.influence_radius_max;
          if (radius > 0.0f && std::isfinite(radius)) {
            influence_radius = radius * (1.0f + 1e-5f) + 1e-6f;
            receiver_rect = local_shadow_receiver_rect(view, extent, light.position(), influence_radius);
            if (receiver_rect.z == 0 || receiver_rect.w == 0) {
              continue;
            }
          }
        }
        const float radius = is_area_light(light.type) ?
                                 math::reduce_max(light.area.hwrt_shadow_half_size) :
                                 light.hwrt_shadow_size;
        const int samples = radius > 1.0e-6f ? sample_count : 1;
        const size_t bpp = samples * (sizeof(HardwareShadowTintRay) + tint_packed_hits * tint_record_bytes);
        const int tile_pixels = int(std::max<size_t>(tint_budget / bpp, 1));
        const int tile_width = std::min(receiver_rect.z, tile_pixels);
        const int tile_height = std::min(receiver_rect.w, std::max(tile_pixels / tile_width, 1));
        const int ray_capacity = tile_width * tile_height * samples;
        const size_t hit_budget = tint_budget - ray_capacity * sizeof(HardwareShadowTintRay);
        const int hit_capacity = std::min(ray_capacity * hits_per_ray, int(hit_budget / tint_record_bytes));
        for (int y = 0; y < receiver_rect.w; y += tile_height) {
          for (int x = 0; x < receiver_rect.z; x += tile_width) {
            pending_tint_tiles.append({li,
                                       light.hwrt_shadow_layer,
                                       samples,
                                       hit_capacity,
                                       ray_capacity,
                                       tint_budget,
                                       tint_record_bytes,
                                       int4(receiver_rect.x + x,
                                            receiver_rect.y + y,
                                            std::min(tile_width, receiver_rect.z - x),
                                            std::min(tile_height, receiver_rect.w - y)),
                                       receiver_rect,
                                       influence_radius});
          }
        }
      }

      if (!pending_tint_tiles.is_empty() && success) {
        int max_hit_cap = 0;
        int max_ray_cap = 0;
        for (const PendingTintTile &item : pending_tint_tiles) {
          max_hit_cap = std::max(max_hit_cap, item.hit_capacity);
          max_ray_cap = std::max(max_ray_cap, item.ray_capacity);
        }
        /* Pre-allocate before the tile loop so buffer pointers stay invariant when
         * evaluate_shadow_tint() runs with reuse_passes=true. */
        shadow_tint_hits_.ensure_capacity(max_hit_cap);
        shadow_tint_rays_.ensure_capacity(max_ray_cap);
        if (tint_entries.size() > 1) {
          shadow_tint_order_.ensure_capacity(max_hit_cap);
        }
        shadow_tint_bounds_buf_.push_update();
        shadow_tint_bounds_overflow_.push_update();

        const bool use_indirect_tint = !std::getenv("BLENDER_EEVEE_HWRT_SYNC_TINT");
        Vector<std::pair<PendingTintTile, Vector<int4>>> sync_retries;
        if (use_indirect_tint) {
          int async_slot = -1;
          const bool want_async_overflow = inst_.is_viewport() && !inst_.is_viewport_image_render &&
                                           !replay_capacity_proven &&
                                           shadow_tint_force_sync_frames_ == 0 &&
                                           pending_tint_tiles.size() <= kShadowTintOverflowMaxTiles &&
                                           !std::getenv("BLENDER_EEVEE_HWRT_SYNC_OVERFLOW");
          if (want_async_overflow) {
            for (int k = 0; k < 6; k++) {
              const int candidate = (shadow_tint_overflow_cursor_ + k) % 6;
              if (!shadow_tint_overflow_in_flight_[candidate]) {
                async_slot = candidate;
                shadow_tint_overflow_cursor_ = (candidate + 1) % 6;
                break;
              }
            }
          }
          draw::StorageArrayBuffer<uint, kShadowTintOverflowMaxTiles, true> &active_overflow =
              (async_slot >= 0) ? shadow_tint_overflow_ring_[async_slot] :
                                  shadow_tint_tile_overflow_;
          if (async_slot < 0 && pending_tint_tiles.size() > shadow_tint_tile_overflow_.size()) {
            shadow_tint_tile_overflow_.resize(pending_tint_tiles.size());
          }
          GPU_storagebuf_clear_to_zero(active_overflow);

          int prev_hit_capacity = -1;
          for (int index = int(pending_tint_tiles.size()) - 1; index >= 0 && success; index--) {
            const PendingTintTile &item = pending_tint_tiles[index];
            GPUHardwareRaytraceShadowTintCapture capture;
            capture.hits = shadow_tint_hits_;
            capture.rays = shadow_tint_rays_;
            capture.count = shadow_tint_count_;
            capture.samples = item.samples;
            capture.offset = item.rect.xy();
            capture.extent = int2(item.rect.z, item.rect.w);
            capture.hit_capacity = item.hit_capacity;
            GPU_storagebuf_clear_to_zero(capture.count);
            tint_tiles++;
            success = inst_.path_tracing.render_hardware_shadows(
                view,
                depth_tx,
                visibility.gpu_texture(),
                write_overlap ? overlap.gpu_texture() : nullptr,
                extent,
                from_prepass,
                hit ? hit->world_position.gpu_texture() : nullptr,
                hit ? hit->normal.gpu_texture() : nullptr,
                hit ? hit->identity.gpu_texture() : nullptr,
                write_overlap,
                &capture,
                item.light_index,
                item.receiver_rect,
                item.influence_radius,
                receiver_mask_tx);
            if (!success) {
              break;
            }
            const bool reuse_passes = (prev_hit_capacity == item.hit_capacity);
            prev_hit_capacity = item.hit_capacity;
            evaluate_shadow_tint(view,
                                 depth_tx,
                                 visibility,
                                 extent,
                                 tint_entries,
                                 capture,
                                 item.shadow_layer,
                                 saturation,
                                 index,
                                 reuse_passes,
                                 write_overlap ? overlap.gpu_texture() : nullptr,
                                 false,
                                 &active_overflow);
          }

          if (!replay_capacity_proven && success) {
            if (async_slot >= 0) {
              shadow_tint_overflow_in_flight_[async_slot] = true;
              shadow_tint_overflow_pending_flush_[async_slot] = true;
              async_overflow_used = 1;
            }
            else {
              GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
              shadow_tint_tile_overflow_.read();
              tint_readbacks++;
              if (shadow_tint_force_sync_frames_ > 0) {
                shadow_tint_force_sync_frames_--;
              }
              for (int index = 0; index < pending_tint_tiles.size(); index++) {
                if (shadow_tint_tile_overflow_[index] != 0u) {
                  tint_overflows++;
                  const PendingTintTile &item = pending_tint_tiles[index];
                  Vector<int4> retries;
                  if (item.rect.z > 1 || item.rect.w > 1) {
                    split_tile(retries, item.rect);
                  }
                  else if (item.rect.z > 0 && item.rect.w > 0) {
                    retries.append(item.rect);
                  }
                  if (!retries.is_empty()) {
                    sync_retries.append({item, std::move(retries)});
                  }
                }
              }
            }
          }
        }
        else {
          for (const PendingTintTile &item : pending_tint_tiles) {
            Vector<int4> work;
            work.append(item.rect);
            sync_retries.append({item, std::move(work)});
          }
        }

        for (auto &[item, tiles] : sync_retries) {
          int hit_capacity = item.hit_capacity;
          while (!tiles.is_empty() && success) {
            const int4 tile = tiles.pop_last();
            GPUHardwareRaytraceShadowTintCapture capture;
            capture.hits = shadow_tint_hits_;
            capture.rays = shadow_tint_rays_;
            capture.count = shadow_tint_count_;
            capture.samples = item.samples;
            capture.offset = tile.xy();
            capture.extent = int2(tile.z, tile.w);
            capture.hit_capacity = hit_capacity;
            GPU_storagebuf_clear_to_zero(capture.count);
            GPU_flush();
            tint_tiles++;
            success = inst_.path_tracing.render_hardware_shadows(
                view,
                depth_tx,
                visibility.gpu_texture(),
                write_overlap ? overlap.gpu_texture() : nullptr,
                extent,
                from_prepass,
                hit ? hit->world_position.gpu_texture() : nullptr,
                hit ? hit->normal.gpu_texture() : nullptr,
                hit ? hit->identity.gpu_texture() : nullptr,
                write_overlap,
                &capture,
                item.light_index,
                item.receiver_rect,
                item.influence_radius,
                receiver_mask_tx);
            if (!success) {
              break;
            }
            GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
            shadow_tint_count_.read();
            tint_readbacks++;
            const uint hit_count = shadow_tint_count_[0];
            if (hit_count == 0) {
              continue;
            }
            if (hit_count > uint(hit_capacity)) {
              tint_overflows++;
              if (tile.z > 1 || tile.w > 1) {
                split_tile(tiles, tile);
              }
              else if (hit_count <= item.budget / item.record_bytes) {
                hit_capacity = int(hit_count);
                shadow_tint_hits_.ensure_capacity(hit_capacity);
                tiles.append(tile);
              }
              else {
                report_hardware_shadow_error(
                    "a single pixel exceeds the shadow material replay memory budget");
                success = false;
              }
              continue;
            }
            capture.hit_capacity = int(hit_count);
            evaluate_shadow_tint(view,
                                 depth_tx,
                                 visibility,
                                 extent,
                                 tint_entries,
                                 capture,
                                 item.shadow_layer,
                                 saturation,
                                 -1,
                                 false,
                                 write_overlap ? overlap.gpu_texture() : nullptr,
                                 false,
                                 nullptr);
          }
        }
      }
    }
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    ready = success;
    if (!success) {
      report_hardware_shadow_error("PT-native hardware shadow dispatch failed");
    }
    if (log_perf) {
      std::fprintf(stderr,
                   "EEVEE HWRT primary_shadows backend=pt_native lights=%d samples=%d success=%d "
                   "submit_ms=%.3f receiver=%s tint_tiles=%d tint_readbacks=%d tint_overflows=%d "
                   "async_overflow=%d replay_entries=%d replay_draws=%d\n",
                   layers,
                   sample_count,
                   int(success),
                   (BLI_time_now_seconds() - start) * 1000.0,
                   hit ? "forward" : from_prepass ? "prepass" : "gbuffer",
                   tint_tiles,
                   tint_readbacks,
                   tint_overflows,
                   async_overflow_used,
                   int(replay_entries.size()),
                   int(tint_entries.size()));
    }
    return;
  }
}

}  // namespace blender::eevee
