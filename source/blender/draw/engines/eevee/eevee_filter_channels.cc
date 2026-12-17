/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "NOD_filter_graph.hh"

#include "eevee_filter_graph.hh"
#include "eevee_instance.hh"
#include "eevee_shader.hh"

namespace blender::eevee {

FilterGraphImageHandle FilterMaterialModule::read_channel(const int source,
                                                          const int2 extent,
                                                          draw::View &view)
{
  auto &buffers = inst_.render_buffers;
  const auto &data = buffers.data;
  auto &pool = graph_texture_pools_[active_graph_texture_pool_];
  if (source == nodes::filter_geometry_line || source == VIEW_LAYER_NATIVE_POSTFX_SOURCE_OUTLINE) {
    const bool line = source == nodes::filter_geometry_line;
    if (!line && active_graph_texture_pool_ == SCE_EEVEE_FILTER_STAGE_BEFORE_VOLUME_FOG) {
      inst_.info_append_i18n("Outline is available from Before PostFX onward");
    }
    gpu::Texture *plane = line ? (inst_.geometry_lines.enabled() ?
                                      inst_.geometry_lines.pass_texture() :
                                      nullptr) :
                                 outline_input;
    const int2 size = plane ? int2(GPU_texture_width(plane), GPU_texture_height(plane)) : int2(1);
    Texture *array = acquire_graph_texture(
        "FilterGraph.Ink", RenderBuffers::color_format, size, 1);
    if (plane) {
      array->ensure_layer_views();
      channel_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(plane));
      framebuffer_.ensure(GPU_ATTACHMENT_NONE,
                          GPU_ATTACHMENT_TEXTURE_LAYER(array->layer_view(0), 0));
      GPU_framebuffer_blit(channel_fb_, 0, framebuffer_, 0, GPU_COLOR_BIT);
      pool.copies++;
    }
    else {
      array->clear(float4(0.0f));
    }
    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE |
                       GPU_BARRIER_TEXTURE_FETCH);
    return FilterGraphImageHandle::graph_texture(
        array->gpu_texture(), 0, FILTER_GRAPH_SOURCE_COLOR);
  }
  if (source == VIEW_LAYER_NATIVE_POSTFX_SOURCE_VECTOR &&
      !(written_data & EEVEE_RENDER_PASS_VECTOR))
  {
    Texture *array = acquire_graph_texture(
        "FilterGraph.Vector", RenderBuffers::color_format, extent, 1);
    PassSimple pass("FilterGraph.Vector");
    pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_VECTOR));
    pass.bind_texture("depth_tx", buffers.depth_tx);
    pass.bind_texture("vector_tx", buffers.vector_tx);
    pass.bind_resources(inst_.velocity);
    pass.bind_image("output_img", array->gpu_texture());
    pass.push_constant("panoramic", inst_.camera.is_panoramic());
    pass.dispatch(math::divide_ceil(extent, int2(FILM_GROUP_SIZE)));
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(pass, view);
    pool.dispatches++;
    return FilterGraphImageHandle::graph_texture(
        array->gpu_texture(), 0, FILTER_GRAPH_SOURCE_DATA);
  }
  if (source == VIEW_LAYER_NATIVE_POSTFX_SOURCE_DEPTH && !(written_data & EEVEE_RENDER_PASS_DEPTH))
  {
    return FilterGraphImageHandle::scene(1, extent, RenderBuffers::color_format);
  }
  const int layer = source <= nodes::filter_split_first ?
                        data.filter_light[nodes::filter_split_first - source] :
                        buffers.source_layer(source);
  if (layer < 0) {
    return FilterGraphImageHandle::null();
  }
  const auto bit = NativePostFXOutputModule::source_pass_bit(source);
  if (RenderBuffers::pass_storage_type(bit) == PASS_STORAGE_VALUE) {
    return FilterGraphImageHandle::render_pass_value(layer, extent, RenderBuffers::float_format);
  }
  auto handle = FilterGraphImageHandle::render_pass_color(
      layer, extent, RenderBuffers::color_format);
  if (bit == EEVEE_RENDER_PASS_TRANSPARENT) {
    handle.alpha_mode = FILTER_GRAPH_ALPHA_MODE_TRANSMITTANCE;
  }
  if (ELEM(bit, EEVEE_RENDER_PASS_NORMAL, EEVEE_RENDER_PASS_POSITION, EEVEE_RENDER_PASS_VECTOR)) {
    handle.source_kind = FILTER_GRAPH_SOURCE_DATA;
  }
  return handle;
}

void FilterMaterialModule::write_channel(const int source,
                                         const FilterGraphImageHandle &image,
                                         draw::View &view)
{
  auto &buffers = inst_.render_buffers;
  const auto bit = NativePostFXOutputModule::source_pass_bit(source);
  const bool line = source == nodes::filter_geometry_line;
  if (line || source == VIEW_LAYER_NATIVE_POSTFX_SOURCE_OUTLINE) {
    gpu::Texture *plane = line ? inst_.geometry_lines.texture() : outline_input;
    if (!plane || (image.is_texture() && (GPU_texture_width(plane) != image.extent.x ||
                                          GPU_texture_height(plane) != image.extent.y)))
    {
      return;
    }
    channel_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(plane));
  }
  else {
    const int layer = buffers.source_layer(source);
    if (layer < 0) {
      return;
    }
    Texture &array = RenderBuffers::pass_storage_type(bit) == PASS_STORAGE_VALUE ?
                         buffers.rp_value_tx :
                         buffers.rp_color_tx;
    array.ensure_layer_views();
    channel_fb_.ensure(GPU_ATTACHMENT_NONE,
                       GPU_ATTACHMENT_TEXTURE_LAYER(array.layer_view(layer), 0));
  }
  if (!image.is_texture()) {
    /* Clear the selected layer in place, without allocating a full-size black image. */
    gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
    GPU_framebuffer_bind(channel_fb_);
    const double alpha = bit == EEVEE_RENDER_PASS_TRANSPARENT ? 1.0 : 0.0;
    GPU_framebuffer_clear_color(channel_fb_, double4(0, 0, 0, alpha));
    if (previous) {
      GPU_framebuffer_bind(previous);
    }
  }
  else {
    /* A framebuffer blit cannot portably select an array layer or convert RGBA to R. */
    PassSimple pass("FilterGraph.WriteChannel");
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR);
    pass.framebuffer_set(&channel_fb_);
    pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_INPUT_COPY));
    pass.bind_texture("input_tx", image.texture);
    pass.push_constant("input_layer", image.layer);
    pass.push_constant("target_extent", image.extent);
    pass.push_constant("resample_mode", FILTER_GRAPH_RESAMPLE_NEAREST);
    pass.push_constant("invert_alpha",
                       (bit == EEVEE_RENDER_PASS_TRANSPARENT) !=
                           (image.alpha_mode == FILTER_GRAPH_ALPHA_MODE_TRANSMITTANCE));
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    inst_.manager->submit(pass);
    graph_texture_pools_[active_graph_texture_pool_].dispatches++;
  }
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_SHADER_IMAGE_ACCESS);
  written_data |= bit;
  if (line) {
    inst_.geometry_lines.filter_updated(view);
  }
}

}  // namespace blender::eevee
