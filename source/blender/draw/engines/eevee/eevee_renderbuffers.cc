/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * A film is a full-screen buffer (usually at output extent)
 * that will be able to accumulate sample in any distorted camera_type
 * using a pixel filter.
 *
 * Input needs to be jittered so that the filter converges to the right result.
 */

#include <cstdlib>

#include "GPU_texture.hh"

#include "DRW_render.hh"

#include "eevee_film.hh"
#include "eevee_instance.hh"
#include "eevee_pathtracing.hh"

namespace blender::eevee {

int RenderBuffers::source_layer(const int source) const
{
  switch (source) {
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_DEPTH:
      return data.filter_data.x;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_VECTOR:
      return data.filter_data.y;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_NORMAL:
      return data.normal_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_POSITION:
      return data.position_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_DIFFUSE_LIGHT:
      return data.diffuse_light_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_DIFFUSE_COLOR:
      return data.diffuse_color_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_SPECULAR_LIGHT:
      return data.specular_light_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_SPECULAR_COLOR:
      return data.specular_color_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_VOLUME_LIGHT:
      return data.volume_light_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_EMISSION:
      return data.emission_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_ENVIRONMENT:
      return data.environment_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_SHADOW:
      return data.shadow_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_AO:
      return data.ambient_occlusion_id;
    case VIEW_LAYER_NATIVE_POSTFX_SOURCE_TRANSPARENT:
      return data.transparent_id;
    default:
      return -1;
  }
}

void RenderBuffers::init()
{
  const eViewLayerEEVEEPassType enabled_passes = inst_.film.render_buffer_passes_get();

  data.color_len = 0;
  data.value_len = 0;

  auto pass_index_get = [&](eViewLayerEEVEEPassType pass_type, int dependent_passes = 0) {
    if (enabled_passes & (pass_type | dependent_passes)) {
      return pass_storage_type(pass_type) == PASS_STORAGE_COLOR ? data.color_len++ :
                                                                  data.value_len++;
    }
    return -1;
  };

  data.normal_id = pass_index_get(EEVEE_RENDER_PASS_NORMAL, EEVEE_RENDER_PASS_AO);
  data.position_id = pass_index_get(EEVEE_RENDER_PASS_POSITION);
  /* Custom lighting in the hybrid pipeline requires both passes, so the combine pass can
   * reconstruct the radiance. */
  data.diffuse_light_id = pass_index_get(EEVEE_RENDER_PASS_DIFFUSE_LIGHT,
                                         EEVEE_RENDER_PASS_DIFFUSE_COLOR);
  data.diffuse_color_id = pass_index_get(EEVEE_RENDER_PASS_DIFFUSE_COLOR,
                                         EEVEE_RENDER_PASS_DIFFUSE_LIGHT);
  data.specular_light_id = pass_index_get(EEVEE_RENDER_PASS_SPECULAR_LIGHT,
                                          EEVEE_RENDER_PASS_SPECULAR_COLOR);
  data.specular_color_id = pass_index_get(EEVEE_RENDER_PASS_SPECULAR_COLOR,
                                          EEVEE_RENDER_PASS_SPECULAR_LIGHT);
  data.volume_light_id = pass_index_get(EEVEE_RENDER_PASS_VOLUME_LIGHT);
  emission_pass_id_ = pass_index_get(EEVEE_RENDER_PASS_EMIT);
  data.emission_id = emission_pass_id_;
  data.environment_id = pass_index_get(EEVEE_RENDER_PASS_ENVIRONMENT);
  data.shadow_id = pass_index_get(EEVEE_RENDER_PASS_SHADOW);
  data.ambient_occlusion_id = pass_index_get(EEVEE_RENDER_PASS_AO);
  data.transparent_id = pass_index_get(EEVEE_RENDER_PASS_TRANSPARENT);
  data.outline_id = pass_index_get(EEVEE_RENDER_PASS_OUTLINE);
  const FilterChannelUsage &usage = inst_.filter_materials.channels;
  data.filter_light = int4(-1);
  for (int i = 0; i < 4; i++) {
    if (usage.split & (1 << i)) {
      data.filter_light[i] = data.color_len++;
    }
  }
  data.filter_data = int4(-1);
  if (usage.write & enabled_passes & EEVEE_RENDER_PASS_DEPTH) {
    data.filter_data.x = data.value_len++;
  }
  if (usage.write & enabled_passes & EEVEE_RENDER_PASS_VECTOR) {
    data.filter_data.y = data.color_len++;
  }
  data.denoising_depth_id = (enabled_passes & EEVEE_RENDER_PASS_DENOISING_DEPTH) ? 0 : -1;
  data.denoising_normal_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_NORMAL);
  data.denoising_roughness_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_ROUGHNESS);
  data.denoising_diffuse_albedo_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_DIFFUSE_ALBEDO);
  data.denoising_specular_albedo_id = pass_index_get(EEVEE_RENDER_PASS_DENOISING_SPECULAR_ALBEDO);

  data.aovs = inst_.film.aovs_info;
  if (std::getenv("BLENDER_FILTER_PROFILE")) {
    printf("FILTER_CHANNELS read=%x write=%x split=%x color=%d value=%d\n",
           usage.read, usage.write, usage.split, data.color_len, data.value_len);
  }
  data.line_aov_marker_info = int4(-1, 0, 0, 0);
}

