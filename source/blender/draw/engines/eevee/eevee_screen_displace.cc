/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_instance.hh"
#include "eevee_pipeline.hh"

namespace blender::eevee {

void DeferredLayer::resolve_screen_displace(int2 extent, gpu::Texture *field, gpu::Texture *snapshot)
{
  ScopedTelemetrySample sample(inst_.telemetry, TelemetryStageId::ScreenDisplace);
  RenderBuffers &buffers = inst_.render_buffers;
  /* The NPR material pass has finished reading its input. Reuse that allocation for an immutable
   * post-NPR source, including background and transmittance, before writing Combined in place. */
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE);
  GPU_texture_copy(snapshot, buffers.combined_tx);

  TextureFromPool warped_tx = {"NPR Screen Displace Warped"};
  const eGPUTextureUsage warped_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                       GPU_TEXTURE_USAGE_SHADER_WRITE |
                                       GPU_TEXTURE_USAGE_ATOMIC;
  warped_tx.acquire_2d(extent, gpu::TextureFormat::UINT_32, warped_usage);
  warped_tx.clear(uint4(0u));

  const int2 tiles = math::divide_ceil(extent, int2(16));

  PassSimple pass("Screen Displace");
  pass.init();
  pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS |
               GPU_BARRIER_TEXTURE_UPDATE);
  pass.shader_set(inst_.shaders.static_shader_get(SCREEN_DISPLACE_SCATTER));
  pass.bind_texture("displacement_tx", field);
  pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
  pass.bind_texture("depth_tx", &buffers.depth_tx);
  pass.bind_image("warped_img", &warped_tx);
  pass.dispatch(int3(tiles, 1));
  pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);

  pass.shader_set(inst_.shaders.static_shader_get(SCREEN_DISPLACE_RESOLVE));
  pass.bind_texture("displacement_tx", field);
  pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
  pass.bind_texture("color_tx", snapshot);
  pass.bind_texture("depth_tx", &buffers.depth_tx);
  pass.bind_image("warped_img", &warped_tx);
  pass.bind_image("combined_img", &buffers.combined_tx);
  pass.dispatch(int3(tiles, 1));
  pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
               GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_FRAMEBUFFER);
  inst_.manager->submit(pass);
  warped_tx.release();
}

}  // namespace blender::eevee
