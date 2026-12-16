/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_instance.hh"
#include "eevee_pipeline.hh"

namespace blender::eevee {

int DeferredPipeline::register_margin(GPUMaterial *material)
{
  return opaque_layer_.margin_materials_.index_of_or_add(material);
}

void DeferredLayer::resolve_screen_margin(View &view, int2 extent, gpu::Texture *sources)
{
  ScopedTelemetrySample sample(inst_.telemetry, TelemetryStageId::ScreenMargin);
  RenderBuffers &buffers = inst_.render_buffers;
  const int2 grid = math::divide_ceil(extent, int2(16));
  const int count = grid.x * grid.y;
  const int words = divide_ceil_u(margin_materials_.size(), 32);
  const int padded = ceil_to_multiple_u(count, 4);
  using TileBuffer = draw::StorageArrayBuffer<uint, 4, true>;
  TileBuffer flags("Margin.Flags"), edges("Margin.Edges"), active("Margin.Active");
  TileBuffer materials("Margin.MaterialBits"), tiles("Margin.Tiles");
  DispatchIndirectBuf dispatch("Margin.Dispatch");
  DrawIndirectBuf draw_args("Margin.Draw");
  flags.resize(padded);
  edges.resize(padded * 8);
  active.resize(padded);
  materials.resize(padded * words);
  tiles.resize(padded);
  flags.clear_to_zero();
  materials.clear_to_zero();
  dispatch.clear_to_zero();

  TextureFromPool winners = {"Margin.Winners"};
  winners.acquire_2d(extent, gpu::TextureFormat::UINT_32,
                     GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  Framebuffer target = {"Margin.Combined"};
  target.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(buffers.combined_tx));
  PassSimple pass("NPR Margin");
  pass.init();
  pass.barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_BUFFER_UPDATE |
               GPU_BARRIER_SHADER_STORAGE);
  pass.shader_set(inst_.shaders.static_shader_get(NPR_MARGIN_CLASSIFY));
  pass.bind_texture("source_tx", sources);
  pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
  pass.bind_ssbo("tile_flags", &flags);
  pass.bind_ssbo("edge_bits", &edges);
  pass.dispatch(int3(grid, 1));
  pass.barrier(GPU_BARRIER_SHADER_STORAGE);

  pass.shader_set(inst_.shaders.static_shader_get(SCREEN_DISPLACE_COMPACT));
  pass.push_constant("tile_count", grid);
  pass.bind_ssbo("tile_flags", &flags);
  pass.bind_ssbo("active_tiles", &active);
  pass.bind_ssbo("dispatch_args", &dispatch);
  pass.dispatch(int3(math::divide_ceil(grid, int2(8)), 1));
  pass.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
  {
    ScopedTelemetrySample classify(inst_.telemetry, TelemetryStageId::ScreenMarginClassify);
    inst_.manager->submit(pass);
  }

  pass.init();
  pass.shader_set(inst_.shaders.static_shader_get(NPR_MARGIN_RESOLVE));
  pass.bind_texture("source_tx", sources);
  pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
  pass.bind_texture("depth_tx", &buffers.depth_tx);
  pass.bind_ssbo("tile_flags", &flags);
  pass.bind_ssbo("edge_bits", &edges);
  pass.bind_ssbo("active_tiles", &active);
  pass.bind_ssbo("dispatch_args", &dispatch);
  pass.bind_ssbo("material_bits", &materials);
  pass.bind_image("winner_img", &winners);
  pass.push_constant("tile_stride", words);
  pass.dispatch(dispatch);
  pass.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  {
    ScopedTelemetrySample resolve(inst_.telemetry, TelemetryStageId::ScreenMarginResolve);
    inst_.manager->submit(pass);
  }

  /* Reuse the compact list for each distinct set of material bindings. Only tiles with
   * winners are drawn, so every texel read from winners was written by resolve. */
  ScopedTelemetrySample shade(inst_.telemetry, TelemetryStageId::ScreenMarginShade);
  for (const int index : margin_materials_.index_range()) {
    draw_args.clear_to_zero();
    PassSimple batch("Margin.Material");
    batch.init();
    batch.barrier(GPU_BARRIER_BUFFER_UPDATE | GPU_BARRIER_SHADER_STORAGE);
    batch.shader_set(inst_.shaders.static_shader_get(NPR_MARGIN_BATCH));
    batch.bind_ssbo("material_bits", &materials);
    batch.bind_ssbo("material_tiles", &tiles);
    batch.bind_ssbo("draw_args", &draw_args);
    batch.push_constant("material_index", index);
    batch.push_constant("tile_stride", words);
    batch.push_constant("tile_len", count);
    batch.dispatch(int3(divide_ceil_u(count, 64), 1, 1));
    batch.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
    batch.framebuffer_set(&target);
    batch.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_CUSTOM | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
    batch.material_set(*inst_.manager, margin_materials_[index]);
    batch.bind_ssbo("material_tiles", &tiles);
    batch.push_constant("margin_extent", extent);
    batch.push_constant("margin_index", index);
    batch.bind_texture("margin_source_tx", sources);
    batch.bind_texture("margin_winner_tx", &winners);
    batch.bind_texture(NPR_RADIANCE_TEX_SLOT, npr_radiance_input_tx_, {GPU_SAMPLER_FILTERING_LINEAR});
    batch.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    batch.bind_resources(inst_.uniform_data);
    batch.bind_resources(inst_.sampling);
    batch.draw_procedural_indirect(GPU_PRIM_TRIS, draw_args);
    batch.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_BUFFER_UPDATE | GPU_BARRIER_FRAMEBUFFER);
    inst_.manager->submit(batch, view);
  }
  winners.release();
}

}  // namespace blender::eevee