void RenderBuffers::ExtensionMotion::begin_sample()
{
  dummy.ensure_2d(gpu::TextureFormat::UINT_32, int2(1),
                  GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  input = dummy.gpu_texture();
  history = previous.is_valid() ? previous.gpu_texture() : input;
  origin = int2(-1);
}

void RenderBuffers::ExtensionMotion::allocate(const int2 offset, const int2 size)
{
  current.ensure_2d(gpu::TextureFormat::UINT_32, size,
                    GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  current.clear(uint4(0));
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  input = current.gpu_texture();
  origin = offset;
}

void RenderBuffers::ExtensionMotion::finish_sample(const bool keep_history)
{
  if (std::getenv("BLENDER_NPR_GRAPH_STATS")) {
    const auto pixels = [](gpu::Texture *tx) -> size_t {
      return size_t(GPU_texture_width(tx)) * GPU_texture_height(tx);
    };
    fprintf(stderr, "NPR_MOTION current_bytes=%zu history_bytes=%zu reproject=%d\n",
            origin.x < 0 ? size_t(0) : 4 * pixels(input),
            history_origin.x < 0 ? size_t(0) : 4 * pixels(history), int(keep_history));
  }
  if (keep_history && origin.x >= 0) {
    Texture::swap(current, previous);
    history_origin = origin;
  }
  else {
    history_origin = int2(-1);
    previous.free();
    if (origin.x < 0) {
      current.free();
    }
  }
  input = history = dummy.gpu_texture();
  origin = int2(-1);
}

bool RenderBuffers::needs_prepass_normal() const
{
  return inst_.pipelines.needs_npr_normal || inst_.pipelines.has_raycast ||
         inst_.outline.enabled() || inst_.decals.has_draws() ||
         inst_.lights.needs_front_light_shader() ||
         inst_.pipelines.deferred.has_world_surface() ||
         inst_.pipelines.deferred.uses_hardware_shadow_prepass();
}

int RenderBuffers::acquire(int2 extent)
{
  extension_motion.begin_sample();
  const eViewLayerEEVEEPassType enabled_passes = inst_.film.render_buffer_passes_get();

  extent_ = extent;

  auto pass_extent = [&](eViewLayerEEVEEPassType pass_bit) -> int2 {
    /* Use dummy texture for disabled passes. Allows correct bindings. */
    return (enabled_passes & pass_bit) ? extent : int2(1);
  };

  eGPUTextureUsage usage_attachment_read = GPU_TEXTURE_USAGE_SHADER_READ |
                                           GPU_TEXTURE_USAGE_ATTACHMENT;

  /* Depth and combined are always needed. */
  /* Texture usage must include views from the first allocation: ensure_2d does not compare usage.
   */
  int created = depth_tx.ensure_2d(
      depth_format, extent, usage_attachment_read | GPU_TEXTURE_USAGE_FORMAT_VIEW);
  /* TODO(fclem): depth_tx should ideally be a texture from pool but we need stencil_view
   * which is currently unsupported by pool textures. */
  // depth_tx.acquire(extent, depth_format);
  combined_tx.acquire_2d(extent, color_format);

  eGPUTextureUsage usage_attachment_read_write = GPU_TEXTURE_USAGE_ATTACHMENT |
                                                 GPU_TEXTURE_USAGE_SHADER_READ |
                                                 GPU_TEXTURE_USAGE_SHADER_WRITE;

  const bool pt_on = inst_.path_tracing.enabled();
  const bool pt_reconstruct = pt_on && inst_.path_tracing.use_reconstruction();
  const int2 nrd_extent = pt_on ? inst_.path_tracing.trace_extent_get(extent) : int2(1);
  const int2 pt_output_extent = pt_reconstruct ? extent : nrd_extent;
  const int2 nrd_only_extent = (pt_on && !pt_reconstruct) ? nrd_extent : int2(1);
  /* Refractors trace raw lighting after reconstruction. Their scaled composite still
   * needs the packed normal at every trace pixel, independently of the opaque backend. */
  const bool has_refractors = pt_on && inst_.pipelines.deferred.has_refraction_layers();
  const char *sh_env = std::getenv("EEVEE_PT_NRD_SH");
  nrd_use_sh = pt_on && !pt_reconstruct && sh_env && std::atoi(sh_env) != 0 &&
               inst_.path_tracing.denoise_enabled();
  const int2 sh_extent = nrd_use_sh ? nrd_extent : int2(1);
  const int2 dlss_only_extent = pt_reconstruct ? nrd_extent : int2(1);
  const int pt_channels = inst_.scene->eevee.pathtracing_channels_initialized ?
                              inst_.scene->eevee.pathtracing_channels :
                              15;
  const bool nrd_validation_enabled =
      pt_on && !pt_reconstruct &&
      ((pt_channels & PATHTRACING_EEVEE_CHANNEL_VALIDATION) != 0 ||
       std::getenv("EEVEE_PT_NRD_VALIDATE") != nullptr);
  const int2 nrd_validation_extent = nrd_validation_enabled ? nrd_extent : int2(1);
  nrd_normal_roughness_tx.acquire_2d(
      has_refractors ? nrd_extent : nrd_only_extent,
      nrd_normal_roughness_format,
      usage_attachment_read_write);
  dlss_normal_roughness_tx.acquire_2d(
      dlss_only_extent, color_format, usage_attachment_read_write);
  nrd_viewz_tx.acquire_2d(nrd_extent, nrd_viewz_format, usage_attachment_read_write);
  nrd_diffuse_tx.acquire_2d(nrd_extent, color_format, usage_attachment_read_write);
  nrd_specular_tx.acquire_2d(nrd_extent, color_format, usage_attachment_read_write);
  nrd_motion_tx.acquire_2d(nrd_extent, color_format, usage_attachment_read_write);
  nrd_output_tx.acquire_2d(pt_output_extent, color_format, usage_attachment_read_write);
  nrd_output_specular_tx.acquire_2d(nrd_only_extent, color_format, usage_attachment_read_write);
  nrd_diffuse_sh1_tx.acquire_2d(
      pt_reconstruct ? dlss_only_extent : sh_extent,
      pt_reconstruct ? float_format : color_format,
      usage_attachment_read_write);
  nrd_specular_sh1_tx.acquire_2d(
      pt_reconstruct ? dlss_only_extent : sh_extent,
      pt_reconstruct ? float_format : color_format,
      usage_attachment_read_write);
  nrd_output_diffuse_sh1_tx.acquire_2d(sh_extent, color_format, usage_attachment_read_write);
  nrd_output_specular_sh1_tx.acquire_2d(sh_extent, color_format, usage_attachment_read_write);
  nrd_validation_tx.acquire_2d(
      nrd_validation_extent, nrd_validation_format, usage_attachment_read_write);
  nrd_direct_tx.acquire_2d(nrd_extent, color_format, usage_attachment_read_write);
  /* Keep the descriptor layout fixed. The PT shader skips every component store on ordinary
   * materials, so only valid placeholder descriptors are needed there. */
  const bool alloc_pt_comp = inst_.pipelines.needs_pt_components ||
                             inst_.sampling.is_decoupled_coverage_active();
  const int2 component_extent = alloc_pt_comp ? nrd_extent : int2(1);
  nrd_direct_diffuse_tx.acquire_2d(component_extent, color_format, usage_attachment_read_write);
  nrd_direct_specular_tx.acquire_2d(component_extent, color_format, usage_attachment_read_write);
  /* Shared REBLUR already owns both indirect signals. Raw refractors, explicit RR, and
   * decoupled-coverage sparse fallback still require linear, camera-space samples. */
  const int2 indirect_extent = (inst_.path_tracing.use_shared_lighting() && !has_refractors &&
                                !inst_.sampling.is_decoupled_coverage_active()) ?
                                   int2(1) :
                                   component_extent;
  nrd_indirect_diffuse_tx.acquire_2d(indirect_extent, color_format, usage_attachment_read_write);
  nrd_indirect_specular_tx.acquire_2d(indirect_extent, color_format, usage_attachment_read_write);
  pt_components_tx.ensure_2d_array(gpu::TextureFormat::UINT_32_32_32_32,
                                   alloc_pt_comp ? extent : int2(1),
                                   2,
                                   GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  nrd_shadow_tx.acquire_2d(nrd_extent, float_format, usage_attachment_read_write);
  nrd_shadow_output_tx.acquire_2d(
      nrd_only_extent, gpu::TextureFormat::UNORM_8, usage_attachment_read_write);

  /* TODO(fclem): Make vector pass allocation optional if no TAA or motion blur is needed. */
  vector_tx.acquire_2d(extent, vector_tx_format(), usage_attachment_read_write);
  const bool use_prepass_normal = needs_prepass_normal();
  if (inst_.pipelines.has_raycast) {
    raycast_depth_tx.acquire_2d(extent, depth_format, usage_attachment_read);
    object_id_tx.acquire_2d(extent, object_id_format, usage_attachment_read);
  }
  else {
    /* Still acquire them, since the passes can't conditionally bind textures. */
    raycast_depth_tx.acquire_2d(int2(1), depth_format, GPU_TEXTURE_USAGE_SHADER_READ);
    object_id_tx.acquire_2d(int2(1), object_id_format, GPU_TEXTURE_USAGE_SHADER_READ);
  }
  if (use_prepass_normal) {
    prepass_normal_tx.acquire_2d(extent, prepass_normal_format, usage_attachment_read);
  }
  else {
    prepass_normal_tx.acquire_2d(int2(1), prepass_normal_format, GPU_TEXTURE_USAGE_SHADER_READ);
  }
  raycast_use_prepass();
  if (inst_.raytracing.use_hardware_shadows() || inst_.pipelines.needs_prepass_instance_id()) {
    const bool needed = inst_.pipelines.needs_prepass_instance_id();
    hwrt_receiver_id_tx.acquire_2d(needed ? extent : int2(1),
                                    inst_.pipelines.has_hardware_receiver_depth ?
                                        gpu::TextureFormat::UINT_32_32 : gpu::TextureFormat::UINT_32,
                                    usage_attachment_read);
    hwrt_receiver_id_tx.clear(uint4(0xFFFFFFFFu, 0u, 0u, 0u));
  }

  const bool do_motion_vectors_swizzle = vector_tx_format() == gpu::TextureFormat::SFLOAT_16_16;
  if (do_motion_vectors_swizzle) {
    /* Change texture swizzling to avoid complexity in shaders. */
    GPU_texture_swizzle_set(vector_tx, "rgrg");
  }

  int color_len = data.color_len + data.aovs.color_len +
                  inst_.native_postfx_outputs.color_len_get();
  int value_len = data.value_len + data.aovs.value_len +
                  inst_.native_postfx_outputs.value_len_get();
  data.line_aov_marker_info.x = inst_.geometry_lines.uses_aov() ? color_len : -1;
  for (int i = 0; i < AOV_MAX; i++) {
    int &marker = data.line_aov_marker_layers[i / 4][i % 4];
    marker = -1;
    if (i < data.aovs.color_len + data.aovs.value_len &&
        inst_.geometry_lines.uses_aov(data.aovs.hash[i / 4][i % 4], i >= data.aovs.color_len))
    {
      marker = color_len;
      color_len += 2;
    }
  }

  data.emission_id = emission_pass_id_;
  if (data.emission_id < 0 && inst_.pipelines.needs_npr_emission) {
    data.emission_id = color_len++;
  }

  /* Surface capture layers are addressed from the end, independently of AOV ordering. */
  color_len += inst_.pipelines.deferred.local_surface_layers();
  created += rp_color_tx.ensure_2d_array(color_format,
                                         (color_len > 0) ? extent : int2(1),
                                         math::max(1, color_len),
                                         usage_attachment_read_write);
  created += rp_value_tx.ensure_2d_array(float_format,
                                         (value_len > 0) ? extent : int2(1),
                                         math::max(1, value_len),
                                         usage_attachment_read_write);
  if (data.line_aov_marker_info.x >= 0) {
    /* Only requested by a live brush AOV field. Zero is an unwritten marker,
     * independent of the AOV's numerical value. Clear every sample. */
    rp_color_tx.clear(float4(0));
  }
  /* acquire() follows the main-view uniform upload; publish the current optional
   * marker layout before any Deferred surface shader writes an AOV. */
  inst_.uniform_data.data.push_update();

  const gpu::TextureFormat cryptomatte_format = gpu::TextureFormat::SFLOAT_32_32_32_32;
  cryptomatte_tx.acquire_2d(pass_extent(EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT |
                                        EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET |
                                        EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL),
                            cryptomatte_format,
                            GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);

  const eGPUTextureUsage outline_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                         GPU_TEXTURE_USAGE_SHADER_WRITE;
  const bool use_outline_buffers = inst_.scene->eevee.use_outline != 0;
  const int2 outline_extent = use_outline_buffers ? extent : int2(1);
  outline_color_tx.acquire_2d(
      outline_extent, gpu::TextureFormat::SFLOAT_16_16_16_16, outline_usage);
  /* Keep source data in one image binding: the optional third layer holds source and receiver
   * instance IDs. This also works on backends limited to the existing eight image slots. */
  outline_info_tx.acquire_2d_array(
      outline_extent,
      use_outline_buffers && inst_.scene->eevee.outline_surface_identity == 1 ? 3 : 2,
      gpu::TextureFormat::UINT_32_32_32_32,
      outline_usage);
  outline_color_tx.clear(float4(0.0f));
  outline_info_tx.clear(uint4(0u));
  return created;
}

void RenderBuffers::release()
{
  /* These pooled textures stay alive after release(), so detach them before returning them to the
   * pool. Otherwise the persistent framebuffer can retain stale attachments across views. */
  if (raycast_fb_configured_) {
    raycast_fb_.ensure();
    raycast_fb_configured_ = false;
  }

  /* Persistent depth owns stencil views and is reused by the next acquire(). */
  combined_tx.release();
  nrd_normal_roughness_tx.release();
  dlss_normal_roughness_tx.release();
  nrd_viewz_tx.release();
  nrd_diffuse_tx.release();
  nrd_specular_tx.release();
  nrd_motion_tx.release();
  nrd_output_tx.release();
  nrd_output_specular_tx.release();
  nrd_diffuse_sh1_tx.release();
  nrd_specular_sh1_tx.release();
  nrd_output_diffuse_sh1_tx.release();
  nrd_output_specular_sh1_tx.release();
  nrd_validation_tx.release();
  nrd_direct_tx.release();
  nrd_direct_diffuse_tx.release();
  nrd_direct_specular_tx.release();
  nrd_indirect_diffuse_tx.release();
  nrd_indirect_specular_tx.release();
  nrd_shadow_tx.release();
  nrd_shadow_output_tx.release();
  stencil_value_tx.release();
  stencil_surface_value_tx.release();
  stencil_surface_depth_tx.release();

  const bool do_motion_vectors_swizzle = vector_tx_format() == gpu::TextureFormat::SFLOAT_16_16;
  if (do_motion_vectors_swizzle) {
    /* Reset swizzle since this texture might be reused in other places. */
    GPU_texture_swizzle_set(vector_tx, "rgba");
  }
  vector_tx.release();
  raycast_depth_tx.release();
  raycast_normal_snapshot_tx_.release();
  raycast_object_id_snapshot_tx_.release();
  object_id_tx.release();
  hwrt_receiver_id_tx.release();
  prepass_normal_tx.release();

  cryptomatte_tx.release();
  outline_color_tx.release();
  outline_info_tx.release();
}

void RenderBuffers::raycast_use_prepass()
{
  raycast_normal_tx = prepass_normal_tx.gpu_texture();
  raycast_object_id_tx = object_id_tx.gpu_texture();
}

void RenderBuffers::raycast_snapshot_prepass()
{
  constexpr eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
  raycast_normal_snapshot_tx_.acquire_2d(extent_, prepass_normal_format, usage);
  raycast_object_id_snapshot_tx_.acquire_2d(extent_, object_id_format, usage);
  GPU_texture_copy(raycast_normal_snapshot_tx_, prepass_normal_tx);
  GPU_texture_copy(raycast_object_id_snapshot_tx_, object_id_tx);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
  raycast_normal_tx = raycast_normal_snapshot_tx_.gpu_texture();
  raycast_object_id_tx = raycast_object_id_snapshot_tx_.gpu_texture();
}

gpu::FrameBuffer *RenderBuffers::raycast_mesh_framebuffer()
{
  if (raycast_normal_tx == prepass_normal_tx.gpu_texture()) {
    return nullptr;
  }
  raycast_fb_.ensure(GPU_ATTACHMENT_TEXTURE(raycast_depth_tx),
                     GPU_ATTACHMENT_TEXTURE(raycast_normal_snapshot_tx_),
                     GPU_ATTACHMENT_TEXTURE(raycast_object_id_snapshot_tx_));
  raycast_fb_configured_ = true;
  return raycast_fb_;
}

gpu::TextureFormat RenderBuffers::vector_tx_format()
{
  if (inst_.is_dlss_guide_render) {
    return gpu::TextureFormat::SFLOAT_16_16;
  }
  const eViewLayerEEVEEPassType enabled_passes = inst_.film.render_buffer_passes_get();
  bool do_full_vector_render_pass = ((enabled_passes & EEVEE_RENDER_PASS_VECTOR) ||
                                     inst_.motion_blur.postfx_enabled()) &&
                                    !inst_.is_viewport();

  /* Only RG16F (`motion.prev`) for the viewport. */
  return do_full_vector_render_pass ? gpu::TextureFormat::SFLOAT_16_16_16_16 :
                                      gpu::TextureFormat::SFLOAT_16_16;
}

}  // namespace blender::eevee
