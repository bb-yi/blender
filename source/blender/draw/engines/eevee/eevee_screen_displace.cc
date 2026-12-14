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

  const int2 tiles = math::divide_ceil(extent, int2(16));
  const int count = ceil_to_multiple_u(tiles.x * tiles.y, 4);
  draw::StorageArrayBuffer<uint, 4, true> flags("Displace.TileFlags");
  draw::StorageArrayBuffer<uint, 4, true> edges("Displace.EdgeBits");
  draw::StorageArrayBuffer<uint, 4, true> active("Displace.ActiveTiles");
  DispatchIndirectBuf dispatch("Displace.Dispatch");
  flags.resize(count);
  edges.resize(count * 8);
  active.resize(count);
  flags.clear_to_zero();
  dispatch.clear_to_zero();

  PassSimple pass("Screen Displace");
  pass.init();
  pass.barrier(GPU_BARRIER_BUFFER_UPDATE | GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_STORAGE);
  pass.shader_set(inst_.shaders.static_shader_get(SCREEN_DISPLACE_CLASSIFY));
  pass.bind_texture("displacement_tx", field);
  pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
  pass.bind_ssbo("tile_flags", &flags);
  pass.bind_ssbo("edge_bits", &edges);
  pass.dispatch(int3(tiles, 1));
  pass.barrier(GPU_BARRIER_SHADER_STORAGE);

  pass.shader_set(inst_.shaders.static_shader_get(SCREEN_DISPLACE_COMPACT));
  pass.push_constant("tile_count", tiles);
  pass.bind_ssbo("tile_flags", &flags);
  pass.bind_ssbo("active_tiles", &active);
  pass.bind_ssbo("dispatch_args", &dispatch);
  pass.dispatch(int3(math::divide_ceil(tiles, int2(8)), 1));
  pass.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);

  pass.shader_set(inst_.shaders.static_shader_get(SCREEN_DISPLACE_RESOLVE));
  pass.bind_texture("displacement_tx", field);
  pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
  pass.bind_texture("color_tx", snapshot);
  pass.bind_texture("depth_tx", &buffers.depth_tx);
  pass.bind_image("combined_img", &buffers.combined_tx);
  pass.bind_ssbo("tile_flags", &flags);
  pass.bind_ssbo("edge_bits", &edges);
  pass.bind_ssbo("active_tiles", &active);
  pass.bind_ssbo("dispatch_args", &dispatch);
  pass.dispatch(dispatch);
  pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
               GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_FRAMEBUFFER);
  inst_.manager->submit(pass);
}

}  // namespace blender::eevee
