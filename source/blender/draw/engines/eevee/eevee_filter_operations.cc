/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>

#include "BLI_math_filter.hh"
#include "BLI_math_vector.hh"
#include "GPU_format.hh"
#include "GPU_state.hh"
#include "NOD_filter_graph.hh"

#include "eevee_filter_material.hh"
#include "eevee_filter_values.hh"
#include "eevee_instance.hh"
#include "eevee_shader.hh"

namespace blender::eevee {

bool FilterMaterialModule::run_image_operation(const bNode &node,
                                               FilterValues &values,
                                               gpu::Texture *image,
                                               int layer,
                                               gpu::Texture *guide,
                                               int guide_layer,
                                               int2 size,
                                               bool use_luminance,
                                               const std::array<Texture *, 2> &outputs)
{
  using Op = nodes::FilterGraphOperation;
  using Format = gpu::TextureFormat;
  constexpr Format color = Format::SFLOAT_16_16_16_16;
  const Op operation = nodes::filter_graph_operation(node);
  if (!outputs[0] && !outputs[1]) {
    return true;
  }
  auto &pool = graph_texture_pools_[active_graph_texture_pool_];
  const GPUSamplerState linear = {GPU_SAMPLER_FILTERING_LINEAR};

  /* Read linked and animated controls once, in declaration order. */
  std::array<const void *, 5> controls{};
  for (const int i : node.input_sockets().index_range()) {
    const bNodeSocket &socket = node.input_socket(i);
    if (socket.type == SOCK_IMAGE || !socket.is_available()) {
      continue;
    }
    controls[i] = values.read(socket);
    if (!controls[i]) {
      return false;
    }
  }
  const auto integer = [&](int i) { return *static_cast<const int *>(controls[i]); };
  const auto scalar = [&](int i) { return *static_cast<const float *>(controls[i]); };
  auto dispatch = [&](PassSimple &pass, int2 extent) {
    pass.dispatch(int3((extent.x + 15) / 16, (extent.y + 15) / 16, 1));
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                 GPU_BARRIER_TEXTURE_UPDATE);
    inst_.manager->submit(pass);
    pool.dispatches++;
  };

