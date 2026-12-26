/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_dlss5.hh"

#include "BKE_scene_runtime.hh"
#include "DEG_depsgraph_query.hh"
#include "BLI_string.hh"
#include "BLI_fileops.hh"
#include "BLI_string.hh"
#include "CLG_log.h"
#include "DRW_engine.hh"
#include "MEM_guardedalloc.h"

#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include "DNA_object_types.h"
#include "RE_engine.h"
#include "RE_pipeline.h"
#include "render_types.h"

#include "GPU_context.hh"
#include "GPU_texture.hh"

#include "eevee_shader.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

Dlss5Module::Dlss5Module(Instance &inst)
    : inst_(inst), d3d12_session_(std::make_unique<Dlss5D3D12Session>())
{
}

Dlss5Module::~Dlss5Module() = default;

void Dlss5Module::init()
{
  const bool enabled = inst_.scene->eevee.dlss5_mode == SCE_EEVEE_DLSSNR &&
                       inst_.scene->eevee.dlss5_intensity != 0.0f;
  if (enabled_ && !enabled) {
    /* Retire external GPU work before releasing the feature and shared images. The process-wide
     * NGX runtime stays warm, and untrackable submissions retain their existing safety policy. */
    d3d12_session_->reset();
    scene_linear_output_tx_.free();
    invalidate();
    offline_configured_ = false;
    active_reported_ = false;
    failure_reported_ = false;
  }
  enabled_ = enabled;
}

bool Dlss5Module::prepare_display_color(gpu::Texture *source, gpu::Texture *destination)
{
  gpu::Shader *shader = inst_.shaders.static_shader_get(DLSS5_COLOR_CONVERT);
  if (shader == nullptr || source == nullptr || destination == nullptr) {
    return false;
  }

  display_color_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(destination));
  color_convert_ps_.init();
  color_convert_ps_.state_set(DRW_STATE_WRITE_COLOR);
  color_convert_ps_.framebuffer_set(&display_color_fb_);
  color_convert_ps_.shader_set(shader);
  color_convert_ps_.bind_texture("color_tx", &source);
  color_convert_ps_.push_constant("inverse", color_convert_inverse_);
  color_convert_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  inst_.manager->submit(color_convert_ps_);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_FRAMEBUFFER);
  return true;
}

bool Dlss5Module::reconstruct_scene_linear(gpu::Texture *source,
                                           gpu::Texture *input,
                                           gpu::Texture *original,
                                           gpu::Texture *destination,
                                           const float intensity,
                                           gpu::Texture *mask)
{
  gpu::Shader *shader = inst_.shaders.static_shader_get(DLSS5_HDR_RECONSTRUCT);
  if (shader == nullptr || source == nullptr || input == nullptr || original == nullptr ||
      destination == nullptr)
  {
    return false;
  }

  hdr_reconstruct_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(destination));
  hdr_reconstruct_ps_.init();
  hdr_reconstruct_ps_.state_set(DRW_STATE_WRITE_COLOR);
  hdr_reconstruct_ps_.framebuffer_set(&hdr_reconstruct_fb_);
  hdr_reconstruct_ps_.shader_set(shader);
  hdr_reconstruct_ps_.bind_texture("color_tx", &source);
  hdr_reconstruct_ps_.bind_texture("source_tx", &input);
  hdr_reconstruct_ps_.bind_texture("original_tx", &original);
  hdr_reconstruct_ps_.push_constant("resolve_intensity", intensity);
  hdr_reconstruct_ps_.bind_texture("mask_tx", mask ? mask : original);
  hdr_reconstruct_ps_.push_constant("use_mask", mask != nullptr);
  hdr_reconstruct_ps_.push_constant("invert_mask", inst_.scene->eevee.dlss5_mask_invert != 0);
  hdr_reconstruct_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  inst_.manager->submit(hdr_reconstruct_ps_);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_FRAMEBUFFER);
  return true;
}

