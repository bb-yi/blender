/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * A view is either:
 * - The entire main view.
 * - A fragment of the main view (for panoramic projections).
 * - A shadow map view.
 * - A light-probe view (either planar, cube-map, irradiance grid).
 *
 * A pass is a container for scene data. It is view agnostic but has specific logic depending on
 * its type. Passes are shared between views.
 */

#include "DRW_render.hh"

#include "BLI_math_base.hh"

#include "draw_common.hh"

#include "GPU_debug.hh"

#include "eevee_instance.hh"

#include "eevee_view.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name ShadingView
 * \{ */

void ShadingView::init() {}

bool ShadingView::is_stencil_value_preview() const
{
  return inst_.is_viewport() && inst_.v3d != nullptr &&
         inst_.v3d->shading.render_pass == EEVEE_RENDER_PASS_STENCIL_VALUE;
}

void ShadingView::render_stencil_value_preview()
{
  if (inst_.v3d->shading.stencil_preview_source == V3D_STENCIL_PREVIEW_SNAPSHOT) {
    RenderBuffers &buffers = inst_.render_buffers;
    /* Depth is sampled only to distinguish untouched background. Keep it off the target
     * framebuffer so OpenGL and Vulkan never read an attached texture. */
    stencil_preview_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(buffers.combined_tx));
    PassSimple pass("StencilSnapshotPreview");
    pass.framebuffer_set(&stencil_preview_fb_);
    pass.state_set(DRW_STATE_WRITE_COLOR);
    pass.shader_set(inst_.shaders.static_shader_get(STENCIL_SNAPSHOT_VISUALIZE));
    pass.bind_texture("stencil_value_tx", &buffers.stencil_value_tx);
    pass.bind_texture("depth_tx", &buffers.depth_tx);
    pass.push_constant("background_depth", inst_.film.depth.clear_value);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    inst_.manager->submit(pass, render_view_);
    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
    return;
  }

  GPU_framebuffer_bind(combined_fb_);

  PassSimple pass("StencilValuePreview");
  pass.framebuffer_set(&combined_fb_);
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_STENCIL_EQUAL);
  pass.shader_set(inst_.shaders.static_shader_get(STENCIL_VALUE_VISUALIZE));

  for (int stencil_value = 0; stencil_value < 16; stencil_value++) {
    PassSimple::Sub &sub = pass.sub("Value");
    sub.state_stencil(0x0u, uint8_t(stencil_value), EEVEE_STENCIL_USER_MASK);
    sub.push_constant("stencil_value", stencil_value);
    sub.push_constant("is_background", false);
    sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  PassSimple::Sub &background_sub = pass.sub("Background");
  background_sub.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_STENCIL_EQUAL |
                           DRW_STATE_DEPTH_EQUAL | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
  background_sub.state_stencil(0x0u, 0x0u, EEVEE_STENCIL_USER_MASK);
  background_sub.push_constant("stencil_value", 0);
  background_sub.push_constant("is_background", true);
  background_sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  inst_.manager->submit(pass, render_view_);
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
}

void ShadingView::sync()
{
  extent_ = inst_.film.render_extent_get();
  const CameraData &cam = inst_.camera.data_get();

  if (inst_.camera.is_panoramic()) {
    is_enabled_ = (cam.panoramic_view_mask & (1u << uint(face_id_))) != 0u;
  }
  else {
    /* Only enable -Z view. */
    is_enabled_ = (face_id_ == PANORAMIC_FACE_NEG_Z);
  }

  if (!is_enabled_) {
    return;
  }

  /* Create views. */
  float4x4 viewmat, winmat;
  camera_view_matrices(cam, face_id_, viewmat, winmat);

  main_view_.sync(viewmat, winmat);

  inst_.uniform_data.pipeline.is_main_view_inverted = main_view_.is_inverted();
}