  if (operation == Op::Extend) {
    const float threshold = scalar(3);
    TextureFromPool nearest("FilterGraph.Extend.Boundary");
    flood_boundary(guide, guide_layer, threshold, size, nearest);
    PassSimple pass("FilterGraph.Extend");
    pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_EXTEND));
    pass.bind_texture("mask_tx", guide);
    pass.bind_texture("nearest_tx", nearest.gpu_texture());
    pass.bind_texture("source_tx", image);
    pass.push_constant("mask_layer", guide_layer);
    pass.push_constant("source_layer", layer);
    pass.push_constant("threshold", threshold);
    pass.push_constant("distance_limit", std::max(0.0f, scalar(2)));
    pass.bind_image("output_img", outputs[0]->gpu_texture());
    dispatch(pass, size);
    return true;
  }

  /* Compositor compute shaders use sampler2D and image2D. Graph materials use array
   * layers. Copy only the selected layer, preserving its format and texel grid. */
  uint64_t scratch = 0;
  auto acquire = [&](TextureFromPool &tx, Format format, int2 extent) {
    tx.acquire_2d(extent, format);
    scratch += uint64_t(extent.x) * extent.y * gpu::to_bytesize(gpu::to_data_format(format));
    pool.record_peak(scratch);
  };
  auto unpack = [&](gpu::Texture *array, int index, TextureFromPool &tx) {
    acquire(tx, GPU_texture_format(array), size);
    gpu::Texture *source = array;
    if (GPU_texture_layer_count(array) > 1) {
      for (const auto &entry : pool.entries) {
        if (entry.texture->gpu_texture() == array) {
          entry.texture->ensure_layer_views();
          source = entry.texture->layer_view(index);
          break;
        }
      }
    }
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_FRAMEBUFFER);
    GPU_texture_copy(tx.gpu_texture(), source);
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);
    pool.copies++;
  };

  TextureFromPool input("FilterGraph.Input");
  TextureFromPool auxiliary("FilterGraph.Guide");
  TextureFromPool result("FilterGraph.Result");
  unpack(image, layer, input);
  if (guide) {
    unpack(guide, guide_layer, auxiliary);
  }

  auto blur =
      [&](gpu::Texture *source, gpu::Texture *target, int radius, math::FilterKernel kernel) {
        /* Keep one immutable kernel per radius and type while commands are in flight. */
        auto &coefficients = pool.blur_weights.lookup_or_add_default(int2(radius, int(kernel)));
        coefficients.used = true;
        if (!coefficients.texture) {
          Vector<float> weights(radius + 1);
          float sum = 0.0f;
          for (const int i : weights.index_range()) {
            weights[i] = math::filter_kernel_value(kernel, float(i) / std::max(1, radius));
            sum += weights[i] * (i == 0 ? 1.0f : 2.0f);
          }
          for (float &weight : weights) {
            weight /= sum;
          }
          coefficients.texture = std::make_unique<Texture>("FilterGraph.Blur.Weights");
          coefficients.texture->ensure_2d(
              Format::SFLOAT_32, int2(radius + 1, 1), GPU_TEXTURE_USAGE_SHADER_READ, weights.data());
          pool.allocations++;
        }
        TextureFromPool transposed("FilterGraph.Blur.Transposed");
        const uint64_t previous = scratch;
        acquire(transposed, color, int2(size.y, size.x));
        GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
        for (const bool horizontal : {true, false}) {
          PassSimple pass("FilterGraph.Blur");
          pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_BLUR));
          pass.bind_texture("input_tx", horizontal ? source : transposed.gpu_texture());
          pass.bind_texture("weights_tx", coefficients.texture->gpu_texture());
          pass.bind_image("output_img", horizontal ? transposed.gpu_texture() : target);
          dispatch(pass, horizontal ? size : int2(size.y, size.x));
        }
        scratch = previous;
      };

  TextureFromPool tensor("FilterGraph.StructureTensor");
  if (operation == Op::StructureTensor || (operation == Op::Kuwahara && node.custom1 == 1)) {
    acquire(tensor, color, size);
    PassSimple pass("FilterGraph.StructureTensor");
    pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_TENSOR));
    pass.bind_texture("input_tx", input.gpu_texture());
    pass.bind_image("structure_tensor_img", tensor.gpu_texture());
    dispatch(pass, size);
    const int smoothing = std::clamp(integer(operation == Op::StructureTensor ? 1 : 2), 0, 128);
    if (smoothing > 0) {
      blur(tensor.gpu_texture(), tensor.gpu_texture(), smoothing, math::FilterKernel::Gauss);
    }
  }

  if (operation == Op::Gradient || operation == Op::StructureTensor) {
    const bool is_tensor = operation == Op::StructureTensor;
    for (const int i : IndexRange(2)) {
      if (!outputs[i]) {
        continue;
      }
      PassSimple pass("FilterGraph.Field");
      pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_FIELD));
      pass.bind_texture("input_tx", is_tensor ? tensor.gpu_texture() : input.gpu_texture());
      pass.push_constant("radius", std::clamp(integer(1), 1, 2048));
      pass.push_constant("sobel", node.custom1 == 0);
      pass.push_constant("tensor", is_tensor);
      pass.push_constant("use_luminance", use_luminance);
      pass.push_constant("scalar_output", i == 1);
      pass.bind_image("output_img", outputs[i]->gpu_texture());
      dispatch(pass, size);
    }
    return true;
  }

  acquire(result, GPU_texture_format(outputs[0]->gpu_texture()), size);
  if (operation == Op::Blur) {
    blur(input.gpu_texture(),
         result.gpu_texture(),
         std::clamp(integer(1), 0, 2048),
         node.custom1 == 0 ? math::FilterKernel::Gauss : math::FilterKernel::Box);
  }
  else {
    PassSimple pass("FilterGraph.Compositor");
    TextureFromPool mapping("FilterGraph.Warp.Field");
    switch (operation) {
      case Op::DilateErode: {
        const int distance = std::clamp(integer(1), -256, 256);
        pass.shader_set(inst_.shaders.static_shader_get(distance < 0 ? FILTER_GRAPH_ERODE :
                                                                       FILTER_GRAPH_DILATE));
        pass.push_constant("radius", std::abs(distance));
        break;
      }
      case Op::BilateralBlur:
        pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_BILATERAL));
        pass.bind_texture("determinator_tx",
                          guide ? auxiliary.gpu_texture() : input.gpu_texture());
        pass.push_constant("radius", std::clamp(integer(2), 0, 64));
        pass.push_constant("threshold", std::max(1e-8f, scalar(3)));
        break;
      case Op::DirectionalBlur: {
        const int count = std::clamp(integer(4), 1, 256);
        const float distance = std::max(0.0f, scalar(3));
        if (guide) {
          pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_VECTOR_BLUR));
          pass.bind_texture("field_tx", auxiliary.gpu_texture());
          pass.push_constant("samples", count);
          pass.push_constant("span_pixels", distance);
        }
        else {
          const float3 axis = *static_cast<const float3 *>(controls[2]);
          const float2 delta = math::normalize(float2(axis.x, axis.y)) *
                               (distance / std::max(1, count - 1));
          pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_DIRECTIONAL));
          pass.push_constant("iterations", count);
          pass.push_constant("origin", float2(0));
          pass.push_constant("delta_translation", delta);
          pass.push_constant("delta_rotation_sin", 0.0f);
          pass.push_constant("delta_rotation_cos", 1.0f);
          pass.push_constant("delta_scale", 0.0f);
        }
        break;
      }
      case Op::Warp: {
        const bool uv = node.custom1 == 1;
        const float scale = uv ? 1.0f : scalar(2);
        gpu::Texture *field = auxiliary.gpu_texture();
        if (uv || scale != 1.0f) {
          acquire(mapping, Format::SFLOAT_32_32_32_32, size);
          PassSimple prepare("FilterGraph.Warp.Coordinates");
          prepare.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_WARP_FIELD));
          prepare.bind_texture("field_tx", field);
          prepare.push_constant("scale", scale);
          prepare.bind_image("output_img", mapping.gpu_texture());
          dispatch(prepare, size);
          field = mapping.gpu_texture();
        }
        pass.shader_set(
            inst_.shaders.static_shader_get(uv ? FILTER_GRAPH_MAP_UV : FILTER_GRAPH_DISPLACE));
        pass.bind_texture(uv ? "uv_tx" : "displacement_tx", field);
        break;
      }
      case Op::Kuwahara: {
        const int radius = std::clamp(integer(1), 0, 64);
        if (node.custom1 == 1) {
          pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_ANISOTROPIC));
          pass.bind_texture("structure_tensor_tx", tensor.gpu_texture());
          const float sharpness = std::clamp(scalar(3), 0.0f, 1.0f);
          pass.push_constant("sharpness", sharpness * sharpness * 16.0f);
          pass.push_constant("eccentricity", 1.0f / std::clamp(scalar(4), 0.01f, 2.0f));
          pass.push_constant("size", float(radius));
        }
        else {
          pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_KUWAHARA));
          pass.push_constant("size", radius);
        }
        break;
      }
      default:
        return false;
    }
    pass.bind_texture("input_tx", input.gpu_texture(), linear);
    pass.bind_image("output_img", result.gpu_texture());
    dispatch(pass, size);
  }
  GPU_texture_copy(outputs[0]->gpu_texture(), result.gpu_texture());
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);
  pool.copies++;
  return true;
}

}  // namespace blender::eevee
