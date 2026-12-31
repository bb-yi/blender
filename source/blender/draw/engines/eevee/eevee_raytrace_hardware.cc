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
#include "eevee_light_shared.hh"
#include "eevee_pathtracing_shared.hh"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace blender::eevee {

static_assert(sizeof(PTShadowPassHeader) == 176);
static_assert(offsetof(PTShadowPassHeader, viewinv) == 0);
static_assert(offsetof(PTShadowPassHeader, wininv) == 64);
static_assert(offsetof(PTShadowPassHeader, resolution_receiver) == 128);
static_assert(offsetof(PTShadowPassHeader, shadow_params) == 144);
static_assert(offsetof(PTShadowPassHeader, options) == 160);
static_assert(sizeof(PTShadowLightRecord) == 144);
static_assert(offsetof(PTShadowLightRecord, layer_type_slot_pad) == 0);
static_assert(offsetof(PTShadowLightRecord, link_mask_pad) == 16);
static_assert(offsetof(PTShadowLightRecord, receiver_rect) == 32);
static_assert(offsetof(PTShadowLightRecord, dir_or_pos_radius) == 48);
static_assert(offsetof(PTShadowLightRecord, x_axis_size_x) == 64);
static_assert(offsetof(PTShadowLightRecord, y_axis_size_y) == 80);
static_assert(offsetof(PTShadowLightRecord, shadow_offset_infl) == 96);
static_assert(offsetof(PTShadowLightRecord, z_axis_spot_tan) == 112);
static_assert(offsetof(PTShadowLightRecord, spot_size_inv_pad) == 128);
static_assert(sizeof(InstanceRecord) == 176);
static_assert(offsetof(InstanceRecord, object_to_world) == 0);
static_assert(offsetof(InstanceRecord, prev_object_to_world) == 64);
static_assert(offsetof(InstanceRecord, primitive_offset) == 128);
static_assert(offsetof(InstanceRecord, visibility_mask) == 144);
static_assert(offsetof(InstanceRecord, flags) == 148);
static_assert(offsetof(InstanceRecord, blocker_shadow_set) == 152);
static_assert(offsetof(InstanceRecord, _pad_emissive_link) == 168);
static_assert(sizeof(PrimitiveRecord) == 32);
static_assert(offsetof(PrimitiveRecord, normal_packed) == 0);
static_assert(offsetof(PrimitiveRecord, area) == 4);
static_assert(offsetof(PrimitiveRecord, normal0_packed) == 8);
static_assert(offsetof(PrimitiveRecord, material_id) == 12);
static_assert(offsetof(PrimitiveRecord, normal1_packed) == 16);
static_assert(offsetof(PrimitiveRecord, material_triangle_and_sign) == 20);
static_assert(offsetof(PrimitiveRecord, normal2_packed) == 24);
static_assert(offsetof(PrimitiveRecord, tangent_packed) == 28);
static_assert(sizeof(TriAuxRecord) == 24);
static_assert(offsetof(TriAuxRecord, uv0) == 0);
static_assert(offsetof(TriAuxRecord, uv1) == 8);
static_assert(offsetof(TriAuxRecord, uv2) == 16);
static_assert(sizeof(CurveSegRecord) == 16);
static_assert(offsetof(CurveSegRecord, tangent_packed) == 0);
static_assert(offsetof(CurveSegRecord, uv_packed) == 4);
static_assert(offsetof(CurveSegRecord, material_id) == 8);
static_assert(offsetof(CurveSegRecord, flags_radius) == 12);
static_assert(sizeof(MaterialRecord) == 288);
static_assert(offsetof(MaterialRecord, base_color) == 0);
static_assert(offsetof(MaterialRecord, params) == 16);
static_assert(offsetof(MaterialRecord, extra_params) == 48);
static_assert(offsetof(MaterialRecord, flags) == 224);
static_assert(offsetof(MaterialRecord, surface_grid) == 240);
static_assert(offsetof(MaterialRecord, ray_length_fade) == 256);
static_assert(offsetof(MaterialRecord, translucent_color) == 272);
static_assert(LIGHT_SPOT_SPHERE == 12u);
static_assert(LIGHT_SPOT_DISK == 13u);
static_assert(LIGHT_RECT == 20u);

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
  const bool uses_forward = uses_shadows &&
                            GPU_shader_get_ssbo_binding(shader, "forward_receiver_words") >= 0;
  const bool uses_queries =
      uses_shadows &&
      (!uses_forward ||
       GPU_material_flag_get(material,
                             GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_LIGHTING |
                                 GPU_MATFLAG_NPR_FOREACH_LIGHT | GPU_MATFLAG_GLSL_LIGHT_ACCESS) ||
       GPU_material_principled_npr_v2_has(material));
  if (uses_queries) {
    /* MaterialShadowQuery includes LightRenderData even for pre-shaded NPR surfaces.
     * Such materials do not otherwise request a front-light evaluation pass. */
    pass.bind_resources(inst_.lights);
    material_shadow_shaders_.add(shader);
  }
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
  /* Resolve demand before constructing any additional shadow material proxies.
   * Keep hardware shadows enabled when PT still runs the raster froxel volume
   * scatter pass (e.g. scenes with NPR or forward surfaces), because raster
   * shadow maps are disabled under PT and VOLUME_SCATTER_WITH_HWRT is the only
   * shadow path for those froxels. */
  const bool needs_raster_volume_shadows =
      use_raytracing_ && !inst_.camera.is_panoramic() &&
      GPU_viewport_hardware_raytracing_support() &&
      inst_.volume.will_enable() && inst_.volume.use_raster_volume() &&
      (inst_.world.has_volume_scatter() || inst_.pipelines.volume.has_scatter());
  if (inst_.path_tracing.enabled() && !has_forward_hardware_shadows_ &&
      material_shadow_shaders_.is_empty() &&
      !inst_.pipelines.deferred.uses_hardware_shadow_prepass() &&
      !inst_.pipelines.native_shadow_requirement && !needs_raster_volume_shadows)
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
    if (previous) {
      GPU_framebuffer_bind(previous);
    }
  }
  const bool hardware_shadows = this->use_hardware_shadows();
  const bool volume_shadows = inst_.volume.use_hardware_shadows();
  if (hardware_shadows && inst_.path_tracing.can_use_pt_hardware_shadows()) {
    inst_.path_tracing.sync_shadow_shells();
    if (!hardware_shadow_error_.empty()) {
      return;
    }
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
    pt_forward_bindings_.surface_samples = pt_b.surface_samples;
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
                               forward_cast_overlap_;
    const SceneEEVEE &options = inst_.scene->eevee;
    hardware_forward_shadow_options_ = float4(
        hardware_shadows ? 1.0f : 0.0f,
        float(pt_forward_bindings_.shadow_geometry_flags),
        inst_.path_tracing.enabled() ? 1.0f : options.hardware_raytracing_shadow_transparency,
        inst_.path_tracing.enabled() ? 1.0f : options.hardware_raytracing_shadow_color_intensity);
    const bool nav_throttle = inst_.is_viewport() && !inst_.is_image_render &&
                              !inst_.is_viewport_image_render &&
                              (inst_.is_navigating || inst_.is_transforming);
    hardware_forward_shadow_samples_ =
        nav_throttle ? 1 : clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
    hardware_forward_shadow_frame_ = uint(inst_.sampling.rng_sample_index());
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

void RayTraceModule::poll_async_forward_headers()
{
  uint header_data[4] = {};
  for (int s = 0; s < kForwardHeaderAsyncSlots; s++) {
    if (!forward_header_async_in_flight_[s] || forward_header_async_pending_flush_[s]) {
      continue;
    }
    if (GPU_storagebuf_try_read(forward_header_async_ring_[s], header_data)) {
      forward_header_async_in_flight_[s] = false;
      const uint raw_word = header_data[0];
      const uint raw_count = raw_word & 0x3FFFFFFFu;
      const uint cap = header_data[3];
      if (raw_count > cap && cap > 0u) {
        forward_receiver_peak_ = std::max(forward_receiver_peak_, int64_t(std::bit_ceil(raw_count)));
        inst_.sampling.reset();
      }
      else {
        forward_receiver_peak_ = std::max(forward_receiver_peak_, int64_t(raw_count));
        if ((raw_word & 0x80000000u) != 0u) {
          report_hardware_shadow_error("a forward fragment was missing from the receiver pass");
        }
        if ((raw_word & 0x40000000u) != 0u) {
          report_hardware_shadow_error(
              "a forward material requests shadows at a displaced receiver position or normal");
        }
      }
    }
  }
}

void RayTraceModule::flush_async_readbacks()
{
  for (int s = 0; s < kForwardHeaderAsyncSlots; s++) {
    if (forward_header_async_pending_flush_[s]) {
      forward_header_async_ring_[s].async_flush_to_host();
      forward_header_async_pending_flush_[s] = false;
    }
  }
}

template<typename Pass>
void RayTraceModule::submit_material_pass(Pass &pass, View &view, bool /*depth_test*/, uint64_t /*pass_key*/)
{
  if (use_hardware_shadows() && !pass.is_empty() && !material_shadow_shaders_.is_empty() &&
      pass.uses_any_shader(material_shadow_shaders_))
  {
    inst_.path_tracing.ensure_surfaces_evaluated();
  }
  inst_.manager->submit(pass, view);
}

void RayTraceModule::submit_volume_scatter_pass(View &view,
                                                PassSimple &pass,
                                                const int3 grid_size,
                                                const int depth_start)
{
  if (use_hardware_shadows()) {
    inst_.path_tracing.ensure_surfaces_evaluated();
  }
  inst_.lights.submit_volume_scatter(view, pass, grid_size, depth_start);
}

template void RayTraceModule::submit_material_pass(PassMain &, View &, bool, uint64_t);
template void RayTraceModule::submit_material_pass(PassSortable &, View &, bool, uint64_t);

bool RayTraceModule::prepare_forward_shadows(
    View &view, gpu::Texture *depth, int2 extent, int4 tile, bool depth_test)
{
  if (!forward_material_replay_ || !inst_.lights.hardware_shadow_layer_count()) {
    return true;
  }
  poll_async_forward_headers();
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
  const bool is_interactive_viewport = inst_.is_viewport() && !inst_.is_image_render &&
                                       !inst_.is_viewport_image_render;
  if (!inst_.path_tracing.can_use_pt_hardware_shadows() &&
      !inst_.path_tracing.has_pt_hardware_shadow_pipeline())
  {
    if (is_interactive_viewport && GPU_ray_query_support()) {
      hardware_forward_shadow_options_.x = 0.0f;
      inst_.info_append_i18n("Compiling EEVEE Hardware Shadow pipeline");
      DRW_viewport_request_redraw();
      return true;
    }
    report_hardware_shadow_error("PT-native hardware shadow pipeline is unavailable");
    return false;
  }
  const bool sync_forward = !is_interactive_viewport ||
                            std::getenv("BLENDER_EEVEE_HWRT_SYNC_FORWARD_SHADOWS") != nullptr;
  gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
  const draw::StorageOnlyDraw selection{forward_receiver_shaders_, depth_test};
  forward_receivers_fb_.ensure(GPU_ATTACHMENT_TEXTURE(depth));
  forward_receivers_fb_.bind();
  GPU_scissor(UNPACK4(tile));
  GPU_scissor_test(true);
  hardware_forward_shadow_options_.x = 2;
  const int64_t previous_records = (forward_receiver_words_.capacity() - pixels) / 9;
  uint capacity = 0;
  uint count = 0;
  int attempts = 0;
  if (!sync_forward) {
    const int64_t headroom = std::max<int64_t>(pixels,
                                               forward_receiver_peak_ + forward_receiver_peak_ / 2);
    capacity = uint(std::clamp<int64_t>(headroom, pixels, max_records));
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
    count = capacity;
    attempts = 1;
  }
  else {
    capacity = uint(std::clamp(previous_records, pixels, max_records));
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
  }
  GPU_scissor_test(false);
  if (previous) {
    GPU_framebuffer_bind(previous);
  }
  hardware_forward_shadow_options_.x = 1;
  if (hardware_perf_logging_enabled()) {
    std::fprintf(stderr,
                 "EEVEE HWRT forward_receivers tile=%d,%d,%d,%d receivers=%u capacity=%u "
                 "attempts=%d split=%d sync=%d\n",
                 UNPACK4(tile),
                 count,
                 capacity,
                 attempts,
                 int(count > max_records),
                 int(sync_forward));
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
    const bool is_interactive_viewport = inst_.is_viewport() && !inst_.is_image_render &&
                                         !inst_.is_viewport_image_render;
    const bool sync_forward = !is_interactive_viewport ||
                              std::getenv("BLENDER_EEVEE_HWRT_SYNC_FORWARD_SHADOWS") != nullptr ||
                              std::getenv("BLENDER_EEVEE_HWRT_VERIFY_REPLAY") != nullptr;
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE);
    if (sync_forward) {
      forward_receiver_header_.read();
      const uint count = forward_receiver_header_[0];
      if ((count & 0x80000000u) != 0u) {
        report_hardware_shadow_error("a forward fragment was missing from the receiver pass");
      }
      if ((count & 0x40000000u) != 0u) {
        report_hardware_shadow_error(
            "a forward material requests shadows at a displaced receiver position or normal");
      }
    }
    else {
      int async_slot = -1;
      for (int k = 0; k < kForwardHeaderAsyncSlots; k++) {
        const int candidate = (forward_header_async_cursor_ + k) % kForwardHeaderAsyncSlots;
        if (!forward_header_async_in_flight_[candidate]) {
          async_slot = candidate;
          forward_header_async_cursor_ = (candidate + 1) % kForwardHeaderAsyncSlots;
          break;
        }
      }
      if (async_slot >= 0) {
        PassSimple copy_ps("Forward.CopyHeaderAsync");
        copy_ps.init();
        copy_ps.shader_set(inst_.shaders.static_shader_get(RAY_MATERIAL_SHADOW_COPY));
        copy_ps.bind_ssbo("src_count", &forward_receiver_header_);
        copy_ps.bind_ssbo("dst_count", &forward_header_async_ring_[async_slot]);
        copy_ps.dispatch(int3(1, 1, 1));
        copy_ps.barrier(GPU_BARRIER_SHADER_STORAGE);
        inst_.manager->submit(copy_ps);
        forward_header_async_in_flight_[async_slot] = true;
        forward_header_async_pending_flush_[async_slot] = true;
      }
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

void RayTraceModule::render_hardware_shadows(View &view,
                                             gpu::Texture *depth_tx,
                                             int2 extent,
                                             bool from_prepass,
                                             ForwardShadowReceivers *hit,
                                             bool batch_deferred_tiles,
                                             gpu::Texture *receiver_mask_tx)
{
  bool &ready = hit ? hit->shadows_valid : hardware_shadow_ready_;
  ready = false;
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
      const bool is_interactive_viewport = inst_.is_viewport() && !inst_.is_image_render &&
                                           !inst_.is_viewport_image_render;
      if (is_interactive_viewport && GPU_ray_query_support()) {
        if (!hit && request_overlap) {
          reset_overlap();
        }
        else if (hit && forward_cast_overlap_) {
          const float zero = 0.0f;
          forward_overlap_tx_.ensure_2d_array(
              gpu::TextureFormat::SFLOAT_16, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ, &zero);
        }
        ready = false;
        inst_.info_append_i18n("Compiling EEVEE Hardware Shadow pipeline");
        DRW_viewport_request_redraw();
      }
      else {
        report_hardware_shadow_error("PT-native hardware shadow pipeline is unavailable");
      }
    }
    else {
      ready = true;
    }
    return;
  }

  {
    inst_.path_tracing.ensure_surfaces_evaluated();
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
    const bool is_interactive_viewport = inst_.is_viewport() && !inst_.is_image_render &&
                                         !inst_.is_viewport_image_render;
    const bool nav_throttle = is_interactive_viewport &&
                              (inst_.is_navigating || inst_.is_transforming);
    const int sample_count = nav_throttle ? 1 :
                                            clamp_i(options.hardware_raytracing_shadow_samples, 1, 16);
    const bool success = inst_.path_tracing.render_hardware_shadows(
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
        receiver_mask_tx);
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    ready = success;
    if (!success) {
      report_hardware_shadow_error("PT-native hardware shadow dispatch failed");
    }
    if (log_perf) {
      std::fprintf(stderr,
                   "EEVEE HWRT primary_shadows backend=pt_native lights=%d samples=%d success=%d "
                   "submit_ms=%.3f receiver=%s\n",
                   layers,
                   sample_count,
                   int(success),
                   (BLI_time_now_seconds() - start) * 1000.0,
                   hit ? "forward" : from_prepass ? "prepass" : "gbuffer");
    }
    return;
  }
}

bool RayTraceModule::consume_hardware_nav_throttle_reset()
{
  const bool is_interactive_viewport = inst_.is_viewport() && !inst_.is_image_render &&
                                       !inst_.is_viewport_image_render;
  const bool nav_throttle = is_interactive_viewport && use_hardware_shadows() &&
                            (inst_.is_navigating || inst_.is_transforming);
  const bool reset = prev_hwrt_nav_throttled_ && !nav_throttle;
  prev_hwrt_nav_throttled_ = nav_throttle;
  return reset;
}

}  // namespace blender::eevee