bool Dlss5Module::prepare_velocity(const Dlss5FrameInputs &inputs,
                                   gpu::Texture *destination,
                                   draw::View &view,
                                   VelocityModule &velocity)
{
  gpu::Texture *source = inputs.velocity;
  gpu::Texture *depth = inputs.depth;
  gpu::Shader *shader = inst_.shaders.static_shader_get(DLSS5_VELOCITY_CONVERT);
  if (shader == nullptr || source == nullptr || destination == nullptr) {
    return false;
  }

  velocity_convert_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(destination));
  velocity_convert_ps_.init();
  velocity_convert_ps_.state_set(DRW_STATE_WRITE_COLOR);
  velocity_convert_ps_.framebuffer_set(&velocity_convert_fb_);
  velocity_convert_ps_.shader_set(shader);
  const GPUSamplerState no_filter = GPUSamplerState::default_sampler();
  velocity_convert_ps_.bind_texture("velocity_tx", &source, no_filter);
  velocity_convert_ps_.bind_texture("depth_tx", &depth, no_filter);
  velocity.bind_resources(velocity_convert_ps_);
  velocity_convert_ps_.push_constant("guide_overscan", inputs.guide_overscan);
  velocity_convert_ps_.push_constant("guide_scale", inputs.guide_scale);
  velocity_convert_ps_.push_constant("guide_ratio", inputs.guide_ratio);
  /* EEVEE already resolves previous-current UV displacement: NGX's backward pixel motion. */
  velocity_convert_ps_.push_constant("motion_sign", 1.0f);
  velocity_convert_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  inst_.manager->submit(velocity_convert_ps_, view);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_FRAMEBUFFER);
  return true;
}

void Dlss5Module::publish_status(const bool viewport, const char *status)
{
  Scene *scene = DEG_get_original(inst_.scene);
  if (scene != nullptr && scene->runtime != nullptr) {
    scene->runtime->eevee_performance.dlss5_status_publish(viewport, status);
  }
}

Dlss5NRSettings Dlss5Module::settings_get() const
{
  return {
      inst_.scene->eevee.dlss5_intensity,
      inst_.scene->eevee.dlss5_local_tone_strength,
      inst_.scene->eevee.dlss5_local_structure_strength,
      inst_.scene->eevee.dlss5_skin_structure_strength,
      inst_.scene->eevee.dlss5_use_auto_mask != 0,
      inst_.scene->eevee.dlss5_ui_correction != 0,
      int(inst_.scene->eevee.dlss5_style),
  };
}

bool Dlss5Module::prepare_session(const Dlss5FrameInputs &inputs)
{
  const Dlss5NRSettings settings = settings_get();

  if (inst_.dlss5_settings_changed() ||
      (retry_blocked_ &&
       (retry_input_extent_ != inputs.input_extent || retry_output_extent_ != inputs.output_extent)))
  {
    retry_blocked_ = false;
    failure_reported_ = false;
    d3d12_session_->retry_initialization();
  }
  if (retry_blocked_) {
    return false;
  }

  if (!inputs.is_viewport && !offline_configured_) {
    Dlss5OfflineFrame frame;
    frame.sequence = inst_.render ? inst_.render->re->animation_sequence_id : 0;
    frame.scene = DEG_get_original(inst_.scene)->id.session_uid;
    frame.camera = inst_.camera_orig_object ? inst_.camera_orig_object->id.session_uid : 0;
    frame.layer = inst_.view_layer->name;
    frame.view = inst_.render ? RE_GetActiveRenderView(inst_.render->re) : "";
    frame.frame = inst_.render ? inst_.render->re->r.cfra : inst_.scene->r.cfra;
    frame.camera_type = int(inst_.camera.data_get().type);
    frame.settings = settings;
    std::ostringstream signature;
    signature << inputs.input_extent.x << ',' << inputs.input_extent.y << ','
              << inst_.film.film_offset_get().x << ',' << inst_.film.film_offset_get().y << ','
              << inst_.scene->eevee.dlss5_mask_aov << ',' << inst_.scene->eevee.dlss5_mask_invert
              << ',' << inputs.exposure_scale;
    frame.signature = signature.str();
    force_history_reset_ = !d3d12_session_->begin_offline_frame(frame);
    offline_configured_ = true;
  }

  if (!d3d12_session_->ensure_resources(inputs.input_extent,
                                        inputs.output_extent,
                                        inputs.output_extent,
                                        settings,
                                        false,
                                        inputs.depth_is_reverse_z))
  {
    retry_blocked_ = true;
    retry_input_extent_ = inputs.input_extent;
    retry_output_extent_ = inputs.output_extent;
    publish_status(inputs.is_viewport, d3d12_session_->status());
    if (!failure_reported_) {
      CLOG_WARN(&Instance::log, "DLSS5 disabled until settings change: %s",
                d3d12_session_->status());
      failure_reported_ = true;
    }
    return false;
  }
  return true;
}