void ShadingView::render_dlss_guides(Film &film)
{
  if (!is_enabled_) {
    return;
  }
  /* Guide prepasses reconstruct shading positions without running the volume view setup.
   * A preceding Render Texture capture may have uploaded a different extent. */
  VolumesInfoData &volume_data = inst_.uniform_data.data.volumes;
  volume_data.main_view_extent = float2(extent_);
  volume_data.main_view_extent_inv = 1.0f / float2(extent_);
  inst_.uniform_data.data.push_update();
  RenderBuffers &buffers = inst_.render_buffers;
  buffers.acquire(extent_);
  /* The shell depth pass binds Hi-Z before any depth pyramid has been generated. */
  inst_.hiz_buffer.set_source(&buffers.depth_tx);
  if (inst_.materials.guide_depth_uses_lights()) {
    inst_.lights.set_view(main_view_, extent_);
  }
  const bool raycast = inst_.pipelines.has_raycast;
  const bool normals = raycast || inst_.outline.enabled() ||
                       inst_.pipelines.deferred.has_world_surface() ||
                       inst_.lights.needs_front_light_shader();
  prepass_fb_.ensure(GPU_ATTACHMENT_TEXTURE(buffers.depth_tx),
                     normals ? GPU_ATTACHMENT_TEXTURE(buffers.prepass_normal_tx) :
                               GPU_ATTACHMENT_NONE,
                     raycast ? GPU_ATTACHMENT_TEXTURE(buffers.object_id_tx) : GPU_ATTACHMENT_NONE,
                     GPU_ATTACHMENT_TEXTURE(buffers.vector_tx));
  prepass_fb_.bind();
  GPU_framebuffer_clear_depth_stencil(prepass_fb_, inst_.film.depth.clear_value, 0xFFu);
  const float4 invalid_motion(VELOCITY_INVALID);
  GPU_texture_clear(buffers.vector_tx, GPU_DATA_FLOAT, &invalid_motion);
  if (raycast) {
    buffers.object_id_tx.clear(uint4(0));
  }
  if (normals) {
    buffers.prepass_normal_tx.clear(float4(0.0f));
  }
  inst_.outline_shell.render(main_view_, extent_);
  prepass_fb_.bind();
  inst_.pipelines.deferred.render_dlss_guides(main_view_, prepass_fb_);
  inst_.pipelines.forward.render_dlss_guides(main_view_, prepass_fb_);
  inst_.outline_shell.release();
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_FRAMEBUFFER);
  film.process_dlss(main_view_, inst_);
  buffers.release();
}

