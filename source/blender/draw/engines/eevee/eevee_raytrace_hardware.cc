/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Hardware scene lifecycle and dispatch, ported from Nuru c603d408e9f3.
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

RayTraceModule::~RayTraceModule()
{
  free_hardware_rt_scene_cache();
  GPU_hardware_raytrace_scene_free(hardware_forward_empty_scene_);
}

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

bool RayTraceModule::use_pt_primary_hardware_shadows() const
{
  if (!use_hardware_shadows()) {
    return false;
  }
  if (std::getenv("BLENDER_EEVEE_DISABLE_PT_SHADOWS") != nullptr) {
    return false;
  }
  return inst_.path_tracing.can_use_pt_hardware_shadows();
}

bool RayTraceModule::use_pt_hardware_shadows() const
{
  return use_pt_primary_hardware_shadows();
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
  if (use_pt_primary_hardware_shadows()) {
    inst_.path_tracing.sync_shadow_shells();
  }
  if (use_pt_primary_hardware_shadows() || has_hardware_raycast_) {
    if (hardware_rt_scene_cache_ != nullptr) {
      free_hardware_rt_scene_cache();
    }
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
  const bool needs_shadow_scene = hardware_shadows &&
                                  (has_forward_hardware_shadows_ || !material_shadow_shaders_.is_empty() ||
                                   (volume_shadows && inst_.lights.hardware_shadow_layer_count() > 0));
  const bool needs_scene = has_hardware_raycast_ || needs_shadow_scene;
  GPUHardwareRaytraceScene *scene = needs_scene ? acquire_hardware_rt_scene(nullptr) : nullptr;
  const uint64_t generation = inst_.sync.hardware_raytrace_sync_generation();
  if (hardware_raycast_attribute_generation_ != generation) {
    hardware_raycast_attributes_ = nullptr;
    hardware_raycast_attributes_ready_ = 0;
    if (hardware_raycast_attribute_names_.is_empty()) {
      if (hardware_rt_scene_cache_) {
        GPU_hardware_raytrace_attributes_update(*hardware_rt_scene_cache_, {}, {}, false);
      }
    }
    else if (scene) {
      Vector<GPUHardwareRaytraceAttributeSource> sources;
      bool geometry_dirty = false;
      for (const HardwareRaytraceSceneEntry &entry : hardware_rt_scene_entries_cache_) {
        if (!entry.batch) {
          continue;
        }
        GPUHardwareRaytraceAttributeSource source{nullptr, entry.batch};
        if (entry.visible_raycast && !entry.is_sculpt && entry.hit_eval_object) {
          const Mesh *evaluated = id_cast<Mesh *>(entry.hit_eval_object->data);
          if (evaluated) {
            const Mesh &draw_mesh = DRW_object_get_data_for_drawing<Mesh>(*entry.hit_eval_object);
            const bool has_gpu_subdiv = BKE_subsurf_modifier_has_gpu_subdiv(evaluated);
            const auto wrapper_type = draw_mesh.runtime->wrapper_type;
            /* CPU evaluation can mark the coarse mesh as SUBD while GPU drawing still uses it. */
            if (!draw_mesh.runtime->edit_mesh &&
                (wrapper_type == ME_WRAPPER_TYPE_MDATA ||
                 (has_gpu_subdiv && wrapper_type == ME_WRAPPER_TYPE_SUBD)))
            {
              if (has_gpu_subdiv) {
                source.subdiv_corners_num = draw::mesh_batch_cache_subdiv_corners_num(draw_mesh);
                if (source.subdiv_corners_num != 0) {
                  source.mesh = &draw_mesh;
                }
              }
              else {
                source.mesh = &draw_mesh;
              }
            }
          }
        }
        sources.append(source);
        geometry_dirty |= source.mesh != nullptr && (entry.recalc & ID_RECALC_GEOMETRY) != 0;
      }
      hardware_raycast_attributes_ = GPU_hardware_raytrace_attributes_update(
          *scene,
          sources,
          hardware_raycast_attribute_names_,
          geometry_dirty,
          [](const Mesh &mesh, const UString name, const int max_components) {
            return draw::mesh_batch_cache_extract_subdiv_attribute(
                       mesh, name.ref(), max_components)
                .release();
          });
      hardware_raycast_attributes_ready_ = hardware_raycast_attributes_ != nullptr;
    }
    hardware_raycast_attribute_generation_ = generation;
  }
  if (hardware_material_passes_.is_empty() && !volume_shadows) {
    return;
  }
  forward_visibility_dummy_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1);
  forward_visibility_ref_ = forward_visibility_dummy_;
  forward_overlap_ref_ = forward_visibility_dummy_;
  forward_material_replay_ = hardware_shadows && has_forward_hardware_shadows_ &&
      (forward_cast_overlap_ || std::ranges::any_of(inst_.sync.hardware_raytrace_scene_entries(), [](const auto &entry) {
        return entry.casts_shadow && entry.shadow_tint_material != nullptr;
      }));
  const bool has_geometry = !inst_.sync.hardware_raytrace_scene_entries().is_empty();
  const bool ready = GPU_hardware_raytrace_forward_bindings(
      has_geometry ? scene : hardware_forward_empty_scene_, hardware_forward_bindings_);
  if (!ready) {
    if (needs_shadow_scene && !inst_.sync.hardware_raytrace_scene_entries().is_empty()) {
      report_hardware_shadow_error("unable to bind the shadow acceleration structure");
    }
    /* Submission can still execute binding commands in sub-passes without draws. */
    if (!hardware_forward_empty_scene_) {
      hardware_forward_empty_scene_ = GPU_hardware_raytrace_empty_scene();
    }
    if (!GPU_hardware_raytrace_forward_bindings(hardware_forward_empty_scene_,
                                                hardware_forward_bindings_))
    {
      const char *error = GPU_backend_get_error();
      hardware_shadow_error_ = error ? error :
                                       "Hardware ray tracing: unable to bind the material scene";
      return;
    }
  }
  if (!hardware_raycast_attributes_ready_) {
    hardware_raycast_attributes_ = hardware_forward_bindings_.alpha;
  }
  const SceneEEVEE &options = inst_.scene->eevee;
  hardware_forward_shadow_options_ = float4(
      ready && hardware_shadows ? 1.0f : 0.0f,
      float(hardware_forward_bindings_.shadow_geometry_flags),
      inst_.path_tracing.enabled() ? 1.0f : options.hardware_raytracing_shadow_transparency,
      inst_.path_tracing.enabled() ? 1.0f : options.hardware_raytracing_shadow_color_intensity);
  hardware_forward_shadow_samples_ = clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
  hardware_forward_shadow_frame_ = uint(inst_.sampling.sample_index());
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
  PassMain::Sub &pass = forward_receivers_ps_.sub(GPU_material_get_name(material));
  pass.state_set(DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
  pass.material_set(*inst_.manager, material, true, inst_.anisotropic_filtering);
  const blender::Material *blender_mat = GPU_material_get_material(material);
  if (GPU_material_is_outline_shell(material) && blender_mat != nullptr &&
      (blender_mat->outline_shell_flag & MA_OUTLINE_SHELL_SELF_OCCLUSION))
  {
    pass.bind_resources(inst_.outline_shell);
  }
  if (GPU_material_principled_npr_v2_has(material)) {
    pass.bind_texture(NPR_SHADOW_OBJECT_ID_TEX_SLOT, &inst_.render_buffers.object_id_tx);
    pass.bind_texture(NPR_SHADOW_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
  }
  pass.push_constant("surface_cull_mode", 0);
  bind_hardware_material_scene(pass, material);
  pass.draw(batch, range);
}

void RayTraceModule::poll_async_material_shadow_counts()
{
  uint data[4] = {};
  for (int s = 0; s < 6; s++) {
    if (!material_shadow_async_in_flight_[s]) {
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
  const bool use_pt_replay = use_pt_hardware_shadows();
  Vector<int> materials;
  if (use_pt_replay) {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    for (const int index : entries.index_range()) {
      if (entries[index].material && entries[index].batch) {
        materials.append(index);
      }
    }
  }
  else {
    const Span<HardwareRaytraceSceneEntry> entries = hardware_rt_scene_entries_cache_;
    for (const int index : entries.index_range()) {
      if (entries[index].shadow_tint_material && entries[index].batch) {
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
    for (int k = 0; k < 6; k++) {
      const int candidate = (material_shadow_async_cursor_ + k) % 6;
      if (!material_shadow_async_in_flight_[candidate]) {
        async_slot = candidate;
        material_shadow_async_cursor_ = (candidate + 1) % 6;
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
      material_shadow_async_count_[async_slot].async_flush_to_host();
      material_shadow_async_in_flight_[async_slot] = true;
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
  if (use_pt_replay) {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    shadow_tint_entries_.resize(entries.size());
    for (const int index : materials.index_range()) {
      const int entry = materials[index];
      shadow_tint_entries_[entry] = uint2(index, entries[entry].resource_handle.index());
    }
  }
  else {
    const Span<HardwareRaytraceSceneEntry> entries = hardware_rt_scene_entries_cache_;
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
                             nullptr,
                             use_pt_replay);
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
  const bool use_pt_replay = use_pt_hardware_shadows();
  Vector<int> materials;
  if (use_pt_replay) {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    for (const int index : entries.index_range()) {
      if (entries[index].material && entries[index].batch) {
        materials.append(index);
      }
    }
  }
  else {
    const Span<HardwareRaytraceSceneEntry> entries = hardware_rt_scene_entries_cache_;
    for (const int index : entries.index_range()) {
      if (entries[index].casts_shadow && entries[index].shadow_tint_material && entries[index].batch)
      {
        materials.append(index);
      }
    }
  }
  if (materials.is_empty()) {
    inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
    return;
  }

  inst_.uniform_data.push_update();
  if (use_pt_replay) {
    const Span<PathTracingModule::ShadowReplayEntry> entries =
        inst_.path_tracing.shadow_replay_entries();
    shadow_tint_entries_.resize(entries.size());
    for (const int index : materials.index_range()) {
      const int entry = materials[index];
      shadow_tint_entries_[entry] = uint2(index, entries[entry].resource_handle.index());
    }
  }
  else {
    const Span<HardwareRaytraceSceneEntry> entries = hardware_rt_scene_entries_cache_;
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
  const int2 extent = inst_.render_buffers.extent_get();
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
      material_shadow_phase_ = 0;
      return;
    }
    if (count > capacity && count <= max_hits && attempt == 0) {
      capacity = std::min(max_hits, std::bit_ceil(count));
      continue;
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
                         nullptr,
                         use_pt_replay);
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

bool RayTraceModule::prepare_forward_shadows(View &view, gpu::Texture *depth, int2 extent, int4 tile)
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
  forward_receivers_fb_.ensure(extent);
  forward_receivers_fb_.bind();
  GPU_scissor(UNPACK4(tile));
  GPU_scissor_test(true);
  hardware_forward_shadow_options_.x = 2;
  forward_header_dummy_.ensure_2d_array(gpu::TextureFormat::UINT_32, int2(1), 1);
  const int64_t previous_records = (forward_receiver_words_.capacity() - pixels) / 9;
  uint capacity = uint(std::clamp(previous_records, pixels, max_records)), count;
  do {
    forward_receiver_words_.ensure_capacity(pixels + int64_t(capacity) * 9);
    forward_receiver_words_.clear_to_zero();
    forward_receiver_header_[0] = 0;
    forward_receiver_header_[1] = uint(tile.z);
    forward_receiver_header_[2] = uint(pixels);
    forward_receiver_header_[3] = capacity;
    forward_receiver_header_[4] = tile.x;
    forward_receiver_header_[5] = tile.y;
    forward_receiver_header_.push_update();
    inst_.manager->submit(forward_receivers_ps_, view);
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

static Vector<GPUHardwareRaytraceSceneEntry> build_hardware_rt_scene_entries(
    Span<HardwareRaytraceSceneEntry> scene_entries)
{
  Vector<GPUHardwareRaytraceSceneEntry> rt_scene_entries;
  rt_scene_entries.reserve(scene_entries.size());

  uint32_t user_id = 0;
  for (const HardwareRaytraceSceneEntry &entry : scene_entries) {
    if (entry.batch == nullptr) {
      continue;
    }

    GPUHardwareRaytraceSceneEntry rt_entry;
    rt_entry.batch = entry.batch;
    rt_entry.object_to_world = entry.object_to_world;
    rt_entry.instance_count = std::max(1u, entry.instance_count);
    rt_entry.user_id = user_id++;
    rt_entry.shadow_caster_id = entry.resource_handle.index();
    rt_entry.raycast_batch_id = entry.raycast_batch_id;
    rt_entry.shadow_blocker_set = entry.shadow_blocker_set;
    rt_entry.casts_shadow = entry.casts_shadow;
    rt_entry.visible_raycast = entry.visible_raycast;
    rt_entry.raycast_only_alpha = entry.raycast_only_alpha;
    rt_entry.needs_surface_normals = entry.needs_surface_normals;
    rt_entry.shared_blas = entry.shared_blas;
    rt_entry.shared_mesh = entry.shared_mesh;
    rt_entry.shadow_alpha = entry.shadow_alpha;
    rt_entry.shadow_material = entry.shadow_material;
    rt_entry.shadow_terminator_geometry_offset = entry.shadow_terminator_geometry_offset;
    rt_entry.material_slot = entry.material_slot;
    rt_entry.is_sculpt = entry.is_sculpt;
    rt_scene_entries.append(rt_entry);
  }

  return rt_scene_entries;
}

static Vector<HardwareRaytraceSceneEntry> sorted_hardware_scene_entries(
    const Vector<HardwareRaytraceSceneEntry> &scene_entries)
{
  Vector<HardwareRaytraceSceneEntry> sorted_entries = scene_entries;
  std::sort(sorted_entries.begin(),
            sorted_entries.end(),
            [](const HardwareRaytraceSceneEntry &a, const HardwareRaytraceSceneEntry &b) {
              if (a.object_key.hash() != b.object_key.hash()) {
                return a.object_key.hash() < b.object_key.hash();
              }
              if (a.material_slot != b.material_slot) {
                return a.material_slot < b.material_slot;
              }
              if (bool(a.shell_batch) != bool(b.shell_batch)) {
                return !a.shell_batch;
              }
              if (a.is_sculpt != b.is_sculpt) {
                return int(a.is_sculpt) < int(b.is_sculpt);
              }
              return uintptr_t(a.batch) < uintptr_t(b.batch);
            });
  return sorted_entries;
}

static GPUHardwareRaytraceScene *build_hardware_rt_scene(
    Span<HardwareRaytraceSceneEntry> scene_entries,
    GPUHardwareRaytraceSceneStats *r_stats)
{
  if (r_stats != nullptr) {
    *r_stats = {};
  }
  Vector<GPUHardwareRaytraceSceneEntry> rt_scene_entries = build_hardware_rt_scene_entries(
      scene_entries);
  return GPU_hardware_raytrace_scene_build(rt_scene_entries.as_span(), r_stats);
}

static const char *hardware_scene_entries_geometry_mismatch_reason(
    const Vector<HardwareRaytraceSceneEntry> &entries,
    const Vector<HardwareRaytraceSceneEntry> &cached_entries,
    int *r_index = nullptr)
{
  if (entries.size() != cached_entries.size()) {
    if (r_index != nullptr) {
      *r_index = -1;
    }
    return "count";
  }
  for (const int i : entries.index_range()) {
    const HardwareRaytraceSceneEntry &entry = entries[i];
    const HardwareRaytraceSceneEntry &cached = cached_entries[i];
    if (!(entry.object_key == cached.object_key)) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "object_key";
    }
    if (entry.material_slot != cached.material_slot) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "material_slot";
    }
    if (entry.is_sculpt != cached.is_sculpt) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "is_sculpt";
    }
    if (entry.needs_surface_normals != cached.needs_surface_normals) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "needs_surface_normals";
    }
    if ((entry.shared_blas != nullptr) != (cached.shared_blas != nullptr)) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "shared_blas";
    }
    if ((entry.shadow_alpha.image != nullptr) != (cached.shadow_alpha.image != nullptr) ||
        strcmp(entry.shadow_alpha.uv_attribute, cached.shadow_alpha.uv_attribute) != 0)
    {
      return "shadow UV layout";
    }
    /* Entries with a geometry recalc are rebuilt selectively from their fresh batch; a changed
     * batch pointer or resource range is expected there and must not force a full scene
     * rebuild. */
    const bool geometry_recalc = (entry.recalc & ID_RECALC_GEOMETRY) != 0 ||
                                 (entry.shared_blas != nullptr &&
                                  (entry.shared_blas_handle != cached.shared_blas_handle ||
                                   entry.shared_blas_update_sync != cached.shared_blas_update_sync));
    if (geometry_recalc) {
      continue;
    }
    if (entry.batch != cached.batch) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "batch";
    }
    if (entry.resource_handle.id_range() != cached.resource_handle.id_range()) {
      if (r_index != nullptr) {
        *r_index = i;
      }
      return "resource_range";
    }
  }
  return nullptr;
}

static bool hardware_scene_entries_transform_changed(
    const Vector<HardwareRaytraceSceneEntry> &entries,
    const Vector<HardwareRaytraceSceneEntry> &cached_entries)
{
  if (entries.size() != cached_entries.size()) {
    return false;
  }
  for (const int i : entries.index_range()) {
    const HardwareRaytraceSceneEntry &entry = entries[i];
    const HardwareRaytraceSceneEntry &cached = cached_entries[i];
    if (entry.object_to_world != cached.object_to_world) {
      return true;
    }
  }
  return false;
}

static bool hardware_scene_entries_instance_metadata_changed(
    const Vector<HardwareRaytraceSceneEntry> &entries,
    const Vector<HardwareRaytraceSceneEntry> &cached_entries)
{
  if (entries.size() != cached_entries.size()) {
    return false;
  }
  for (const int i : entries.index_range()) {
    const HardwareRaytraceSceneEntry &entry = entries[i];
    const HardwareRaytraceSceneEntry &cached = cached_entries[i];
    if (entry.instance_count != cached.instance_count || entry.casts_shadow != cached.casts_shadow ||
        entry.visible_raycast != cached.visible_raycast)
    {
      return true;
    }
  }
  return false;
}

static bool hardware_scene_entries_material_proxy_changed(
    const Vector<HardwareRaytraceSceneEntry> &entries,
    const Vector<HardwareRaytraceSceneEntry> &cached_entries)
{
  if (entries.size() != cached_entries.size()) {
    return false;
  }
  for (const int i : entries.index_range()) {
    const HardwareRaytraceSceneEntry &entry = entries[i];
    const HardwareRaytraceSceneEntry &cached = cached_entries[i];
    if (entry.shadow_material != cached.shadow_material ||
        entry.shadow_terminator_geometry_offset != cached.shadow_terminator_geometry_offset ||
        entry.resource_handle.index() != cached.resource_handle.index() ||
        entry.raycast_batch_id != cached.raycast_batch_id ||
        entry.shadow_blocker_set != cached.shadow_blocker_set ||
        entry.shadow_alpha != cached.shadow_alpha || entry.raycast_only_alpha != cached.raycast_only_alpha ||
        entry.material_runtime_hash != cached.material_runtime_hash)
    {
      return true;
    }
  }
  return false;
}

/* Indices are in the GPU entry space: `build_hardware_rt_scene_entries` skips null-batch
 * entries, so count only batched entries while walking the host list. */
static Vector<int> hardware_scene_entries_blas_rebuild_indices(
    const Vector<HardwareRaytraceSceneEntry> &entries)
{
  Vector<int> indices;
  int gpu_index = 0;
  for (const int i : entries.index_range()) {
    if (entries[i].batch == nullptr) {
      continue;
    }
    if ((entries[i].recalc & ID_RECALC_GEOMETRY) != 0 && entries[i].shared_blas == nullptr) {
      indices.append(gpu_index);
    }
    gpu_index++;
  }
  return indices;
}

static Vector<int> hardware_scene_entries_shared_blas_update_indices(
    const Vector<HardwareRaytraceSceneEntry> &entries,
    const Vector<HardwareRaytraceSceneEntry> &cached_entries)
{
  Vector<int> indices;
  if (entries.size() != cached_entries.size()) {
    return indices;
  }
  int gpu_index = 0;
  for (const int i : entries.index_range()) {
    if (entries[i].batch == nullptr) {
      continue;
    }
    if (entries[i].shared_blas != nullptr &&
        (entries[i].shared_blas_handle != cached_entries[i].shared_blas_handle ||
         entries[i].shared_blas_update_sync != cached_entries[i].shared_blas_update_sync))
    {
      indices.append(gpu_index);
    }
    gpu_index++;
  }
  return indices;
}

static void cache_hardware_rt_scene_entries(Vector<HardwareRaytraceSceneEntry> &dst,
                                            const Vector<HardwareRaytraceSceneEntry> &src)
{
  dst = src;
  for (HardwareRaytraceSceneEntry &entry : dst) {
    /* Never retain transient evaluated Mesh* pointers across frames. */
    entry.shared_mesh = nullptr;
  }
}

void RayTraceModule::free_hardware_rt_scene_cache()
{
  GPU_hardware_raytrace_scene_free(hardware_rt_scene_cache_);
  hardware_rt_scene_cache_ = nullptr;
  hardware_raycast_attributes_ = nullptr;
  hardware_raycast_attributes_ready_ = 0;
  hardware_raycast_attribute_generation_ = 0;
  hardware_rt_scene_stats_cache_ = {};
  hardware_rt_scene_entries_cache_.clear();
  material_shadow_zero_confirmed_.clear();
  material_shadow_tint_count_ = 0;
  hardware_rt_scene_update_count_ = 0;
  hardware_rt_scene_update_count_valid_ = false;
  hardware_rt_scene_signature_ = 0;
  hardware_rt_scene_signature_valid_ = false;
  invalidate_sorted_hardware_scene_entries_cache();
}

void RayTraceModule::invalidate_sorted_hardware_scene_entries_cache()
{
  hardware_sorted_scene_entries_cache_.clear();
  hardware_sorted_scene_entries_update_count_ = 0;
  hardware_sorted_scene_entries_update_count_valid_ = false;
}


const Vector<HardwareRaytraceSceneEntry> &RayTraceModule::current_sorted_hardware_scene_entries(
    const uint64_t depsgraph_update_count)
{
  if (!hardware_sorted_scene_entries_update_count_valid_ ||
      hardware_sorted_scene_entries_update_count_ != depsgraph_update_count)
  {
    hardware_sorted_scene_entries_cache_ = sorted_hardware_scene_entries(
        inst_.sync.hardware_raytrace_scene_entries());
    hardware_sorted_scene_entries_update_count_ = depsgraph_update_count;
    hardware_sorted_scene_entries_update_count_valid_ = true;
  }
  return hardware_sorted_scene_entries_cache_;
}

GPUHardwareRaytraceScene *RayTraceModule::acquire_hardware_rt_scene(
    GPUHardwareRaytraceSceneStats *r_stats)
{
  if (r_stats != nullptr) {
    *r_stats = {};
  }
  const bool perf_logging_enabled = hardware_perf_logging_enabled();
  const double perf_start_time = perf_logging_enabled ? BLI_time_now_seconds() : 0.0;
  const uint64_t current_scene_signature = inst_.sync.hardware_raytrace_scene_signature();

  if (!use_hardware_scene()) {
    free_hardware_rt_scene_cache();
    return nullptr;
  }
  const uint64_t depsgraph_update_count = inst_.sync.hardware_raytrace_sync_generation();
  hardware_scene_entry_count_ = int(inst_.sync.hardware_raytrace_scene_entries().size());
  hardware_scene_instance_count_ = hardware_scene_entry_count_;
  if (hardware_rt_scene_cache_ != nullptr && hardware_rt_scene_update_count_valid_ &&
      hardware_rt_scene_update_count_ == depsgraph_update_count &&
      hardware_rt_scene_signature_valid_ &&
      hardware_rt_scene_signature_ == current_scene_signature)
  {
    if (std::getenv("BLENDER_EEVEE_HWRT_CACHE_LOG") != nullptr) {
      std::fprintf(stderr,
                   "EEVEE HWRT scene cache hit update=%llu entries=%d instances=%d\n",
                   (unsigned long long)depsgraph_update_count,
                   hardware_scene_entry_count_,
                   hardware_scene_instance_count_);
    }
    if (perf_logging_enabled) {
      const double elapsed_ms = (BLI_time_now_seconds() - perf_start_time) * 1000.0;
      std::fprintf(stderr,
                   "EEVEE HWRT perf scene_cache=hit entries=%d instances=%d elapsed_ms=%.2f\n",
                   hardware_scene_entry_count_,
                   hardware_scene_instance_count_,
                   elapsed_ms);
    }
    if (r_stats != nullptr) {
      *r_stats = hardware_rt_scene_stats_cache_;
    }
    return hardware_rt_scene_cache_;
  }

  const Vector<HardwareRaytraceSceneEntry> sorted_scene_entries =
      current_sorted_hardware_scene_entries(depsgraph_update_count);
  int geometry_mismatch_index = -1;
  const char *geometry_mismatch_reason = hardware_scene_entries_geometry_mismatch_reason(
      sorted_scene_entries, hardware_rt_scene_entries_cache_, &geometry_mismatch_index);
  const bool geometry_matches_cache = geometry_mismatch_reason == nullptr;
  const Vector<int> blas_rebuild_indices = geometry_matches_cache ?
                                               hardware_scene_entries_blas_rebuild_indices(
                                                   sorted_scene_entries) :
                                               Vector<int>();
  const Vector<int> shared_blas_update_indices =
      geometry_matches_cache ?
          hardware_scene_entries_shared_blas_update_indices(sorted_scene_entries,
                                                            hardware_rt_scene_entries_cache_) :
          Vector<int>();
  const bool blas_rebuild_requested = !blas_rebuild_indices.is_empty();
  const bool shared_blas_update_requested = !shared_blas_update_indices.is_empty();
  const bool transform_changed = geometry_matches_cache &&
                                 hardware_scene_entries_transform_changed(
                                     sorted_scene_entries, hardware_rt_scene_entries_cache_);
  const bool instance_metadata_changed = geometry_matches_cache &&
                                         hardware_scene_entries_instance_metadata_changed(
                                          sorted_scene_entries,
                                          hardware_rt_scene_entries_cache_);
  const bool animation_changed = transform_changed || instance_metadata_changed;
  const bool material_changed = geometry_matches_cache &&
                                hardware_scene_entries_material_proxy_changed(
                                    sorted_scene_entries, hardware_rt_scene_entries_cache_);
  const bool needs_full_rebuild = !geometry_matches_cache;
  const bool cache_logging_enabled = std::getenv("BLENDER_EEVEE_HWRT_CACHE_LOG") != nullptr;

  if (hardware_rt_scene_cache_ != nullptr && !needs_full_rebuild) {
    if (!animation_changed && !material_changed && !blas_rebuild_requested &&
        !shared_blas_update_requested)
    {
      cache_hardware_rt_scene_entries(hardware_rt_scene_entries_cache_, sorted_scene_entries);
      hardware_rt_scene_update_count_ = depsgraph_update_count;
      hardware_rt_scene_update_count_valid_ = true;
      hardware_rt_scene_signature_ = current_scene_signature;
      hardware_rt_scene_signature_valid_ = true;
      if (cache_logging_enabled) {
        std::fprintf(stderr,
                     "EEVEE HWRT scene cache reuse update=%llu entries=%d instances=%d reason=depsgraph_only\n",
                     (unsigned long long)depsgraph_update_count,
                     hardware_scene_entry_count_,
                     hardware_scene_instance_count_);
      }
      if (perf_logging_enabled) {
        const double elapsed_ms = (BLI_time_now_seconds() - perf_start_time) * 1000.0;
        std::fprintf(stderr,
                     "EEVEE HWRT perf scene_cache=reuse entries=%d instances=%d elapsed_ms=%.2f\n",
                     hardware_scene_entry_count_,
                     hardware_scene_instance_count_,
                     elapsed_ms);
      }
      if (r_stats != nullptr) {
        *r_stats = hardware_rt_scene_stats_cache_;
      }
      return hardware_rt_scene_cache_;
    }
    Vector<GPUHardwareRaytraceSceneEntry> rt_scene_entries = build_hardware_rt_scene_entries(
        sorted_scene_entries);
    GPUHardwareRaytraceSceneUpdateParams update_params;
    /* The backend checks what actually changed before updating geometry-dependent resources. */
    update_params.update_tlas = animation_changed || shared_blas_update_requested;
    update_params.update_material_data = material_changed;
    update_params.update_world_geometry_data = transform_changed;
    update_params.rebuild_blas_indices = blas_rebuild_indices;
    update_params.update_shared_blas_indices = shared_blas_update_indices;
    if (GPU_hardware_raytrace_scene_update(
            hardware_rt_scene_cache_,
            rt_scene_entries.as_span(),
            update_params,
            &hardware_rt_scene_stats_cache_))
    {
      cache_hardware_rt_scene_entries(hardware_rt_scene_entries_cache_, sorted_scene_entries);
      hardware_rt_scene_update_count_ = depsgraph_update_count;
      hardware_rt_scene_update_count_valid_ = true;
      hardware_rt_scene_signature_ = current_scene_signature;
      hardware_rt_scene_signature_valid_ = true;
      if (cache_logging_enabled) {
        std::fprintf(stderr,
                     "EEVEE HWRT scene cache update update=%llu entries=%d instances=%d tlas=%d material=%d world_geom=%d\n",
                     (unsigned long long)depsgraph_update_count,
                     hardware_scene_entry_count_,
                     hardware_scene_instance_count_,
                     update_params.update_tlas ? 1 : 0,
                     update_params.update_material_data ? 1 : 0,
                     update_params.update_world_geometry_data ? 1 : 0);
      }
      if (perf_logging_enabled) {
        const double elapsed_ms = (BLI_time_now_seconds() - perf_start_time) * 1000.0;
        std::fprintf(stderr,
                     "EEVEE HWRT perf scene_cache=update entries=%d instances=%d tlas=%d material=%d world_geom=%d elapsed_ms=%.2f\n",
                     hardware_scene_entry_count_,
                     hardware_scene_instance_count_,
                     update_params.update_tlas ? 1 : 0,
                     update_params.update_material_data ? 1 : 0,
                     update_params.update_world_geometry_data ? 1 : 0,
                     elapsed_ms);
      }
      if (r_stats != nullptr) {
        *r_stats = hardware_rt_scene_stats_cache_;
      }
      return hardware_rt_scene_cache_;
    }
  }

  free_hardware_rt_scene_cache();
  hardware_rt_scene_cache_ = build_hardware_rt_scene(
      sorted_scene_entries, &hardware_rt_scene_stats_cache_);
  cache_hardware_rt_scene_entries(hardware_rt_scene_entries_cache_, sorted_scene_entries);
  hardware_rt_scene_update_count_ = depsgraph_update_count;
  hardware_rt_scene_update_count_valid_ = true;
  hardware_rt_scene_signature_ = current_scene_signature;
  hardware_rt_scene_signature_valid_ = true;
  if (cache_logging_enabled) {
    std::fprintf(stderr,
                 "EEVEE HWRT scene cache miss update=%llu entries=%d instances=%d built=%d reason=%s reason_index=%d geometry_match=%d blas_rebuild=%d animation=%d shading=%d\n",
                 (unsigned long long)depsgraph_update_count,
                 hardware_scene_entry_count_,
                 hardware_scene_instance_count_,
                 hardware_rt_scene_stats_cache_.built_scene ? 1 : 0,
                 geometry_mismatch_reason != nullptr ?
                     geometry_mismatch_reason :
                     (blas_rebuild_requested ? "geometry_recalc" : "cold_start"),
                 geometry_mismatch_index,
                 geometry_matches_cache ? 1 : 0,
                 blas_rebuild_requested ? 1 : 0,
                 animation_changed ? 1 : 0,
                 material_changed ? 1 : 0);
  }
  if (perf_logging_enabled) {
    const double elapsed_ms = (BLI_time_now_seconds() - perf_start_time) * 1000.0;
    std::fprintf(stderr,
                 "EEVEE HWRT perf scene_cache=miss entries=%d instances=%d built=%d elapsed_ms=%.2f\n",
                 hardware_scene_entry_count_,
                 hardware_scene_instance_count_,
                 hardware_rt_scene_stats_cache_.built_scene ? 1 : 0,
                 elapsed_ms);
  }
  if (r_stats != nullptr) {
    *r_stats = hardware_rt_scene_stats_cache_;
  }
  return hardware_rt_scene_cache_;
}
void RayTraceModule::poll_async_shadow_tint_overflows()
{
  uint overflow_data[16] = {};
  for (int s = 0; s < 6; s++) {
    if (!shadow_tint_overflow_in_flight_[s]) {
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
    gpu::StorageBuf **overflow_buf,
    bool use_pt_replay)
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
      gpu::Batch *batch = nullptr;
      GPUMaterial *tint_material = nullptr;
      ResourceHandle resource_handle = {};
      if (use_pt_replay) {
        const PathTracingModule::ShadowReplayEntry &re =
            inst_.path_tracing.shadow_replay_entries()[entries[i]];
        batch = re.batch;
        tint_material = re.material;
        resource_handle = re.resource_handle;
      }
      else {
        const HardwareRaytraceSceneEntry &entry = hardware_rt_scene_entries_cache_[entries[i]];
        batch = entry.batch;
        tint_material = entry.shadow_tint_material;
        resource_handle = entry.resource_handle;
      }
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
                                             PassMain *pt_receivers)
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

  if (use_pt_primary_hardware_shadows()) {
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
    int hits_per_ray = 0;
    bool replay_capacity_proven = true;
    for (const int i : replay_entries.index_range()) {
      const PathTracingModule::ShadowReplayEntry &re = replay_entries[i];
      if (!re.material || !re.batch) {
        continue;
      }
      tint_entries.append(i);
      const int triangles = re.triangles > 0 ? re.triangles : 8;
      replay_capacity_proven &= re.batch->elem && triangles <= 8 - hits_per_ray;
      hits_per_ray = std::min(8, hits_per_ray + std::min(triangles, 8));
    }
    bool success = true;
    int tint_tiles = 0, tint_readbacks = 0, tint_overflows = 0;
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
          write_overlap);
    }
    else {
      shadow_tint_entries_.resize(replay_entries.size());
      for (const int i : tint_entries.index_range()) {
        const int entry_index = tint_entries[i];
        shadow_tint_entries_[entry_index] = uint2(i, replay_entries[entry_index].resource_handle.index());
      }
      shadow_tint_entries_.push_update();

      const size_t tint_record_bytes = sizeof(HardwareShadowTintHit) + sizeof(uint);
      const int tint_packed_hits = replay_capacity_proven ? hits_per_ray : 2;
      const size_t tint_budget = std::min<size_t>(128u * 1024u * 1024u, GPU_max_storage_buffer_size());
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
        int hit_capacity = std::min(ray_capacity * hits_per_ray, int(hit_budget / tint_record_bytes));
        shadow_tint_hits_.ensure_capacity(hit_capacity);
        shadow_tint_rays_.ensure_capacity(ray_capacity);
        Vector<int4> tiles;
        for (int y = 0; y < receiver_rect.w; y += tile_height) {
          for (int x = 0; x < receiver_rect.z; x += tile_width) {
            tiles.append(int4(receiver_rect.x + x,
                              receiver_rect.y + y,
                              std::min(tile_width, receiver_rect.z - x),
                              std::min(tile_height, receiver_rect.w - y)));
          }
        }
        while (!tiles.is_empty() && success) {
          const int4 tile = tiles.pop_last();
          GPUHardwareRaytraceShadowTintCapture capture;
          capture.hits = shadow_tint_hits_;
          capture.rays = shadow_tint_rays_;
          capture.count = shadow_tint_count_;
          capture.samples = samples;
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
              li,
              receiver_rect,
              influence_radius);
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
            else if (hit_count <= tint_budget / tint_record_bytes) {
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
                               light.hwrt_shadow_layer,
                               saturation,
                               -1,
                               false,
                               write_overlap ? overlap.gpu_texture() : nullptr,
                               false,
                               nullptr,
                               true);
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
                   "submit_ms=%.3f receiver=%s tint_tiles=%d tint_readbacks=%d tint_overflows=%d\n",
                   layers,
                   sample_count,
                   int(success),
                   (BLI_time_now_seconds() - start) * 1000.0,
                   hit ? "forward" : from_prepass ? "prepass" : "gbuffer",
                   tint_tiles,
                   tint_readbacks,
                   tint_overflows);
    }
    return;
  }

  std::optional<ScopedTelemetrySample> shadow_sample;
  if (batch_deferred_tiles) {
    shadow_sample.emplace(inst_.telemetry, TelemetryStageId::MainDeferredHardwareShadows);
  }
  GPUHardwareRaytraceSceneStats stats;
  GPUHardwareRaytraceScene *scene = acquire_hardware_rt_scene(&stats);
  if (!scene || !stats.built_scene) {
    reset_overlap();
    report_hardware_shadow_error("could not build the hardware shadow scene");
    return;
  }

  if (!hit && !request_overlap) {
    reset_overlap();
  }
  if (hit) {
    hit->shadow_visibility.acquire_2d_array(extent, layers, gpu::TextureFormat::SFLOAT_16_16_16_16, usage);
  }
  else {
    hardware_shadow_visibility_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, layers, usage);
  }
  Texture &visibility = hit ? static_cast<Texture &>(hit->shadow_visibility) : hardware_shadow_visibility_tx_;
  if (!visibility.is_valid()) {
    if (request_overlap) {
      reset_overlap();
    }
    report_hardware_shadow_error("insufficient memory for the shadow visibility buffer");
    hardware_shadow_visibility_tx_.ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1,
        GPU_TEXTURE_USAGE_SHADER_READ, unoccluded);
    return;
  }
  visibility.clear(float4(1.0f));
  bool write_overlap = false;
  if (request_overlap) {
    overlap.ensure_2d_array(
        gpu::TextureFormat::UNORM_8, extent, layers, usage);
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
  GPU_flush();

  const SceneEEVEE &options = inst_.scene->eevee;
  /* PT stores actual ray transmission. The artistic HWRT multipliers belong to its own mode. */
  const float saturation = inst_.path_tracing.enabled() ?
                               1.0f : options.hardware_raytracing_shadow_color_intensity;
  const float transparency = inst_.path_tracing.enabled() ?
                                 1.0f : options.hardware_raytracing_shadow_transparency;
  const int sample_count = clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
  const bool log_perf = hardware_perf_logging_enabled();
  const double start = log_perf ? BLI_time_now_seconds() : 0.0;
  /* The ray-cast prepass can retain another surface's normal at the same pixel. */
  gpu::Texture *prepass_normal = from_prepass && !inst_.pipelines.has_raycast ?
                                     inst_.render_buffers.prepass_normal_tx.gpu_texture() : nullptr;
  Vector<int> tint_entries;
  int hits_per_ray = 0;
  bool replay_capacity_proven = true;
  {
    const Span<HardwareRaytraceSceneEntry> entries = hardware_rt_scene_entries_cache_;
    for (const int i : entries.index_range()) {
      const HardwareRaytraceSceneEntry &entry = entries[i];
      if (entry.shadow_tint_material == nullptr || entry.batch == nullptr) {
        continue;
      }
      tint_entries.append(i);
      const int triangles = entry.batch->elem ? int(entry.batch->elem->index_len_get() / 3u) : 8;
      /* The ordered intersection walk visits each triangle at most once per ray.
       * When all contributing primitives fit, no overflow readback is necessary. */
      replay_capacity_proven &= entry.batch->elem && triangles <= 8 - hits_per_ray;
      hits_per_ray = std::min(8, hits_per_ray + std::min(triangles, 8));
    }
    if (hits_per_ray > 0) {
      shadow_tint_entries_.resize(entries.size());
      for (const int i : tint_entries.index_range()) {
        int entry_index = tint_entries[i];
        shadow_tint_entries_[entry_index] = uint2(i, entries[entry_index].resource_handle.index());
      }
      shadow_tint_entries_.push_update();
    }
  }

  const bool use_indirect_tint = !std::getenv("BLENDER_EEVEE_HWRT_SYNC_TINT");
  int4 capture_rect(int2(0), extent);
  const bool measure_receivers = pt_receivers && hits_per_ray > 0 &&
                                 !material_shadow_shaders_.is_empty();
  const bool use_gpu_bounds = measure_receivers && use_indirect_tint &&
                              shadow_tint_force_sync_frames_ == 0 &&
                              !std::getenv("BLENDER_EEVEE_HWRT_SYNC_BOUNDS");
  const size_t tint_record_bytes = sizeof(HardwareShadowTintHit) + sizeof(uint);
  const int tint_packed_hits = replay_capacity_proven ? hits_per_ray : 2;
  const size_t tint_budget = std::min<size_t>(128u * 1024u * 1024u, GPU_max_storage_buffer_size());
  int gpu_bounds_max_samples = 1;
  int gpu_bounds_ray_capacity = 1;
  if (use_gpu_bounds) {
    for (const int i : IndexRange(lights_len)) {
      const LightData &light = inst_.lights.sync_light(i);
      if (light.hwrt_shadow_layer < 0) {
        continue;
      }
      const float radius = is_area_light(light.type) ?
                               math::reduce_max(light.area.hwrt_shadow_half_size) :
                               light.hwrt_shadow_size;
      const int samples = radius > 1.0e-6f ? sample_count : 1;
      gpu_bounds_max_samples = std::max(gpu_bounds_max_samples, samples);
    }
    const size_t bpp = gpu_bounds_max_samples *
                       (sizeof(HardwareShadowTintRay) + tint_packed_hits * tint_record_bytes);
    const int max_pixels = int(std::max<size_t>(tint_budget / bpp, 1));
    gpu_bounds_ray_capacity = max_pixels * gpu_bounds_max_samples;
  }
  shadow_tint_bounds_buf_.push_update();
  shadow_tint_bounds_overflow_.push_update();
  if (measure_receivers) {
    /* The tinted shadow kernels already accept sub-rectangles. Rasterize the same GBuffer
     * draws without shading to bound their receivers, including displaced outline shells.
     * Only the four counter words are needed until material hit collection starts. */
    material_shadow_count_[0] = extent.x;
    material_shadow_count_[1] = extent.y;
    material_shadow_count_[2] = 0;
    material_shadow_count_[3] = 0;
    material_shadow_count_.push_update();
    material_shadow_phase_ = MATERIAL_SHADOW_PHASE_RECEIVER_BOUNDS;
    const draw::StorageOnlyDraw selection{material_shadow_shaders_, false};
    inst_.manager->submit(*pt_receivers, view, &selection);
    material_shadow_phase_ = 0;
    if (use_gpu_bounds) {
      shadow_tint_bounds_ps_.init();
      shadow_tint_bounds_ps_.shader_set(inst_.shaders.static_shader_get(RAY_SHADOW_TINT_BOUNDS));
      shadow_tint_bounds_ps_.push_constant("shadow_tint_full_extent", extent);
      shadow_tint_bounds_ps_.push_constant("shadow_tint_max_samples", gpu_bounds_max_samples);
      shadow_tint_bounds_ps_.push_constant("shadow_tint_ray_capacity", gpu_bounds_ray_capacity);
      shadow_tint_bounds_ps_.bind_ssbo("material_shadow_count", &material_shadow_count_);
      shadow_tint_bounds_ps_.bind_ssbo("shadow_tint_bounds_buf", &shadow_tint_bounds_buf_);
      shadow_tint_bounds_ps_.bind_ssbo("shadow_tint_trace_dispatch", &shadow_tint_trace_dispatch_);
      shadow_tint_bounds_ps_.bind_ssbo("shadow_tint_bounds_overflow",
                                       &shadow_tint_bounds_overflow_);
      shadow_tint_bounds_ps_.dispatch(int3(1));
      shadow_tint_bounds_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
      inst_.manager->submit(shadow_tint_bounds_ps_);
      GPU_flush();
    }
    else {
      GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
      material_shadow_count_.read();
      /* Include adjacent helper lanes for derivatives in material shaders. */
      const int2 begin = math::max(int2(material_shadow_count_[0], material_shadow_count_[1]) - 1,
                                   int2(0));
      const int2 end = math::min(int2(material_shadow_count_[2], material_shadow_count_[3]) + 2,
                                 extent);
      capture_rect = int4(begin, math::max(end - begin, int2(0)));
    }
  }
  int4 receiver_rect;
  float influence_radius = 0.0f;
  Vector<GPUHardwareRaytraceLocalShadowLight, 32> local_lights;
  auto trace_locals = [&](const GPUHardwareRaytraceShadowTintCapture &tint) {
    GPUHardwareRaytraceLocalShadowParams p;
    p.lights = local_lights;
    p.use_receiver_surface_depth = !hit && inst_.pipelines.has_hardware_receiver_depth;
    p.shadow_overlap_tx = write_overlap ? overlap.gpu_texture() : nullptr;
    p.receiver_id_tx = hit ? hit->identity.gpu_texture() :
                             inst_.render_buffers.hwrt_receiver_id_tx.gpu_texture();
    p.classify_shadow = hit || inst_.pipelines.hardware_shadow_classifies_receivers();
    p.world_position_receiver = hit != nullptr;
    p.depth_tx = hit ? hit->world_position.gpu_texture() : depth_tx;
    p.gbuf_header_tx = hit ? forward_header_dummy_.gpu_texture() :
                             inst_.gbuffer.header_tx.gpu_texture();
    p.gbuf_normal_tx = hit ? forward_visibility_dummy_.gpu_texture() :
                             inst_.gbuffer.normal_tx.gpu_texture();
    p.prepass_normal_tx = hit ? hit->normal.gpu_texture() : prepass_normal;
    p.use_prepass_receiver = from_prepass;
    p.shadow_visibility_tx = visibility;
    p.viewinv = view.viewinv();
    p.wininv = view.wininv();
    p.full_resolution = extent;
    p.sample_count = sample_count;
    p.color_intensity = saturation;
    p.shadow_transparency = transparency;
    p.sample_index = uint(inst_.sampling.sample_index());
    p.tint = tint;
    const bool success = GPU_hardware_raytrace_scene_trace_local_shadow(scene, p);
    local_lights.clear();
    return success;
  };
  auto trace_light = [&](int index, const GPUHardwareRaytraceShadowTintCapture &tint) {
    const LightData &light = inst_.lights.sync_light(index);
    if (is_sun_light(light.type)) {
      GPUHardwareRaytraceDirectionalShadowParams p;
      p.use_receiver_surface_depth = !hit && inst_.pipelines.has_hardware_receiver_depth;
      if (light.color.x < 0.0f) {
        p.world_sunlight_direction_buf = inst_.lights.culled_lights_for_shadows();
        p.world_sun_slot = inst_.lights.world_sun_direction_offset(index);
      }
      p.shadow_overlap_tx = write_overlap ? overlap.gpu_texture() : nullptr;
      p.receiver_id_tx = hit ? hit->identity.gpu_texture() : inst_.render_buffers.hwrt_receiver_id_tx.gpu_texture();
      p.shadow_link_mask = light.shadow_set_membership;
      p.classify_shadow = hit || inst_.pipelines.hardware_shadow_classifies_receivers();
      p.world_position_receiver = hit != nullptr;
      p.depth_tx = hit ? hit->world_position.gpu_texture() : depth_tx;
      p.gbuf_header_tx = hit ? forward_header_dummy_.gpu_texture() : inst_.gbuffer.header_tx.gpu_texture();
      p.gbuf_normal_tx = hit ? forward_visibility_dummy_.gpu_texture() : inst_.gbuffer.normal_tx.gpu_texture();
      p.prepass_normal_tx = hit ? hit->normal.gpu_texture() : prepass_normal;
      p.use_prepass_receiver = from_prepass;
      p.shadow_visibility_tx = visibility;
      p.viewinv = view.viewinv();
      p.wininv = view.wininv();
      p.full_resolution = extent;
      p.shadow_layer = light.hwrt_shadow_layer;
      p.light_direction = math::normalize(float3(light.sun.direction));
      p.normal_bias = std::max(5.0e-3f, light.filter_radius * 5.0e-3f);
      p.shadow_angle = light.hwrt_shadow_size;
      p.sample_count = sample_count;
      p.color_intensity = saturation;
      p.shadow_transparency = transparency;
      p.sample_index = uint(inst_.sampling.sample_index());
      p.tint = tint;
      return GPU_hardware_raytrace_scene_trace_directional_shadow(scene, p);
    }
    else {
      GPUHardwareRaytraceLocalShadowLight p;
      p.receiver_rect = receiver_rect;
      p.influence_radius = influence_radius;
      p.shadow_link_mask = light.shadow_set_membership;
      p.shadow_layer = light.hwrt_shadow_layer;
      p.light_type = uint32_t(light.type);
      p.light_position = light.position();
      p.shadow_radius = light.hwrt_shadow_size;
      p.light_x_axis = light.x_axis();
      p.light_y_axis = light.y_axis();
      p.shadow_offset = light.x_axis() * light.local.local.shadow_position.x +
                        light.y_axis() * light.local.local.shadow_position.y +
                        light.z_axis() * light.local.local.shadow_position.z;
      if (is_area_light(light.type)) {
        p.area_size_x = light.area.hwrt_shadow_half_size.x;
        p.area_size_y = light.area.hwrt_shadow_half_size.y;
      }
      local_lights.append(p);
      /* Material hit replay owns one tile's scratch storage until it has been resolved. */
      return !tint.hits || trace_locals(tint);
    }
  };
  bool success = true;
  int traced = 0;
  int tint_tiles = 0, tint_readbacks = 0, tint_overflows = 0, tint_batches = 0;
  int async_overflow_used = 0;
  struct PendingTintTile {
    int light_index = 0;
    int shadow_layer = 0;
    int samples = 1;
    int hit_capacity = 0;
    int ray_capacity = 0;
    size_t budget = 0;
    size_t record_bytes = 0;
    int4 rect = int4(0);
    int4 receiver_rect = int4(0);
    float influence_radius = 0.0f;
  };
  Vector<PendingTintTile> pending_tint_tiles;
  GPU_debug_group_begin("Hardware RT Shadows");
  const bool batched = hits_per_ray == 0 && GPU_hardware_raytrace_scene_shadow_batch_begin(scene);
  for (const int i : IndexRange(lights_len)) {
    const LightData &light = inst_.lights.sync_light(i);
    if (light.hwrt_shadow_layer < 0) {
      continue;
    }
    receiver_rect = capture_rect;
    if (receiver_rect.z == 0 || receiver_rect.w == 0) {
      continue;
    }
    influence_radius = 0.0f;
    /* Material queries can request arbitrary light visibility. Secondary and packed
     * receivers have their own world positions, independent of this camera's frustum. */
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
    traced++;
    if (hits_per_ray == 0) {
      success &= trace_light(i, {});
      continue;
    }

    const float radius = is_area_light(light.type) ?
                             math::reduce_max(light.area.hwrt_shadow_half_size) :
                             light.hwrt_shadow_size;
    const int samples = radius > 1.0e-6f ? sample_count : 1;
    const size_t record_bytes = tint_record_bytes;
    /* For a complex mesh, triangle count says little about the number of transparent
     * surfaces crossed. Size the first traversal for entry and exit, sharing the hit
     * list across all rays. This is a packing estimate, not a per-ray limit. Dense
     * tiles still use the measured overflow count and are retraced below. */
    const int packed_hits = tint_packed_hits;
    const size_t bytes_per_pixel =
        samples * (sizeof(HardwareShadowTintRay) + packed_hits * record_bytes);
    const size_t budget = tint_budget;
    const int tile_pixels = int(std::max<size_t>(budget / bytes_per_pixel, 1));
    if (use_gpu_bounds) {
      const int ray_capacity = tile_pixels * samples;
      const size_t hit_budget = budget - ray_capacity * sizeof(HardwareShadowTintRay);
      const int hit_capacity = std::min(ray_capacity * hits_per_ray,
                                        int(hit_budget / record_bytes));
      shadow_tint_hits_.ensure_capacity(hit_capacity);
      shadow_tint_rays_.ensure_capacity(ray_capacity);
      pending_tint_tiles.append({i,
                                 light.hwrt_shadow_layer,
                                 samples,
                                 hit_capacity,
                                 ray_capacity,
                                 budget,
                                 record_bytes,
                                 capture_rect,
                                 receiver_rect,
                                 influence_radius});
      continue;
    }
    const int tile_width = std::min(receiver_rect.z, tile_pixels);
    const int tile_height = std::min(receiver_rect.w, std::max(tile_pixels / tile_width, 1));
    const int ray_capacity = tile_width * tile_height * samples;
    /* Give smaller views the unused space in the tile budget for deeper layers. */
    const size_t hit_budget = budget - ray_capacity * sizeof(HardwareShadowTintRay);
    int hit_capacity = std::min(ray_capacity * hits_per_ray, int(hit_budget / record_bytes));
    shadow_tint_hits_.ensure_capacity(hit_capacity);
    shadow_tint_rays_.ensure_capacity(ray_capacity);
    for (int y = 0; y < receiver_rect.w; y += tile_height) {
      for (int x = 0; x < receiver_rect.z; x += tile_width) {
        pending_tint_tiles.append({i,
                                   light.hwrt_shadow_layer,
                                   samples,
                                   hit_capacity,
                                   ray_capacity,
                                   budget,
                                   record_bytes,
                                   int4(receiver_rect.x + x,
                                        receiver_rect.y + y,
                                        std::min(tile_width, receiver_rect.z - x),
                                        std::min(tile_height, receiver_rect.w - y)),
                                   receiver_rect,
                                   influence_radius});
      }
    }
  }
  if (!local_lights.is_empty()) {
    success &= trace_locals({});
  }
  if (batched) {
    success &= GPU_hardware_raytrace_scene_shadow_batch_end(scene);
  }
  if (hits_per_ray > 0 && !pending_tint_tiles.is_empty() && success) {
    auto split_tile = [](Vector<int4> &work, int4 tile) {
      const int axis = tile.z >= tile.w ? 0 : 1;
      int4 first = tile, second = tile;
      first[axis + 2] /= 2;
      second[axis] += first[axis + 2];
      second[axis + 2] -= first[axis + 2];
      work.append(second);
      work.append(first);
    };
    auto prepare_tile = [&](const PendingTintTile &item,
                            bool second = false,
                            bool indirect_bounds = false) {
      GPUHardwareRaytraceShadowTintCapture capture;
      capture.hits = second ? shadow_tint_batch_hits_ : shadow_tint_hits_;
      capture.rays = second ? shadow_tint_batch_rays_ : shadow_tint_rays_;
      capture.count = second ? shadow_tint_batch_count_ : shadow_tint_count_;
      capture.samples = item.samples;
      capture.offset = item.rect.xy();
      capture.extent = int2(item.rect.z, item.rect.w);
      capture.hit_capacity = item.hit_capacity;
      if (indirect_bounds) {
        capture.indirect_dispatch = shadow_tint_trace_dispatch_;
        capture.indirect_bounds = shadow_tint_bounds_buf_;
      }
      GPU_storagebuf_clear_to_zero(capture.count);
      tint_tiles++;
      return capture;
    };
    Vector<std::pair<PendingTintTile, Vector<int4>>> sync_retries;
    if (use_indirect_tint) {
      int async_slot = -1;
      const bool want_async_overflow = inst_.is_viewport() && !inst_.is_viewport_image_render &&
                                       !replay_capacity_proven &&
                                       shadow_tint_force_sync_frames_ == 0 &&
                                       pending_tint_tiles.size() <= 16 &&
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
      draw::StorageArrayBuffer<uint, 16, true> &active_overflow =
          (async_slot >= 0) ? shadow_tint_overflow_ring_[async_slot] : shadow_tint_tile_overflow_;
      int max_hit_cap = 0;
      int max_ray_cap = 0;
      size_t max_budget = 0;
      for (const PendingTintTile &item : pending_tint_tiles) {
        max_hit_cap = std::max(max_hit_cap, item.hit_capacity);
        max_ray_cap = std::max(max_ray_cap, item.ray_capacity);
        max_budget = std::max(max_budget, item.budget);
      }
      shadow_tint_hits_.ensure_capacity(max_hit_cap);
      shadow_tint_rays_.ensure_capacity(max_ray_cap);
      bool batch_pairs = batch_deferred_tiles && pending_tint_tiles.size() > 1 &&
                         !std::getenv("BLENDER_EEVEE_HWRT_UNBATCHED_TINT") &&
                         !std::getenv("BLENDER_EEVEE_HWRT_NO_BATCH");
      if (batch_pairs) {
        int total_kib, free_kib;
        GPU_mem_stats_get(&total_kib, &free_kib);
        /* Keep at least four times the per-tile budget free before allocating a second capture. */
        batch_pairs = free_kib >= int(4 * (max_budget / 1024));
        if (batch_pairs) {
          shadow_tint_batch_hits_.ensure_capacity(max_hit_cap);
          shadow_tint_batch_rays_.ensure_capacity(max_ray_cap);
        }
        else {
          shadow_tint_batch_hits_.reset();
          shadow_tint_batch_rays_.reset();
        }
      }
      if (async_slot < 0 && pending_tint_tiles.size() > shadow_tint_tile_overflow_.size()) {
        shadow_tint_tile_overflow_.resize(pending_tint_tiles.size());
      }
      else if (async_slot >= 0) {
        GPU_storagebuf_clear_to_zero(active_overflow);
      }
      /* Queue all lights' tiles before a single overflow readback (or async flush). */
      int prev_hit_capacity = -1;
      for (int index = int(pending_tint_tiles.size()) - 1; index >= 0 && success;) {
        const PendingTintTile &first_item = pending_tint_tiles[index];
        GPUHardwareRaytraceShadowTintCapture captures[2] = {
            prepare_tile(first_item, false, use_gpu_bounds)};
        const PendingTintTile *items[2] = {&first_item, nullptr};
        int count = 1;
        const bool batch = batch_pairs && index > 0;
        if (batch) {
          const PendingTintTile &second_item = pending_tint_tiles[index - 1];
          captures[1] = prepare_tile(second_item, true, use_gpu_bounds);
          items[1] = &second_item;
          count = 2;
        }
        else {
          GPU_flush();
        }
        const bool opened = batch && GPU_hardware_raytrace_scene_shadow_batch_begin(scene);
        for (int slot = 0; slot < count && success; slot++) {
          captures[slot].allow_batch = opened;
          receiver_rect = items[slot]->receiver_rect;
          influence_radius = items[slot]->influence_radius;
          success = trace_light(items[slot]->light_index, captures[slot]);
        }
        if (opened) {
          success &= GPU_hardware_raytrace_scene_shadow_batch_end(scene);
          tint_batches++;
        }
        if (!success) {
          break;
        }
        for (int slot = 0; slot < count; slot++, index--) {
          const bool reuse_passes = (prev_hit_capacity == items[slot]->hit_capacity);
          prev_hit_capacity = items[slot]->hit_capacity;
          evaluate_shadow_tint(view,
                               depth_tx,
                               visibility,
                               extent,
                               tint_entries,
                               captures[slot],
                               items[slot]->shadow_layer,
                               saturation,
                               index,
                               reuse_passes,
                               write_overlap ? overlap.gpu_texture() : nullptr,
                               use_gpu_bounds,
                               &active_overflow);
        }
      }
      if (!replay_capacity_proven && success) {
        if (async_slot >= 0) {
          active_overflow.async_flush_to_host();
          shadow_tint_overflow_in_flight_[async_slot] = true;
          async_overflow_used = 1;
        }
        else {
          GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
          shadow_tint_tile_overflow_.read();
          tint_readbacks++;
          if (shadow_tint_force_sync_frames_ > 0) {
            shadow_tint_force_sync_frames_--;
          }
          bool read_bounds_for_retry = false;
          for (int index = 0; index < pending_tint_tiles.size(); index++) {
            if (shadow_tint_tile_overflow_[index] != 0u) {
              tint_overflows++;
              PendingTintTile item = pending_tint_tiles[index];
              if (use_gpu_bounds) {
                if (!read_bounds_for_retry) {
                  material_shadow_count_.read();
                  const int2 begin = math::max(
                      int2(material_shadow_count_[0], material_shadow_count_[1]) - 1, int2(0));
                  const int2 end = math::min(
                      int2(material_shadow_count_[2], material_shadow_count_[3]) + 2, extent);
                  capture_rect = int4(begin, math::max(end - begin, int2(0)));
                  read_bounds_for_retry = true;
                }
                item.rect = capture_rect;
                item.receiver_rect = capture_rect;
              }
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
      receiver_rect = item.receiver_rect;
      influence_radius = item.influence_radius;
      while (!tiles.is_empty() && success) {
        const int4 tile = tiles.pop_last();
        PendingTintTile tile_item = item;
        tile_item.rect = tile;
        tile_item.hit_capacity = hit_capacity;
        GPUHardwareRaytraceShadowTintCapture capture = prepare_tile(tile_item);
        GPU_flush();
        if (!trace_light(item.light_index, capture)) {
          success = false;
          break;
        }
        GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE);
        shadow_tint_count_.read();
        tint_readbacks++;
        const uint hit_count = shadow_tint_count_[0];
        if (hit_count == 0) {
          continue;
        }
        if (hit_count > uint(hit_capacity)) {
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
                             write_overlap ? overlap.gpu_texture() : nullptr);
      }
    }
  }
  GPU_debug_group_end();
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  ready = success;
  if (!success) {
    report_hardware_shadow_error("hardware shadow dispatch failed");
  }
  if (log_perf) {
    std::fprintf(stderr,
                 "EEVEE HWRT primary_shadows lights=%d samples=%d success=%d submit_ms=%.3f receiver=%s "
                 "tint_tiles=%d tint_readbacks=%d tint_overflows=%d tint_batches=%d "
                 "bounds_readback=%d async_overflow=%d capture_rect=%d,%d,%d,%d\n",
                 traced, sample_count, int(success), (BLI_time_now_seconds() - start) * 1000.0,
                 hit ? "forward" : from_prepass ? "prepass" : "gbuffer",
                 tint_tiles, tint_readbacks, tint_overflows, tint_batches,
                 int(measure_receivers && !use_gpu_bounds), async_overflow_used,
                 UNPACK4(capture_rect));
  }
}

}  // namespace blender::eevee