gpu::Texture *Dlss5Module::process(const Dlss5FrameInputs &inputs,
                                   draw::View &view,
                                   VelocityModule &velocity)
{
  last_display_texture_ = nullptr;
  if (inst_.scene == nullptr || inst_.scene->eevee.dlss5_mode != SCE_EEVEE_DLSSNR ||
      inst_.scene->eevee.dlss5_intensity == 0.0f)
  {
    retry_blocked_ = false;
    force_history_reset_ = true;
    return inputs.color;
  }

  if (!reported_) {
    CLOG_INFO(&Instance::log,
              "DLSS5 adapter: backend=%s input=%dx%d output=%dx%d viewport=%d",
              GPU_backend_get_name(),
              inputs.input_extent.x,
              inputs.input_extent.y,
              inputs.output_extent.x,
              inputs.output_extent.y,
              inputs.is_viewport);
    CLOG_INFO(&Instance::log,
              "DLSS5 contract: color=%s depth=%s velocity=%s color_scene_linear=%d "
              "depth_reverse_z=%d velocity_packed=%d velocity_pixel_space=%d exposure_scale=%f",
              GPU_texture_format_name(GPU_texture_format(inputs.color)),
              GPU_texture_format_name(GPU_texture_format(inputs.depth)),
              GPU_texture_format_name(GPU_texture_format(inputs.velocity)),
              inputs.color_is_scene_linear,
              inputs.depth_is_reverse_z,
              inputs.velocity_is_packed,
              inputs.velocity_is_pixel_space,
              inputs.exposure_scale);
    reported_ = true;
  }

  if (!inputs.mask_valid) {
    force_history_reset_ = true;
    publish_status(inputs.is_viewport, "Bypassed: mask AOV missing, invalid or not Value");
    return inputs.color;
  }

  if (GPU_backend_get_type() != GPU_BACKEND_VULKAN) {
    publish_status(inputs.is_viewport, "Unavailable: Vulkan backend required");
    static bool logged_backend_skip = false;
    if (!logged_backend_skip) {
      logged_backend_skip = true;
      CLOG_WARN(&Instance::log,
                "DLSS5 skipped: backend=%s (need Vulkan and restart)",
                GPU_backend_get_name());
    }
    return inputs.color;
  }
  if (inst_.scene == nullptr || inst_.scene->eevee.dlss5_mode != SCE_EEVEE_DLSSNR) {
    retry_blocked_ = false;
    active_reported_ = false;
    failure_reported_ = false;
    return inputs.color;
  }
  if (inputs.color == nullptr || inputs.base_color == nullptr || inputs.depth == nullptr ||
      inputs.velocity == nullptr ||
      inputs.input_extent != inputs.output_extent)
  {
    return inputs.color;
  }
  if (!dlss5_extent_supported(inputs.input_extent)) {
    force_history_reset_ = true;
    publish_status(inputs.is_viewport,
                   "Bypassed: DLSSNR needs edges >= 32px and at least one edge > 64px");
    return inputs.color;
  }
  const int2 guide_extent = inputs.guide_extent.x > 0 && inputs.guide_extent.y > 0 ?
                                inputs.guide_extent :
                                int2(GPU_texture_width(inputs.depth), GPU_texture_height(inputs.depth));
  if (guide_extent.x < 32 || guide_extent.y < 32) {
    return inputs.color;
  }
  const Dlss5NRSettings settings = settings_get();
  if (!prepare_session(inputs)) {
    return inputs.color;
  }

  scene_linear_output_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16,
      inputs.output_extent,
      GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT);
  if (scene_linear_output_tx_.gpu_texture() == nullptr) {
    CLOG_WARN(&Instance::log, "DLSS5 scene-linear output texture is unavailable");
    return inputs.color;
  }

  if (inputs.color_is_scene_linear) {
    color_convert_inverse_ = false;
    if (!prepare_display_color(inputs.color, d3d12_session_->color_texture()))
    {
      CLOG_WARN(&Instance::log, "DLSS5 scene-linear to display color conversion is unavailable");
      return inputs.color;
    }
  }

  gpu::Shader *depth_shader = inst_.shaders.static_shader_get(DLSS5_DEPTH_CONVERT);
  if (depth_shader == nullptr) {
    publish_status(inputs.is_viewport, "Unavailable: depth conversion shader failed");
    CLOG_WARN(&Instance::log, "DLSS5 depth conversion shader is unavailable");
    return inputs.color;
  }

  gpu::Texture *depth_input = inputs.depth;
  depth_convert_fb_.ensure(GPU_ATTACHMENT_NONE,
                           GPU_ATTACHMENT_TEXTURE(d3d12_session_->depth_texture()));
  depth_convert_ps_.init();
  depth_convert_ps_.state_set(DRW_STATE_WRITE_COLOR);
  depth_convert_ps_.framebuffer_set(&depth_convert_fb_);
  depth_convert_ps_.shader_set(depth_shader);
  depth_convert_ps_.bind_texture("depth_tx", &depth_input);
  depth_convert_ps_.push_constant("guide_overscan", inputs.guide_overscan);
  depth_convert_ps_.push_constant("guide_scale", inputs.guide_scale);
  depth_convert_ps_.push_constant("guide_ratio", inputs.guide_ratio);
  depth_convert_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  inst_.manager->submit(depth_convert_ps_);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_FRAMEBUFFER);

  if (!prepare_velocity(inputs, d3d12_session_->velocity_texture(), view, velocity)) {
    publish_status(inputs.is_viewport, "Unavailable: motion conversion shader failed");
    CLOG_WARN(&Instance::log, "DLSS5 velocity conversion is unavailable");
    return inputs.color;
  }

  /* Isolated integration tests can compare the exact inputs across process lifetimes. */
  if (!inputs.is_viewport) {
    if (const char *directory = std::getenv("BLENDER_DLSS_NR_DUMP_INPUTS")) {
      struct InputDump {
        const char *name;
        gpu::Texture *texture;
        int channels;
      };
      const InputDump dumps[] = {{"color", d3d12_session_->color_texture(), 4},
                                 {"depth", d3d12_session_->depth_texture(), 1},
                                 {"motion", d3d12_session_->velocity_texture(), 2}};
      for (const InputDump &dump : dumps) {
        const std::string path = std::string(directory) + "/" +
                                 std::to_string(inst_.scene->r.cfra) + "_" + dump.name + ".f32";
        void *pixels = GPU_texture_read(dump.texture, GPU_DATA_FLOAT, 0);
        if (pixels) {
          if (FILE *file = BLI_fopen(path.c_str(), "wb")) {
            std::fwrite(pixels,
                        sizeof(float),
                        size_t(GPU_texture_width(dump.texture)) *
                            GPU_texture_height(dump.texture) * dump.channels,
                        file);
            std::fclose(file);
          }
          MEM_delete_void(pixels);
        }
      }
    }
  }

  const Dlss5D3D12Frame frame = {
      d3d12_session_->color_texture(),
      d3d12_session_->depth_texture(),
      d3d12_session_->velocity_texture(),
      inputs.input_extent,
      inputs.output_extent,
      inputs.output_extent,
      inputs.jitter,
      inputs.reset_history || force_history_reset_ ||
          (!inputs.is_viewport && std::getenv("BLENDER_DLSS_NR_FORCE_RESET")),
      false,
      inputs.depth_is_reverse_z,
      true,
      inputs.exposure_scale,
      settings,
  };
  if (!d3d12_session_->copy_inputs_and_evaluate(
          frame, !inputs.color_is_scene_linear, false))
  {
    publish_status(inputs.is_viewport, d3d12_session_->status());
    if (!failure_reported_) {
      CLOG_WARN(&Instance::log, "DLSS5 evaluate skipped: %s", d3d12_session_->status());
      failure_reported_ = true;
    }
    /* Never FreeLibrary here. OptiScaler keeps NGX loaded; unloading 165MB per
     * failed viewport sample is what made enable feel like a hang. */
    return inputs.color;
  }

  if (!active_reported_) {
    CLOG_INFO(&Instance::log,
              "DLSS5 active: target=%s input=%dx%d output=%dx%d",
              inputs.is_viewport ? "viewport" : "render",
              inputs.input_extent.x,
              inputs.input_extent.y,
              inputs.output_extent.x,
              inputs.output_extent.y);
    active_reported_ = true;
  }
  retry_blocked_ = false;
  failure_reported_ = false;
  /* Order the shared output on the Vulkan queue without a host fence wait. */
  if (!d3d12_session_->wait_for_output()) {
    return inputs.color;
  }
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  if (!reconstruct_scene_linear(d3d12_session_->output_texture(),
                                d3d12_session_->color_texture(),
                                inputs.base_color,
                                scene_linear_output_tx_.gpu_texture(),
                                1.0f,
                                inputs.mask))
  {
    CLOG_WARN(&Instance::log, "DLSS5 HDR-preserving output reconstruction is unavailable");
    return inputs.color;
  }
  last_display_texture_ = scene_linear_output_tx_.gpu_texture();
  force_history_reset_ = false;
  const double gpu_ms = d3d12_session_->gpu_time_ms();
  char status[160];
  if (gpu_ms >= 0.0) {
    SNPRINTF(status,
             "Active %dx%d -> %dx%d | recent NR GPU %.2f ms",
             inputs.input_extent.x,
             inputs.input_extent.y,
             inputs.output_extent.x,
             inputs.output_extent.y,
             gpu_ms);
  }
  else {
    SNPRINTF(status, "Active %dx%d | GPU timing pending", inputs.output_extent.x,
             inputs.output_extent.y);
  }
  publish_status(inputs.is_viewport, status);
  return last_display_texture_;
}