void ShadingView::render()
{
  if (!is_enabled_) {
    return;
  }

  ScopedTelemetrySample main_view_total(inst_.telemetry, TelemetryStageId::MainView);

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainUpdateView);
    update_view();
  }

  const bool pt_enabled = inst_.path_tracing.enabled();
  inst_.shadows.set_view(render_view_, extent_);
  inst_.volume.set_view(main_view_, extent_);
  inst_.uniform_data.data.push_update();
  bool volume_compute_done = false;
  /* Need to be set early for planar probe rendering (if using ray-cast node) and ray-cast nodes
   * in deferred / forward pipelines. */
  inst_.raytracing.thickness_parameters_setup(render_view_.winmat(), extent_);
  inst_.uniform_data.raytrace.push_update();

  GPU_debug_group_begin(name_);

  DRW_gsplat_ensure_radiance(*inst_.manager, render_view_);
  /* Needs to be before planar_probes because it needs correct crypto-matte & render-pass buffers
   * to reuse the same deferred shaders. */
  RenderBuffers &rbufs = inst_.render_buffers;
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainRenderBuffersAcquire);
    rbufs.acquire(extent_);
  }

  /* Needs to be before anything else because it query its own gbuffer. */
  if (pt_enabled) {
    /* Hybrid material passes bind planar textures even when PT handles reflections. */
    inst_.planar_probes.ensure_resources();
  }
  else {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainPlanarProbesSetView);
    inst_.planar_probes.set_view(render_view_, extent_);
  }

  combined_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                      GPU_ATTACHMENT_TEXTURE(rbufs.combined_tx));

  const bool with_raycast = inst_.pipelines.has_raycast;
  const bool with_prepass_normal = inst_.pipelines.needs_npr_normal || with_raycast ||
                                   inst_.outline.enabled() ||
                                  inst_.decals.has_draws() ||
                                   inst_.pipelines.deferred.has_world_surface() ||
                                   inst_.lights.needs_front_light_shader() ||
                                   inst_.pipelines.deferred.uses_hardware_shadow_prepass();
  prepass_fb_.ensure(
      GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
      with_prepass_normal ? GPU_ATTACHMENT_TEXTURE(rbufs.prepass_normal_tx) : GPU_ATTACHMENT_NONE,
      with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.object_id_tx) : GPU_ATTACHMENT_NONE,
      GPU_ATTACHMENT_TEXTURE(rbufs.vector_tx),
      inst_.pipelines.needs_prepass_instance_id() ?
          GPU_ATTACHMENT_TEXTURE(rbufs.hwrt_receiver_id_tx) :
          GPU_ATTACHMENT_NONE);

  GBuffer &gbuf = inst_.gbuffer;
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainGBufferAcquire);
    int header_layers = inst_.pipelines.deferred.header_layer_count();
    if (inst_.pipelines.needs_pt_components) {
      header_layers = max_ii(header_layers, GBUF_NPR_COLOR_LAYER + 3);
    }
    gbuf.acquire(extent_,
                 header_layers,
                 inst_.pipelines.deferred.closure_layer_count(),
                 inst_.pipelines.deferred.normal_layer_count());
  }

  gbuffer_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                     GPU_ATTACHMENT_TEXTURE(rbufs.combined_tx),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.header_tx.layer_view(0), 0),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.normal_tx.layer_view(0), 0),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(0), 0),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(1), 0));

  /* If camera has any motion, compute motion vector in the film pass. Otherwise, we avoid float
   * precision issue by setting the motion of all static geometry to 0. */
  /* TODO: Clear using GPU_framebuffer. */
  float4 clear_velocity = float4(inst_.velocity.camera_has_motion() ? VELOCITY_INVALID : 0.0f);
  GPU_texture_clear(rbufs.vector_tx, GPU_DATA_FLOAT, &clear_velocity);
  if (with_raycast) {
    rbufs.object_id_tx.clear(uint4(0));
  }
  if (with_prepass_normal) {
    rbufs.prepass_normal_tx.clear(float4(0.0f));
  }
  if (inst_.pipelines.needs_prepass_instance_id()) {
    rbufs.hwrt_receiver_id_tx.clear(uint4(0xFFFFFFFFu, 0u, 0u, 0u));
  }

  /* Alpha stores transmittance. So start at 1. */
  double4 clear_color = {0.0, 0.0, 0.0, 1.0};
  GPU_framebuffer_bind(combined_fb_);
  GPU_framebuffer_clear_color_depth(combined_fb_, clear_color, inst_.film.depth.clear_value);
  inst_.pipelines.background.clear(render_view_);

  /* TODO(fclem): Move it after the first prepass (and hiz update) once pipeline is stabilized. */
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainLightsSetView);
    inst_.lights.set_view(render_view_, extent_);
  }

  inst_.hiz_buffer.set_source(&inst_.render_buffers.depth_tx);
  inst_.shadows.set_view(render_view_, extent_, TelemetryShadowContext::MainView);

  if (!pt_enabled) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainVolumePrepass);
    inst_.volume.draw_prepass(main_view_);
  }

  /* NPR refraction reads the already composited background from combined_tx.
   * Keep the world pass before deferred, like the prototype pipeline, so scene-miss rays can
   * still resolve to the HDR environment instead of the clear color. */
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainBackground);
    inst_.pipelines.background.render(render_view_, combined_fb_);
  }

  const bool scene_final_hardware_specular =
      !pt_enabled && inst_.pipelines.deferred.use_scene_final_hardware_specular();
  /* TODO(Miguel Pozo): Deferred and forward prepass should happen before the GBuffer pass. */
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferred);
    inst_.pipelines.deferred.render(main_view_,
                                    render_view_,
                                    prepass_fb_,
                                    combined_fb_,
                                    gbuffer_fb_,
                                    extent_,
                                    rt_buffer_opaque_,
                                    rt_buffer_refract_,
                                    volume_compute_done,
                                    scene_final_hardware_specular);
  }

  if (pt_enabled) {
    /* PT consumes the camera GBuffer and writes the final traced radiance into combined_tx.
     * This must happen before GBuffer release and before NPR/post effects read the result. */
    inst_.path_tracing.render(render_view_, main_view_, combined_fb_, render_jitter_);
    /* NPR Tree remains a camera-hit postprocess. It consumes PT's independent linear direct and
     * indirect channels while all secondary transport stays in the PT module. */
    inst_.pipelines.deferred.render_pathtracing_npr(render_view_, combined_fb_, extent_);
  }

  /* NPR: the outline detect pass reads the deferred GBuffer (surface normals for raytrace
   * transmission, see d55d73358c0b). Keep the GBuffer alive until after the outline pass when
   * outline is enabled; otherwise release it right away to free the pool textures early. */
  const bool defer_gbuffer_release = inst_.outline.enabled() || scene_final_hardware_specular;
  if (!defer_gbuffer_release) {
    inst_.gbuffer.release();
  }

  /* Independent geometry lines are also a Filter Graph source. The raw image never enters
   * scene sampling/history; only its explicit Filter consumers or final Film overlay do. */
  {
    ScopedTelemetrySample scope(inst_.telemetry, TelemetryStageId::GeometryLines);
    inst_.geometry_lines.render(main_view_);
  }

  inst_.filter_materials.written_data = 0;
  inst_.filter_materials.outline_input = nullptr;
  if (inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_VOLUME_FOG)) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainFilterBeforeVolumeFog);
    inst_.pipelines.forward.filter_volume_begin(render_view_, combined_fb_);
    gpu::Texture *filtered_tx = inst_.filter_materials.render_stage(
        render_view_, rbufs.combined_tx, extent_, SCE_EEVEE_FILTER_STAGE_BEFORE_VOLUME_FOG);
    if (filtered_tx != nullptr && filtered_tx != rbufs.combined_tx) {
      GPU_texture_copy(rbufs.combined_tx, filtered_tx);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                         GPU_BARRIER_FRAMEBUFFER);
    }
    inst_.pipelines.forward.filter_volume_end(render_view_, combined_fb_);
  }

  if (!pt_enabled) {
    if (!volume_compute_done) {
      inst_.volume.draw_compute(main_view_, extent_);
    }

    if (!inst_.pipelines.forward.volume_resolved()) {
      inst_.volume.draw_resolve(main_view_);
    }

    {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                             TelemetryStageId::MainAmbientOcclusion);
      inst_.ambient_occlusion.render_pass(render_view_);
    }

    {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForward);
      inst_.pipelines.forward.render(
          render_view_, rbufs.depth_tx, prepass_fb_, transparent_fb_, combined_fb_, extent_);
    }
  }
  inst_.outline_shell.release();

  if (scene_final_hardware_specular && rt_buffer_opaque_.scene_final_specular) {
    TextureFromPool scene_radiance("Hardware Whole Frame Specular Scene");
    scene_radiance.acquire_2d(extent_, RenderBuffers::color_format);
    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
    GPU_texture_copy(scene_radiance, rbufs.combined_tx);
    inst_.raytracing.render_scene_final_specular(*rt_buffer_opaque_.scene_final_specular,
                                                scene_radiance,
                                                inst_.pipelines.deferred.closure_bits_get(),
                                                render_view_);
    scene_radiance.release();
  }

  if (inst_.outline.enabled()) {
    ScopedTelemetrySample scope(inst_.telemetry, TelemetryStageId::ScreenOutline);
    inst_.outline.render(render_view_, extent_);
  }

  /* NPR: release the GBuffer that was kept alive for the outline detect pass (see above). */
  if (defer_gbuffer_release) {
    inst_.gbuffer.release();
  }

  gpu::Texture *outline_raw_tx = inst_.outline.resolved_texture();
  inst_.filter_materials.outline_input = outline_raw_tx;
  gpu::Texture *early_color = nullptr;
  /* A replacement must pass through the same lens effects as the original outline. */
  if (!is_stencil_value_preview() && inst_.filter_materials.channels.writes_outline &&
      inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX))
  {
    early_color = inst_.filter_materials.render_stage(
        render_view_, rbufs.combined_tx, extent_, SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX);
  }
  gpu::Texture *outline_combined_tx = nullptr;
  if (inst_.outline.use_in_combined()) {
    outline_combined_tx = outline_raw_tx;
    if (outline_combined_tx != nullptr) {
      outline_combined_tx = inst_.native_postfx_outputs.render_outline_for_combined(
          render_view_, outline_combined_tx);
    }
  }
  else {
    inst_.native_postfx_outputs.release_default_outline_history();
  }
  inst_.native_postfx_outputs.render(render_view_);

  if (!pt_enabled) {
    inst_.lights.shape_display_draw(render_view_, combined_fb_);
    inst_.lights.debug_draw(render_view_, combined_fb_);
    inst_.hiz_buffer.debug_draw(render_view_, combined_fb_);
    inst_.shadows.debug_draw(render_view_, combined_fb_);
    inst_.volume_probes.viewport_draw(render_view_, combined_fb_);
    inst_.sphere_probes.viewport_draw(render_view_, combined_fb_);
    inst_.planar_probes.viewport_draw(render_view_, combined_fb_);
  }

  gpu::Texture *combined_final_tx = rbufs.combined_tx;
  if (is_stencil_value_preview()) {
    inst_.film.capture_pre_fx(render_view_,
                              rbufs.combined_tx,
                              inst_.outline.use_in_combined() ? outline_raw_tx : nullptr);
    render_stencil_value_preview();
  }
  else if (inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX)) {
    gpu::Texture *postfx_input_tx;
    {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainFilterBeforePostFX);
      postfx_input_tx = early_color ? early_color : inst_.filter_materials.render_stage(
          render_view_, rbufs.combined_tx, extent_, SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX);
    }
    inst_.film.capture_pre_fx(
        render_view_, postfx_input_tx, inst_.outline.use_in_combined() ? outline_raw_tx : nullptr);
    inst_.filter_materials.outline_input = outline_combined_tx ? outline_combined_tx : outline_raw_tx;
    combined_final_tx = render_postfx(postfx_input_tx, postfx_tx_, dof_buffer_, true);
  }
  else {
    inst_.film.capture_pre_fx(render_view_,
                              rbufs.combined_tx,
                              inst_.outline.use_in_combined() ? outline_raw_tx : nullptr);
    inst_.filter_materials.outline_input = outline_combined_tx ? outline_combined_tx : outline_raw_tx;
    combined_final_tx = render_postfx(rbufs.combined_tx, postfx_tx_, dof_buffer_, true);
  }
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainFilmAccumulate);
    /* Invoke DLSS5 after the current Film sample is accumulated, while keeping
     * the reconstructed display result out of Film's temporal history. */
    inst_.film.accumulate(jitter_view_, combined_final_tx, outline_raw_tx, outline_combined_tx);
  }
  inst_.outline.release_result();
  inst_.filter_materials.outline_input = nullptr;
  inst_.native_postfx_outputs.release();

  inst_.pipelines.shadow_filter.release();
  rbufs.release();
  postfx_tx_.release();

  GPU_debug_group_end();
}

