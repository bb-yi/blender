/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "eevee_lightprobe_planar.hh"
#include "eevee_instance.hh"

#include "BLI_memory_utils.hh"

#include "draw_common.hh"

namespace blender::eevee {

using namespace blender::math;

/* -------------------------------------------------------------------- */
/** \name Planar Probe
 * \{ */

void PlanarProbe::set_view(const draw::View &view, int layer_id)
{
  /* Invert the up axis to avoid changing handedness (see #137022). */
  this->viewmat = from_scale<float4x4>(float3(1, -1, 1)) * view.viewmat() *
                  reflection_matrix_get();
  this->winmat = view.winmat();
  /* Invert Y offset in the projection matrix to compensate the flip above (see #141112). */
  this->winmat[2][1] = -this->winmat[2][1];

  this->wininv = invert(this->winmat);

  this->world_to_object_transposed = float3x4(transpose(world_to_plane));
  this->normal = normalize(plane_to_world.z_axis());

  float3 view_vec = view.is_persp() ? view.location() - plane_to_world.location() : view.forward();
  bool view_is_below_plane = dot(view_vec, plane_to_world.z_axis()) < 0.0;
  if (view_is_below_plane) {
    this->normal = -this->normal;
  }
  this->layer_id = layer_id;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Planar Probe Module
 * \{ */

bool PlanarProbeModule::needs_viewport_passes() const
{
  /* PT replaces automatic reflections. Explicit material reads and separate Render Texture
   * cameras still use the raster capture. Avoid compiling clipped variants for unused probes. */
  return !inst_.light_probes.planar_map_.is_empty() &&
         (!inst_.path_tracing.enabled() || inst_.materials.has_planar_probe_reader() ||
          inst_.render_textures.has_enabled());
}

void PlanarProbeModule::init()
{
  /* This triggers the compilation of clipped shader only if we can detect light-probe planes. */
  if (inst_.is_viewport() && !inst_.is_image_render) {
    /* This check needs to happen upfront before sync, so we use the previous sync result. */
    if (assign_if_different(update_probes_, needs_viewport_passes()) && update_probes_) {
      /* Discard the first sample taken before the capture shaders were requested. */
      inst_.sampling.reset();
    }
  }
  else {
    /* TODO(jbakker): should we check on the subtype as well? Now it also populates even when
     * there are other light probes in the scene. */
    update_probes_ = DEG_id_type_any_exists(inst_.depsgraph, ID_LP);
  }

  do_display_draw_ = false;

  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ;
  /* Tag the end of the array. */
  dummy_resources.dummy_probe_planar_buf_[0].layer_id = -1;
  dummy_resources.dummy_probe_planar_buf_.push_update();
  dummy_resources.dummy_radiance_tx_.ensure_2d_array(
      gpu::TextureFormat::UFLOAT_11_11_10, int2(1), 1, usage);
  dummy_resources.dummy_depth_tx_.ensure_2d_array(
      gpu::TextureFormat::SFLOAT_32_DEPTH, int2(1), 1, usage);
}

void PlanarProbeModule::end_sync()
{
  /* When first planar probes are enabled it can happen that the first sample is off. */
  if (!update_probes_ && needs_viewport_passes()) {
    DRW_viewport_request_redraw();
  }
}

void PlanarProbeModule::invalidate()
{
  inst_.pipelines.data.planar_probe_ready = false;
  inst_.uniform_data.pipeline.push_update();
}

void PlanarProbeModule::ensure_resources()
{
  invalidate();
  /* Unused hybrid subpasses still bind these resources. Preserve full-size textures so the
   * main view does not have to recreate them after a normal capture. */
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
  if (!radiance_tx_.is_valid()) {
    radiance_tx_.ensure_2d_array(gpu::TextureFormat::UFLOAT_11_11_10, int2(1), 1, usage);
  }
  if (!depth_tx_.is_valid()) {
    depth_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_32_DEPTH, int2(1), 1, usage);
  }
  probe_planar_buf_[0].layer_id = -1;
  probe_planar_buf_.push_update();
}

void PlanarProbeModule::set_view(const draw::View &main_view, int2 main_view_extent)
{
  invalidate();
  GBuffer &gbuf = inst_.gbuffer;

  const int64_t num_probes = inst_.light_probes.planar_map_.size();
  CLOG_INFO(&Instance::log,
            "PlanarProbe render extent=%dx%d count=%d",
            main_view_extent.x,
            main_view_extent.y,
            int(num_probes));

  /* TODO resolution percentage. */
  int2 extent = main_view_extent;
  int layer_count = int(std::min<int64_t>(num_probes, PLANAR_PROBE_MAX));

  const gpu::TextureFormat depth_format = gpu::TextureFormat::SFLOAT_32_DEPTH;
  RenderBuffers &rbufs = inst_.render_buffers;
  const bool with_raycast = inst_.pipelines.has_raycast;
  TextureFromPool planar_raycast_depth_tx{"Planar Probe Raycast Depth"};

  if (num_probes == 0) {
    /* Create valid dummy texture. */
    extent = int2(1);
    layer_count = 1;
  }
  else if (with_raycast) {
    planar_raycast_depth_tx.acquire_2d(extent, depth_format, GPU_TEXTURE_USAGE_SHADER_READ);
    TextureFromPool::swap(rbufs.raycast_depth_tx, planar_raycast_depth_tx);
  }

  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;
  radiance_tx_.ensure_2d_array(gpu::TextureFormat::UFLOAT_11_11_10, extent, layer_count, usage);
  depth_tx_.ensure_2d_array(depth_format, extent, layer_count, usage);
  radiance_tx_.ensure_layer_views();
  depth_tx_.ensure_layer_views();

  do_display_draw_ = inst_.draw_overlays && num_probes > 0;

  Vector<PlanarProbe *> captured;
  for (PlanarProbe &probe : inst_.light_probes.planar_map_.values()) {
    if (captured.size() == PLANAR_PROBE_MAX) {
      break;
    }
    captured.append(&probe);
  }
  for (PlanarProbe *probe : captured) {
    probe->instance_rank = 0;
    for (const PlanarProbe *other : captured) {
      probe->instance_rank += uint(other->selection_key.stable_less_than(probe->selection_key));
    }
  }

  int resource_index = 0;
  int display_index = 0;
  const uint32_t previous_draw_context = inst_.pipelines.data.draw_context;
  if (num_probes > 0) {
    inst_.pipelines.data.draw_context |= DRAW_CONTEXT_PLANAR_PROBE_CAPTURE;
    inst_.uniform_data.pipeline.push_update();
  }
  for (PlanarProbe &probe : inst_.light_probes.planar_map_.values()) {
    if (resource_index == PLANAR_PROBE_MAX) {
      break;
    }

    PlanarResources &res = resources_[resource_index];
    ScopedTelemetrySample capture(inst_.telemetry, TelemetryStageId::PlanarCapture,
                                  probe.profile_name.c_str());

    /* TODO Cull out of view planars. */

    probe.set_view(main_view, resource_index);
    probe_planar_buf_[resource_index] = probe;

    res.view.sync(probe.viewmat, probe.winmat);

    world_clip_buf_.plane = probe.reflection_clip_plane_get();
    world_clip_buf_.push_update();

    /* Hand off gsplat compute workload for the planar view before draws. */
    DRW_gsplat_ensure_radiance(*inst_.manager, res.view);

    const bool with_prepass_normal = with_raycast || inst_.lights.needs_front_light_shader() ||
                                     inst_.pipelines.deferred.uses_hardware_shadow_prepass();
    const bool with_receiver_id = inst_.pipelines.needs_hardware_receiver_data();
    res.prepass_fb.ensure(
        GPU_ATTACHMENT_TEXTURE_LAYER(depth_tx_, resource_index),
        with_prepass_normal ? GPU_ATTACHMENT_TEXTURE(rbufs.prepass_normal_tx) : GPU_ATTACHMENT_NONE,
        with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.object_id_tx) : GPU_ATTACHMENT_NONE,
        GPU_ATTACHMENT_NONE /* motion vectors */,
        with_receiver_id ? GPU_ATTACHMENT_TEXTURE(rbufs.hwrt_receiver_id_tx) : GPU_ATTACHMENT_NONE);

    if (with_receiver_id) {
      rbufs.hwrt_receiver_id_tx.clear(uint4(0xFFFFFFFFu, 0u, 0u, 0u));
    }
    if (with_raycast) {
      rbufs.object_id_tx.clear(uint4(0));
    }
    if (with_prepass_normal) {
      rbufs.prepass_normal_tx.clear(float4(0.0f));
    }

    gbuf.acquire(extent,
                 inst_.pipelines.deferred.header_layer_count(),
                 inst_.pipelines.deferred.closure_layer_count(),
                 inst_.pipelines.deferred.normal_layer_count());

    res.combined_fb.ensure(GPU_ATTACHMENT_TEXTURE_LAYER(depth_tx_, resource_index),
                           GPU_ATTACHMENT_TEXTURE_LAYER(radiance_tx_, resource_index));

    res.gbuffer_fb.ensure(GPU_ATTACHMENT_TEXTURE_LAYER(depth_tx_, resource_index),
                          GPU_ATTACHMENT_TEXTURE_LAYER(radiance_tx_, resource_index),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.header_tx.layer_view(0), 0),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.normal_tx.layer_view(0), 0),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(0), 0),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(1), 0));

    inst_.pipelines.planar.render(res.view,
                                  depth_tx_.layer_view(resource_index),
                                  res.prepass_fb,
                                  res.gbuffer_fb,
                                  res.combined_fb,
                                  extent,
                                  radiance_tx_.layer_view(resource_index));

    if (do_display_draw_ && probe.viewport_display) {
      display_data_buf_.get_or_resize(display_index++) = {probe.plane_to_world, resource_index};
    }

    resource_index++;
  }

  if (num_probes > 0) {
    if (with_raycast) {
      TextureFromPool::swap(rbufs.raycast_depth_tx, planar_raycast_depth_tx);
    }
    inst_.pipelines.data.draw_context = previous_draw_context;
    inst_.uniform_data.pipeline.push_update();
  }

  inst_.light_probes.probe_cost_accumulate("Planar Probes",
                                           "PLANAR",
                                           resource_index,
                                           int(num_probes),
                                           resource_index,
                                           max_ii(extent.x, extent.y),
                                           (double(resource_index) * double(extent.x) *
                                            double(extent.y)) /
                                               1000000.0);

  gbuf.release();

  if (resource_index < PLANAR_PROBE_MAX) {
    /* Tag the end of the array. */
    probe_planar_buf_[resource_index].layer_id = -1;
  }
  probe_planar_buf_.push_update();
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  inst_.pipelines.data.planar_probe_ready = resource_index > 0;
  inst_.uniform_data.pipeline.push_update();

  do_display_draw_ = display_index > 0;
  if (do_display_draw_) {
    display_data_buf_.resize(display_index);
    display_data_buf_.push_update();
  }
}

void PlanarProbeModule::viewport_draw(View &view, gpu::FrameBuffer *view_fb)
{
  if (!do_display_draw_) {
    return;
  }

  viewport_display_ps_.init();
  viewport_display_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                                 DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state |
                                 DRW_STATE_CULL_BACK);
  viewport_display_ps_.framebuffer_set(&view_fb);
  viewport_display_ps_.shader_set(inst_.shaders.static_shader_get(DISPLAY_PROBE_PLANAR));
  SphereProbeData &world_data = *static_cast<SphereProbeData *>(&inst_.light_probes.world_sphere_);
  viewport_display_ps_.push_constant("world_coord_packed",
                                     reinterpret_cast<int4 *>(&world_data.atlas_coord));
  viewport_display_ps_.bind_resources(*this);
  viewport_display_ps_.bind_resources(inst_.sphere_probes);
  viewport_display_ps_.bind_ssbo("display_data_buf", display_data_buf_);
  viewport_display_ps_.draw_procedural(GPU_PRIM_TRIS, 1, display_data_buf_.size() * 6);

  inst_.manager->submit(viewport_display_ps_, view);
}

/** \} */

}  // namespace blender::eevee