void Dlss5Module::render_final()
{
  if (inst_.is_viewport() || inst_.is_dlss_guide_render ||
      inst_.scene->eevee.dlss5_mode != SCE_EEVEE_DLSSNR ||
      inst_.scene->eevee.dlss5_intensity == 0.0f || GPU_backend_get_type() != GPU_BACKEND_VULKAN)
  {
    return;
  }
  last_display_texture_ = nullptr;
  const int2 output_extent = inst_.film.film_extent_get();
  if (!dlss5_extent_supported(output_extent)) {
    publish_status(false, "Bypassed: DLSSNR needs edges >= 32px and at least one edge > 64px");
    return;
  }
  if (!inst_.film.dlss_mask_valid()) {
    publish_status(false, "Bypassed: mask AOV missing, invalid or not Value");
    return;
  }
  Dlss5FrameInputs preflight;
  preflight.input_extent = preflight.output_extent = output_extent;
  preflight.exposure_scale = exp2f(inst_.scene->view_settings.exposure);
  if (!prepare_session(preflight)) {
    return;
  }
  /* The main Film is already resolved. Sync a depth/velocity-only instance at output-frame
   * time, independent of the last shutter/lens sample. Do not change camera/scene settings. */
  auto guide = std::make_unique<Instance>();
  guide->is_dlss_guide_render = true;
  const int2 offset = inst_.film.film_offset_get();
  const int2 extent = inst_.film.film_extent_get();
  rcti rect{offset.x, offset.x + extent.x, offset.y, offset.y + extent.y};
  guide->init(inst_.film.display_extent_get(),
              &rect,
              &rect,
              inst_.render,
              inst_.depsgraph,
              inst_.camera_orig_object,
              inst_.render_layer);
  auto guides_ready = [&]() {
    if (!guide->render_is_ready() || std::getenv("BLENDER_DLSS_NR_TEST_GUIDE_FAILURE")) {
      force_history_reset_ = true;
      publish_status(false, "Bypassed: NR guide initialization failed");
      CLOG_WARN(&Instance::log, "DLSSNR guides unavailable: %s", guide->info_get());
      return false;
    }
    return true;
  };
  if (!guides_ready()) {
    return;
  }
  CLOG_INFO(&Instance::log, "DLSS_GUIDE begin frame=%d", inst_.scene->r.cfra);
  guide->render_sync();
  while (guide->materials.queued_shaders_count > 0 || guide->materials.queued_textures_count > 0) {
    guide->wait_for_material_passes();
    guide->render_sync();
  }
  if (RE_engine_test_break(inst_.render)) {
    publish_status(false, "Bypassed: render cancelled during NR guide preparation");
    return;
  }
  if (!guides_ready()) {
    return;
  }
  auto check_guide_hardware_error = [&]() {
    if (guide->raytracing.hardware_shadow_error().empty()) {
      return true;
    }
    DRW_submission_end();
    force_history_reset_ = true;
    publish_status(false, "Bypassed: NR guide hardware scene unavailable");
    CLOG_WARN(&Instance::log, "DLSSNR guides unavailable: %s", guide->info_get());
    return false;
  };
  DRW_submission_start();
  guide->sampling.step();
  guide->uniform_data.push_update();
  guide->raytracing.prepare_hardware_material_scene();
  if (!check_guide_hardware_error()) {
    return;
  }
  guide->render_textures.render();
  if (!check_guide_hardware_error()) {
    return;
  }
  guide->main_view.render_dlss_guides(inst_.film);
  if (!check_guide_hardware_error()) {
    return;
  }
  DRW_submission_end();
}