gpu::Texture *ShadingView::render_postfx(gpu::Texture *input_tx,
                                         TextureFromPool &postfx_tx,
                                         DepthOfFieldBuffer &dof_buffer,
                                         bool use_filter_materials)
{
  const bool uses_postfx_passes = inst_.depth_of_field.postfx_enabled() ||
                                  inst_.motion_blur.postfx_enabled();
  const bool uses_filter_passes =
      use_filter_materials &&
      (inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD) ||
       inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE));

  if (!uses_postfx_passes && !uses_filter_passes) {
    return input_tx;
  }
  if (uses_postfx_passes) {
    postfx_tx.acquire_2d(extent_, gpu::TextureFormat::SFLOAT_16_16_16_16);
  }

  /* Fix a sync bug on AMD + Mesa when volume + motion blur create artifacts
   * except if there is a clear event between them. */
  if (uses_postfx_passes && inst_.volume.enabled() && inst_.motion_blur.postfx_enabled() &&
      !inst_.depth_of_field.postfx_enabled() &&
      GPU_type_matches_ex(GPU_DEVICE_ATI, GPU_OS_UNIX, GPU_DRIVER_OFFICIAL, GPU_BACKEND_OPENGL))
  {
    postfx_tx.clear(float4(0.0f));
  }

  gpu::Texture *output_tx = uses_postfx_passes ? postfx_tx.gpu_texture() : nullptr;

  if (inst_.motion_blur.postfx_enabled()) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::PostMotionBlur);
    inst_.motion_blur.render(render_view_, &input_tx, &output_tx);
  }
  if (use_filter_materials &&
      inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD))
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::PostFilterBeforeDepthOfField);
    input_tx = inst_.filter_materials.render_stage(
        render_view_, input_tx, extent_, SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD);
  }
  if (inst_.depth_of_field.postfx_enabled()) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::PostDepthOfField);
    inst_.depth_of_field.render(render_view_, &input_tx, &output_tx, dof_buffer);
  }
  if (use_filter_materials &&
      inst_.filter_materials.has_stage_entries(SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE))
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::PostFilterBeforeComposite);
    input_tx = inst_.filter_materials.render_stage(
        render_view_, input_tx, extent_, SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE);
  }

  return input_tx;
}

