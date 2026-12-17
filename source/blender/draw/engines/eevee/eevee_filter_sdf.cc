/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <bit>

#include "eevee_filter_graph.hh"
#include "eevee_instance.hh"
#include "eevee_shader.hh"

namespace blender::eevee {

void FilterMaterialModule::flood_boundary(gpu::Texture *mask,
                                          const int layer,
                                          const float threshold,
                                          const int2 size,
                                          TextureFromPool &a)
{
  const int3 groups((size.x + 15) / 16, (size.y + 15) / 16, 1);
  TextureFromPool b("FilterGraph.SDF.Flood");
  a.acquire_2d(size, gpu::TextureFormat::SINT_16_16);
  b.acquire_2d(size, gpu::TextureFormat::SINT_16_16);
  auto &pool = graph_texture_pools_[active_graph_texture_pool_];
  pool.record_peak(uint64_t(size.x) * size.y * 2 * sizeof(int16_t) * 2);
  auto dispatch = [&](PassSimple &pass) {
    pool.dispatches++;
    pass.dispatch(groups);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(pass);
  };
  PassSimple seed("FilterGraph.SDF.Boundary");
  seed.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_SDF_SEED));
  seed.bind_texture("mask_tx", mask);
  seed.push_constant("mask_layer", layer);
  seed.push_constant("threshold", threshold);
  seed.bind_image("seeds_img", a.gpu_texture());
  dispatch(seed);

  /* Use the compositor's 1+JFA schedule and integer nearest-coordinate shader. */
  gpu::Texture *read = a.gpu_texture();
  gpu::Texture *write = b.gpu_texture();
  auto flood = [&](const int step) {
    PassSimple pass("FilterGraph.SDF.Flood");
    pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_SDF_FLOOD));
    pass.bind_texture("input_tx", read);
    pass.bind_image("output_img", write);
    pass.push_constant("step_size", step);
    dispatch(pass);
    std::swap(read, write);
  };
  flood(1);
  for (int step = std::bit_ceil(unsigned(math::reduce_max(size))) / 2; step; step /= 2) {
    flood(step);
  }
  /* Revisit immediate neighbors to correct small missed Voronoi cells on curved contours. */
  flood(1);
  if (read != a.gpu_texture()) {
    TextureFromPool::swap(a, b);
  }
}

void FilterMaterialModule::compute_sdf(const FilterGraphImageHandle &mask, Texture &result)
{
  constexpr float threshold = 0.5f;
  TextureFromPool nearest("FilterGraph.SDF.Seeds");
  flood_boundary(mask.texture, mask.layer, threshold, mask.extent, nearest);
  PassSimple pass("FilterGraph.SDF.Resolve");
  pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_SDF_DISTANCE));
  pass.bind_texture("mask_tx", mask.texture);
  pass.bind_texture("nearest_tx", nearest.gpu_texture());
  pass.push_constant("mask_layer", mask.layer);
  pass.push_constant("threshold", threshold);
  pass.bind_image("result_img", result.gpu_texture());
  pass.dispatch(math::divide_ceil(mask.extent, int2(16)));
  pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  inst_.manager->submit(pass);
  graph_texture_pools_[active_graph_texture_pool_].dispatches++;
}

void FilterMaterialModule::extend_image(const FilterGraphImageHandle &image,
                                        const FilterGraphImageHandle &mask,
                                        const float threshold,
                                        const float distance,
                                        Texture &result)
{
  TextureFromPool nearest("FilterGraph.Extend.Boundary");
  flood_boundary(mask.texture, mask.layer, threshold, image.extent, nearest);
  PassSimple pass("FilterGraph.Extend");
  pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_EXTEND));
  pass.bind_texture("mask_tx", mask.texture);
  pass.bind_texture("nearest_tx", nearest.gpu_texture());
  pass.bind_texture("source_tx", image.texture);
  pass.push_constant("mask_layer", mask.layer);
  pass.push_constant("source_layer", image.layer);
  pass.push_constant("threshold", threshold);
  pass.push_constant("distance_limit", std::max(0.0f, distance));
  pass.bind_image("output_img", result.gpu_texture());
  pass.dispatch(math::divide_ceil(image.extent, int2(16)));
  pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
               GPU_BARRIER_TEXTURE_UPDATE);
  inst_.manager->submit(pass);
  graph_texture_pools_[active_graph_texture_pool_].dispatches++;
}

}  // namespace blender::eevee