void Dlss5Module::warmup()
{
  d3d12_session_->warmup();
}

void Dlss5Module::render_readback_complete()
{
  if (last_display_texture_) {
    d3d12_session_->complete_offline_frame();
  }
  if (display_texture() == nullptr) {
    return;
  }
  char status[160];
  const double gpu_ms = d3d12_session_->gpu_time_ms();
  const int width = GPU_texture_width(last_display_texture_);
  const int height = GPU_texture_height(last_display_texture_);
  if (gpu_ms >= 0.0) {
    SNPRINTF(
        status, "Completed %dx%d -> %dx%d | NR GPU %.2f ms", width, height, width, height, gpu_ms);
  }
  else {
    SNPRINTF(status, "%s", "Completed | GPU timing unavailable");
  }
  publish_status(false, status);
}

gpu::Texture *Dlss5Module::display_texture() const
{
  if (inst_.scene == nullptr || inst_.scene->eevee.dlss5_mode != SCE_EEVEE_DLSSNR ||
      inst_.scene->eevee.dlss5_intensity == 0.0f)
  {
    return nullptr;
  }
  return last_display_texture_;
}

bool Dlss5Module::available() const
{
  return d3d12_session_->available();
}

const char *Dlss5Module::status() const
{
  return d3d12_session_->status();
}

}  // namespace blender::eevee