void ShadingView::update_view()
{
  const Film &film = inst_.film;

  float4x4 viewmat = main_view_.viewmat();
  float4x4 winmat = main_view_.winmat();

  if (film.scaling_factor_get() > 1 || inst_.dlss_sr.active()) {
    /* This whole section ensures that the render target pixel grid will match the film pixel grid.
     * Otherwise the weight computation inside the film accumulation will be wrong. */

    float left, right, bottom, top, near, far;
    projmat_dimensions(winmat.ptr(), &left, &right, &bottom, &top, &near, &far);
    const float2 bottom_left_with_overscan = float2(left, bottom);
    const float2 top_right_with_overscan = float2(right, top);
    const float2 render_size_with_overscan = top_right_with_overscan - bottom_left_with_overscan;

    float2 bottom_left = bottom_left_with_overscan;
    float2 top_right = top_right_with_overscan;
    float2 render_size = render_size_with_overscan;

    float overscan = inst_.camera.overscan();
    if (overscan > 0.0f) {
      /* Size of overscan on the screen. */
      const float max_size_with_overscan = math::reduce_max(render_size);
      const float max_size_original = max_size_with_overscan / (1.0f + 2.0f * overscan);
      const float overscan_size = (max_size_with_overscan - max_size_original) / 2.0f;
      /* Undo overscan to get the initial dimension of the screen. */
      bottom_left = bottom_left_with_overscan + overscan_size;
      top_right = top_right_with_overscan - overscan_size;
      /* Render target size on the screen (without overscan). */
      render_size = top_right - bottom_left;
    }

    /* Final pixel size on the screen. */
    const float2 pixel_size = render_size / float2(film.film_extent_get());

    /* Render extent in final film pixel unit. */
    const float2 render_extent = float2(film.render_extent_original_get()) /
                                 film.render_ratio_get();
    const float2 overscan_pixels = float2(film.render_overscan_get()) / film.render_ratio_get();

    const float2 render_bottom_left = bottom_left - pixel_size * overscan_pixels;
    const float2 render_top_right = render_bottom_left + pixel_size * float2(render_extent);

    if (main_view_.is_persp()) {
      winmat = math::projection::perspective(render_bottom_left.x,
                                             render_top_right.x,
                                             render_bottom_left.y,
                                             render_top_right.y,
                                             near,
                                             far);
    }
    else {
      winmat = math::projection::orthographic(render_bottom_left.x,
                                              render_top_right.x,
                                              render_bottom_left.y,
                                              render_top_right.y,
                                              near,
                                              far);
    }
  }

  /* Anti-Aliasing / Super-Sampling jitter. */
  render_jitter_ = inst_.film.pixel_jitter_get();
  if (inst_.path_tracing.enabled() &&
      (inst_.path_tracing.use_dlss_rr_get() || inst_.path_tracing.realtime_1spp()))
  {
    auto halton = [](uint32_t idx, uint32_t base) {
      float f = 1.0f;
      float r = 0.0f;
      while (idx > 0u) {
        f /= float(base);
        r += f * float(idx % base);
        idx /= base;
      }
      return r;
    };
    const uint32_t phase = (inst_.path_tracing.frame_counter_get() % 64u) + 1u;
    const int2 trace_ext = inst_.path_tracing.trace_extent_get(extent_);
    const float2 trace_jitter(halton(phase, 2u) - 0.5f, halton(phase, 3u) - 0.5f);
    render_jitter_ = trace_jitter * (float2(extent_) / float2(math::max(trace_ext, int2(1))));
  }
  float2 jitter = render_jitter_ / float2(extent_);
  /* Transform to NDC space. */
  jitter *= 2.0f;

  window_translate_m4(winmat.ptr(), winmat.ptr(), UNPACK2(jitter));
  jitter_view_.sync(viewmat, winmat);

  /* FIXME(fclem): The offset may be noticeably large and the culling might make object pop
   * out of the blurring radius. To fix this, use custom enlarged culling matrix. */
  inst_.depth_of_field.jitter_apply(winmat, viewmat);
  render_view_.sync(viewmat, winmat);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Capture View
 * \{ */

void CaptureView::render_world()
{
  ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::CaptureWorld);
  const auto update_info = inst_.sphere_probes.world_update_info_pop();
  if (!update_info.has_value()) {
    return;
  }

  View view = {"Capture.View"};
  GPU_debug_group_begin("World.Capture");
  const uint32_t previous_draw_context = inst_.pipelines.data.draw_context;

  if (update_info->do_render) {
    inst_.sphere_probes.ensure_cubemap_render_target(update_info->cube_target_extent);

    inst_.pipelines.data.draw_context |= DRAW_CONTEXT_SPHERE_PROBE_CAPTURE;
    inst_.uniform_data.pipeline.push_update();
    auto render_cubemap = [&](RayPipelineType ray_type) {
      if (assign_if_different(inst_.pipelines.data.ray_type, ray_type)) {
        inst_.uniform_data.pipeline.push_update();
      }

      for (int face : IndexRange(6)) {
        float4x4 view_m4 = cubeface_mat(face);
        float4x4 win_m4 = math::projection::perspective(-update_info->clipping_distances.x,
                                                        update_info->clipping_distances.x,
                                                        -update_info->clipping_distances.x,
                                                        update_info->clipping_distances.x,
                                                        update_info->clipping_distances.x,
                                                        update_info->clipping_distances.y);
        view.sync(view_m4, win_m4);

        combined_fb_.ensure(
            GPU_ATTACHMENT_NONE,
            GPU_ATTACHMENT_TEXTURE_CUBEFACE(inst_.sphere_probes.cubemap_tx_, face));
        GPU_framebuffer_bind(combined_fb_);
        GPU_framebuffer_clear_color(combined_fb_, double4(0.0));
        inst_.pipelines.world.render(view);
      }
    };

    if (inst_.pipelines.world.use_lightpath_node()) {
      render_cubemap(RAY_TYPE_DIFFUSE);
      inst_.sphere_probes.remap_to_octahedral_projection(
          update_info->atlas_coord, false, true, WORLD_SUN_DIFFUSE);

      render_cubemap(RAY_TYPE_GLOSSY);
      inst_.sphere_probes.remap_to_octahedral_projection(
          update_info->atlas_coord, true, false, WORLD_SUN_GLOSSY);
    }
    else {
      render_cubemap(RAY_TYPE_GLOSSY);
      inst_.sphere_probes.remap_to_octahedral_projection(
          update_info->atlas_coord, true, true, WORLD_SUN_COMBINED);
    }

    /* All volume probe that needs to composite the world probe need to be updated. */
    inst_.volume_probes.update_world_irradiance();
    inst_.light_probes.probe_cost_accumulate(
        "World Sphere Probe",
        "SPHERE_WORLD",
        1,
        1,
        6,
        update_info->cube_target_extent,
        (6.0 * double(update_info->cube_target_extent) * double(update_info->cube_target_extent)) /
            1000000.0);
  }

  inst_.sphere_probes.release_render_target();

  const bool context_changed = assign_if_different(inst_.pipelines.data.draw_context,
                                                   previous_draw_context);
  if (assign_if_different(inst_.pipelines.data.ray_type, RAY_TYPE_CAMERA) || context_changed) {
    inst_.uniform_data.pipeline.push_update();
  }

  GPU_debug_group_end();
}

void CaptureView::render_probes()
{
  ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::CaptureProbes);
  Framebuffer prepass_fb;
  View view = {"Capture.View"};
  int updated_probe_count = 0;
  int rendered_view_count = 0;
  int max_resolution = 0;
  double estimated_work = 0.0;
  int prev_extent = 0;
  const uint32_t previous_draw_context = inst_.pipelines.data.draw_context;
  while (const auto update_info = inst_.sphere_probes.probe_update_info_pop()) {
    GPU_debug_group_begin("Probe.Capture");
    updated_probe_count++;
    rendered_view_count += 6;
    max_resolution = max_ii(max_resolution, update_info->cube_target_extent);
    estimated_work += (6.0 * double(update_info->cube_target_extent) *
                       double(update_info->cube_target_extent)) /
                      1000000.0;

    inst_.sphere_probes.ensure_cubemap_render_target(update_info->cube_target_extent);
    const bool context_changed = assign_if_different(
        inst_.pipelines.data.draw_context,
        previous_draw_context | uint32_t(DRAW_CONTEXT_SPHERE_PROBE_CAPTURE));
    if (assign_if_different(inst_.pipelines.data.ray_type, RAY_TYPE_GLOSSY) ||
        prev_extent != update_info->cube_target_extent || context_changed)
    {
      /* Set correct thickness for raycast node in probe pipelines. */
      float4x4 win_m4 = math::projection::perspective(-0.1f, 0.1f, -0.1f, 0.1f, 0.1f, 10.0f);
      inst_.raytracing.thickness_parameters_setup(win_m4, int2(update_info->cube_target_extent));
      inst_.uniform_data.pipeline.push_update();
      inst_.uniform_data.raytrace.push_update();
    }
    prev_extent = update_info->cube_target_extent;

    int2 extent = int2(update_info->cube_target_extent);
    RenderBuffers &rbufs = inst_.render_buffers;
    rbufs.acquire(extent);

    const bool with_raycast = inst_.pipelines.has_raycast;
    const bool with_prepass_normal = with_raycast || inst_.lights.needs_front_light_shader() ||
                                     inst_.pipelines.deferred.uses_hardware_shadow_prepass();
    prepass_fb.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                      with_prepass_normal ? GPU_ATTACHMENT_TEXTURE(rbufs.prepass_normal_tx) :
                                            GPU_ATTACHMENT_NONE,
                      with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.object_id_tx) :
                                     GPU_ATTACHMENT_NONE,
                      GPU_ATTACHMENT_NONE /* Motion vectors not supported. */);

    rbufs.vector_tx.clear(float4(0.0f));
    if (with_raycast) {
      rbufs.object_id_tx.clear(uint4(0));
    }
    if (with_prepass_normal) {
      rbufs.prepass_normal_tx.clear(float4(0.0f));
    }

    inst_.gbuffer.acquire(extent,
                          inst_.pipelines.probe.header_layer_count(),
                          inst_.pipelines.probe.closure_layer_count(),
                          inst_.pipelines.probe.normal_layer_count());

    for (int face : IndexRange(6)) {
      float4x4 view_m4 = cubeface_mat(face);
      view_m4 = math::translate(view_m4, -update_info->probe_pos);
      float4x4 win_m4 = math::projection::perspective(-update_info->clipping_distances.x,
                                                      update_info->clipping_distances.x,
                                                      -update_info->clipping_distances.x,
                                                      update_info->clipping_distances.x,
                                                      update_info->clipping_distances.x,
                                                      update_info->clipping_distances.y);
      view.sync(view_m4, win_m4);

      /* Hand off gsplat compute workload for the capture before draws. */
      DRW_gsplat_ensure_radiance(*inst_.manager, view);

      inst_.shadows.set_view(view, extent);
      inst_.volume.set_view(view, extent);
      inst_.uniform_data.data.push_update();

      combined_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                          GPU_ATTACHMENT_TEXTURE_CUBEFACE(inst_.sphere_probes.cubemap_tx_, face));

      gbuffer_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                         GPU_ATTACHMENT_TEXTURE_CUBEFACE(inst_.sphere_probes.cubemap_tx_, face),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.header_tx.layer_view(0), 0),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.normal_tx.layer_view(0), 0),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.closure_tx.layer_view(0), 0),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.closure_tx.layer_view(1), 0));

      GPU_framebuffer_bind(combined_fb_);
      GPU_framebuffer_clear_color_depth(
          combined_fb_, double4(0.0, 0.0, 0.0, 1.0), inst_.film.depth.clear_value);
      inst_.pipelines.probe.render(view,
                                   prepass_fb,
                                   combined_fb_,
                                   gbuffer_fb_,
                                   extent,
                                   inst_.sphere_probes.cubemap_face_views_[face]);
    }

    inst_.render_buffers.release();
    inst_.gbuffer.release();
    GPU_debug_group_end();
    inst_.sphere_probes.remap_to_octahedral_projection(update_info->atlas_coord, true, false);
  }

  inst_.light_probes.probe_cost_accumulate("Sphere Probes",
                                           "SPHERE",
                                           updated_probe_count,
                                           inst_.light_probes.sphere_probe_count(),
                                           rendered_view_count,
                                           max_resolution,
                                           estimated_work);

  inst_.sphere_probes.release_render_target();

  const bool context_changed = assign_if_different(inst_.pipelines.data.draw_context,
                                                   previous_draw_context);
  if (assign_if_different(inst_.pipelines.data.ray_type, RAY_TYPE_CAMERA) || context_changed) {
    inst_.uniform_data.pipeline.push_update();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Lookdev View
 * \{ */

void LookdevView::render()
{
  if (!inst_.lookdev.use_reference_spheres_) {
    return;
  }
  ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::Lookdev);
  GPU_debug_group_begin("Lookdev");

  const float radius = inst_.lookdev.sphere_radius_;
  const float clip = inst_.camera.data_get().clip_near;
  const float4x4 win_m4 = math::projection::orthographic_infinite(
      -radius, radius, -radius, radius, clip);
  const float4x4 &view_m4 = inst_.camera.data_get().viewmat;
  view_.sync(view_m4, win_m4);

  inst_.lookdev.draw(view_);
  inst_.lookdev.display();

  GPU_debug_group_end();
}

/** \} */

}  // namespace blender::eevee
