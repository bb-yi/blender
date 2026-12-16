/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_idprop.hh"
#include "BKE_node.hh"
#include "BLI_hash.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "DNA_mesh_types.h"
#include "NOD_npr_graph.hh"
#include "draw_cache.hh"
#include "draw_common.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

struct DeferredLayer::LocalPlan {
  using Dependencies = nodes::npr_graph::Dependencies;
  using Image = Dependencies::Image;
  struct Step : Dependencies::Step {
    GPUMaterial *shader = nullptr;
    gpu::TextureFormat format = RenderBuffers::color_format;
    Vector<FilterGraphInputHandleData> handles;
    int consumers = 0;
    int reference = -1;
    int padding = 0;
  };
  Vector<Step> steps;
  Vector<const GPUMaterialAttribute *> attributes;
  Image result;
  int geometry = -1;
  int padding = 0;

  int layer(Image image) const
  {
    return std::popcount(steps[image.producer].outputs & ((1u << image.output) - 1));
  }

  bool compile(Instance &inst, blender::Material &material, bNodeTree &graph)
  {
    Dependencies dependencies(graph);
    if (!dependencies.valid) {
      inst.info_append_i18n("Invalid interface or recursive dependency in NPR Graph");
      return false;
    }
    result = dependencies.result;
    geometry = dependencies.geometry;
    if (result.producer <= 0 || result.producer == geometry) {
      return false;
    }
    steps.resize(dependencies.steps.size());
    steps[0].outputs = 1;
    for (const int i : steps.index_range().drop_front(1)) {
      Step &step = steps[i];
      static_cast<Dependencies::Step &>(step) = std::move(dependencies.steps[i]);
      if (i == geometry) {
        step.inputs.clear();
        continue;
      }
      const bNode &node = *step.node;
      if (step.sockets.size() > FILTER_GRAPH_INPUT_MAX) {
        inst.info_append_i18n("NPR Pass '{}': too many inputs", node.name);
        return false;
      }
      const int reference_id = node.system_properties ?
                                   IDP_group_lookup_int(*node.system_properties, "reference").value_or(0) :
                                   0;
      for (const int j : step.sockets.index_range()) {
        const bNodeSocket *socket = step.sockets[j];
        const Image image = step.inputs[j];
        FilterGraphInputHandleData handle = {};
        switch (socket->type) {
          case SOCK_IMAGE:
            if (image.producer >= 0) {
              if (step.reference < 0 || (reference_id != 0 &&
                  (hash_string(socket->identifier) & 0x7fffffff) == uint(reference_id))) {
                step.reference = j;
              }
              steps[image.producer].consumers++;
              handle.type = TEX_HANDLE_FILTER_GRAPH_TEXTURE;
              handle.source_kind = steps[image.producer].format == RenderBuffers::color_format ?
                                       FILTER_GRAPH_SOURCE_INTERMEDIATE :
                                       FILTER_GRAPH_SOURCE_DATA;
            }
            break;
          case SOCK_VECTOR:
            handle.parameter = float4(float3(socket->default_value_typed<bNodeSocketValueVector>()->value), 0.0f);
            break;
          case SOCK_RGBA:
            handle.parameter = float4(socket->default_value_typed<bNodeSocketValueRGBA>()->value);
            break;
          case SOCK_FLOAT:
            handle.parameter.x = socket->default_value_typed<bNodeSocketValueFloat>()->value;
            break;
          case SOCK_INT:
            handle.parameter.x = float(socket->default_value_typed<bNodeSocketValueInt>()->value);
            break;
          case SOCK_BOOLEAN:
            handle.parameter.x = socket->default_value_typed<bNodeSocketValueBoolean>()->value;
            break;
          default:
            inst.info_append_i18n("NPR Pass '{}': invalid input type", node.name);
            return false;
        }
        step.handles.append(handle);
      }
      if (step.reference >= 0) {
        step.padding = steps[step.inputs[step.reference].producer].padding + step.radius;
      }
      else {
        /* A procedural pass still needs surface coverage and a valid reference binding. */
        steps[0].consumers++;
      }
      padding = math::max(padding, step.padding);
      if (step.radius) {
        step.format = steps[step.inputs.first().producer].format;
        continue;
      }
      auto *tree = reinterpret_cast<bNodeTree *>(step.node->id);
      step.format = ShaderModule::npr_image_format(*tree);
      tree->ensure_topology_cache();
      for (const bNode *node : tree->all_nodes()) {
        if (!node->is_muted() && ELEM(node->type_legacy, SH_NODE_NPR_SCREEN_DISPLACE,
                                      SH_NODE_OUTPUT_AOV, SH_NODE_OUTLINE_CONTROL))
        {
          inst.info_append_i18n("NPR Pass '{}': node '{}' requires geometry execution",
                                step.node->name, node->name);
          return false;
        }
      }
      step.shader = inst.filter_materials.sync_local_pass(&material, tree, step.outputs);
      if (!step.shader) {
        return false;
      }
      inst.pipelines.needs_npr_emission |= GPU_material_flag_get(step.shader, GPU_MATFLAG_NPR_EMISSION);
      inst.pipelines.needs_npr_normal |= bool(GPU_material_npr_features_get(step.shader) &
                                               GPU_MAT_NPR_SURFACE_NORMAL);
      int index = 0;
      for (const GPUMaterialAttribute &attr : GPU_material_attributes(step.shader)) {
        int layer = 0;
        for (const GPUMaterialAttribute *known : attributes) {
          if (known->type == attr.type && known->is_default_color == attr.is_default_color &&
              STREQ(known->name, attr.name)) {
            break;
          }
          layer++;
        }
        if (layer == attributes.size()) {
          if (layer >= GPU_MAX_ATTR) {
            inst.info_append_i18n("NPR Pass '{}': too many mesh attributes", step.node->name);
            return false;
          }
          attributes.append(&attr);
        }
        if (index == step.handles.size()) {
          step.handles.append_as(FilterGraphInputHandleData{});
        }
        step.handles[index++].surface_layer = layer + 1;
      }
    }
    return true;
  }
};

Span<const GPUMaterialAttribute *> DeferredPipeline::prepare_local_graph(
    blender::Material &material, bNodeTree &graph)
{
  auto &plan = opaque_layer_.local_plans_.lookup_or_add_cb(&graph, [&]() {
    auto compiled = std::make_shared<DeferredLayer::LocalPlan>();
    return compiled->compile(inst_, material, graph) ? compiled : nullptr;
  });
  if (!plan) {
    return {};
  }
  opaque_layer_.surface_layer_count_ = math::max(opaque_layer_.surface_layer_count_,
                                                int(plan->attributes.size()));
  return plan->attributes.as_span();
}

void DeferredPipeline::sync_local_images(const ObjectHandle &object, const MaterialArray &materials)
{
  Set<const bNodeTree *> seen;
  for (const Material &material : materials.materials) {
    if (material.local_image_tree && seen.add(material.local_image_tree)) {
      const uint tree_id = materials.materials.size() > 1 ? material.local_image_id : 0;
      opaque_layer_.sync_local_tree(object, material, tree_id);
    }
  }
}

void DeferredLayer::sync_local_tree(const ObjectHandle &object, const Material &material,
                                    const uint tree_id)
{
  const auto &plan = local_plans_.lookup(material.local_image_tree);
  if (!plan) {
    return;
  }
  const Mesh &mesh = DRW_object_get_data_for_drawing<Mesh>(*object.object);
  const std::optional<Bounds<float3>> bounds = mesh.bounds_min_max();
  if (!bounds) {
    return;
  }
  needs_local_owner_ |= tree_id != 0;
  for (const int i : IndexRange(object.instances_count())) {
    local_images_.append(
        {object.res_handle.sub_handle(i).index(), tree_id, object.object_to_world(i), *bounds, plan});
  }
}

void DeferredLayer::render_local_images(View &view, const int2 extent, gpu::Texture *owner)
{
  gpu::Shader *shader = inst_.shaders.static_shader_get(NPR_LOCAL_IMAGE);
  if (!shader) {
    return;
  }
  RenderBuffers &buffers = inst_.render_buffers;
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_SHADER_IMAGE_ACCESS);
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE |
                                 GPU_TEXTURE_USAGE_ATTACHMENT;
  const GPUSamplerState linear = {GPU_SAMPLER_FILTERING_LINEAR};
  struct ProjectedJob {
    const LocalImageJob *job;
    int2 origin;
    int2 end;
  };
  Vector<ProjectedJob> visible;
  for (const LocalImageJob &job : local_images_) {
    const float4x4 mvp = view.persmat() * job.model;
    float2 lo(1.0f), hi(0.0f);
    for (int corner = 0; corner < 8; corner++) {
      const float4 clip = mvp * float4((corner & 1) ? job.bounds.max.x : job.bounds.min.x,
                                       (corner & 2) ? job.bounds.max.y : job.bounds.min.y,
                                       (corner & 4) ? job.bounds.max.z : job.bounds.min.z,
                                       1.0f);
      /* A projection across the eye plane can span the entire view. */
      if (clip.w <= 1e-6f) {
        lo = float2(0.0f);
        hi = float2(1.0f);
        break;
      }
      const float2 uv = float2(clip.x, clip.y) * (0.5f / clip.w) + 0.5f;
      lo = math::min(lo, uv);
      hi = math::max(hi, uv);
    }
    if (hi.x <= 0 || hi.y <= 0 || lo.x >= 1 || lo.y >= 1) {
      continue;
    }
    const int2 padding(job.plan->padding);
    const int2 origin = math::max(int2(math::floor(math::max(lo, float2(0)) * float2(extent))) - padding, int2(0));
    const int2 end = math::min(int2(math::ceil(math::min(hi, float2(1)) * float2(extent))) + padding, extent);
    const int2 size = end - origin;
    if (size.x <= 0 || size.y <= 0) {
      continue;
    }
    visible.append({&job, origin, end});
  }
  if (visible.is_empty()) {
    return;
  }
  /* Delay only pixels where an extension may compete with another instance. */
  std::sort(visible.begin(), visible.end(), [](const ProjectedJob &a, const ProjectedJob &b) {
    return a.origin.x < b.origin.x;
  });
  int2 overlap_origin = extent, overlap_end(0);
  for (const int i : visible.index_range()) {
    const ProjectedJob &a = visible[i];
    for (int j = i + 1; j < visible.size() && visible[j].origin.x < a.end.x; j++) {
      const ProjectedJob &b = visible[j];
      if (!a.job->plan->padding && !b.job->plan->padding) {
        continue;
      }
      const int2 lo = math::max(a.origin, b.origin);
      const int2 hi = math::min(a.end, b.end);
      if (lo.y < hi.y) {
        overlap_origin = math::min(overlap_origin, lo);
        overlap_end = math::max(overlap_end, hi);
      }
    }
  }
  const int2 overlap_size = math::max(overlap_end - overlap_origin, int2(0));
  TextureFromPool winner("NPR.Region.Winner"), overlay("NPR.Region.Overlay");
  winner.acquire_2d(math::max(overlap_size, int2(1)), gpu::TextureFormat::UINT_32, usage);
  overlay.acquire_2d(math::max(overlap_size, int2(1)), RenderBuffers::color_format, usage);
  if (overlap_size.x > 0) {
    winner.clear(uint4(0u));
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  for (const ProjectedJob &projected : visible) {
    const LocalImageJob &job = *projected.job;
    const int2 origin = projected.origin;
    const int2 size = projected.end - origin;
    const LocalPlan &plan = *job.plan;
    struct Region {
      TextureFromPool coverage{"NPR.Region.Coverage"};
      TextureFromPool offsets{"NPR.Region.Source"};
      Map<int2, std::unique_ptr<NPRRegionTiles>> tile_sets;
    };
    struct Resource {
      std::shared_ptr<TextureFromPool> texture;
      std::shared_ptr<Region> region;
      int layer = 0;
      int2 resolution;
      int remaining;
      size_t bytes = 0;
    };
    Array<Resource> resources(plan.steps.size());
    auto surface = std::make_shared<Region>();
    surface->coverage.acquire_2d(size, gpu::TextureFormat::UINT_8, usage);
    surface->offsets.acquire_2d(int2(1), gpu::TextureFormat::SINT_16_16, usage);
    auto transfer = [&](Texture &image, int layer, Region &input, Region &output, int radius,
                        bool geometry = false) {
      const char *operation = radius > 0 ? "Extend" : (layer < 0 ? "Extract" : "Composite");
      ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, operation);
      TextureFromPool mask("NPR.Region.RowMask");
      if (radius > 0) {
        const int2 grid = math::divide_ceil(size, int2(32, 8));
        mask.acquire_2d(int2(grid.x, size.y), gpu::TextureFormat::UINT_32, usage);
        PassSimple classify("NPR.Region.RowMask");
        classify.init();
        classify.shader_set(inst_.shaders.static_shader_get(NPR_REGION_MASK));
        classify.bind_texture("region_tx", input.coverage.gpu_texture());
        classify.bind_image("row_mask_img", mask);
        classify.dispatch(grid);
        classify.barrier(GPU_BARRIER_TEXTURE_FETCH);
        inst_.manager->submit(classify);
      }
      PassSimple pass("NPR.Graph.Transfer");
      pass.init();
      pass.shader_set(shader);
      pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
      pass.bind_texture("owner_tx", owner ? owner : buffers.hwrt_receiver_id_tx.gpu_texture());
      pass.bind_texture("source_tx", image.gpu_texture(), linear);
      /* Only extraction sees the geometry result. NPR Input keeps the pre-NPR snapshot. */
      pass.bind_texture("snapshot_tx", geometry ? buffers.combined_tx.gpu_texture() :
                                                 npr_radiance_input_tx_);
      pass.bind_image("combined_img", buffers.combined_tx);
      /* Only extraction writes this RGBA storage image. Numeric inputs are sampled only. */
      pass.bind_image("result_img", layer < 0 ? image.gpu_texture() : buffers.rp_color_tx.gpu_texture());
      pass.bind_texture("depth_tx", &buffers.depth_tx);
      pass.bind_texture("coverage_tx", input.coverage.gpu_texture());
      pass.bind_texture("offset_tx", input.offsets.gpu_texture());
      pass.bind_texture("row_mask_tx", radius > 0 ? mask.gpu_texture() : input.coverage.gpu_texture());
      pass.bind_image("coverage_img", output.coverage);
      pass.bind_image("offset_img", output.offsets);
      pass.bind_image("winner_img", winner);
      pass.bind_image("overlay_img", overlay);
      pass.push_constant("overlap_origin", overlap_origin);
      pass.push_constant("overlap_size", overlap_size);
      pass.push_constant("radius", radius);
      pass.push_constant("origin", origin);
      pass.push_constant("roi_size", size);
      pass.push_constant("instance_id", int(job.resource_id));
      pass.push_constant("tree_id", int(job.tree_id));
      pass.push_constant("source_layer", layer);
      pass.dispatch(math::divide_ceil(radius < 0 ? overlap_size : size, int2(8)));
      inst_.manager->submit(pass);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    };
    int live = 0, peak = 0, copies = 0;
    size_t live_bytes = 0, peak_bytes = 0;
    const auto color_bytes = [](int2 resolution, int layers, gpu::TextureFormat format) {
      return size_t(resolution.x) * resolution.y * layers * GPU_texture_component_len(format) *
             sizeof(uint16_t);
    };
    for (const int i : plan.steps.index_range()) {
      const LocalPlan::Step &step = plan.steps[i];
      if (i == 0 && step.consumers == 0) {
        continue;
      }
      const bool extract = i == 0 || i == plan.geometry;
      Resource &result = resources[i];
      result.remaining = step.consumers;
      result.resolution = size;
      result.region = surface;
      Vector<FilterGraphInputHandleData> handles = step.handles;
      Vector<LocalPlan::Image> images;
      const int reference = step.reference < 0 ? 0 : step.inputs[step.reference].producer;
      if (!extract) {
        result.region = resources[reference].region;
        if (step.node->custom2 == 0) {
          result.resolution = resources[reference].resolution;
        }
        if (step.reference < 0) {
          images.append({0, 0});
        }
      }
      for (const int j : step.inputs.index_range()) {
        const LocalPlan::Image input = step.inputs[j];
        if (input.producer < 0) {
          continue;
        }
        handles[j].index = resources[input.producer].layer + plan.layer(input);
        images.append(input);
      }
      if (step.radius > 0) {
        Resource &input = resources[images.first().producer];
        /* The transparent area already exists in the padded image. Only the region changes. */
        result.texture = input.texture;
        result.bytes = input.bytes;
        result.layer = handles.first().index;
        result.region = std::make_shared<Region>();
        result.region->coverage.acquire_2d(size, gpu::TextureFormat::UINT_8, usage);
        result.region->offsets.acquire_2d(size, gpu::TextureFormat::SINT_16_16, usage);
        transfer(*result.texture, result.layer, *input.region, *result.region, step.radius);
        if (--input.remaining == 0) {
          input.texture.reset();
          input.region.reset();
        }
        continue;
      }
      if (step.node) {
        result.resolution = math::max(int2(1), int2(math::round(float2(result.resolution) *
                                                                 step.node->custom3)));
      }
      {
        ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, "Acquire");
        result.texture = std::make_shared<TextureFromPool>("NPR.Graph.Image");
        result.texture->acquire_2d_array(result.resolution, std::popcount(step.outputs), step.format, usage);
      }
      live++;
      peak = math::max(peak, live);
      result.bytes = color_bytes(result.resolution, std::popcount(step.outputs), step.format);
      live_bytes += result.bytes;
      peak_bytes = math::max(peak_bytes, live_bytes);
      if (extract) {
        transfer(*result.texture, -1, *surface, *surface, 0, i == plan.geometry);
        continue;
      }
      Texture *source = resources[reference].texture.get();
      Texture *secondary = nullptr;
      TextureFromPool packed("NPR.Graph.Inputs");
      /* Extend preserves the underlying image. Only pack when the non-reference inputs
       * themselves span multiple allocations. */
      bool pack = false;
      int other_layers = 0;
      for (const LocalPlan::Image input : images) {
        Texture *texture = resources[input.producer].texture.get();
        if (texture != source) {
          pack |= secondary && secondary != texture;
          secondary = texture;
          other_layers++;
        }
      }
      if (secondary) {
        if (pack) {
          const int2 resolution = resources[reference].resolution;
          packed.acquire_2d_array(resolution, other_layers, RenderBuffers::color_format, usage);
          secondary = std::addressof(packed);
          peak = math::max(peak, live + 1);
          peak_bytes = math::max(peak_bytes, live_bytes + color_bytes(resolution, other_layers,
                                                                      RenderBuffers::color_format));
        }
        Framebuffer copy_fb("NPR.Graph.InputCopy");
        int layer = 0;
        for (const int j : step.inputs.index_range()) {
          const LocalPlan::Image input = step.inputs[j];
          if (input.producer < 0 || resources[input.producer].texture.get() == source) {
            continue;
          }
          if (!pack) {
            handles[j].index += FILTER_GRAPH_OUTPUT_MAX;
            continue;
          }
          copy_fb.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE_LAYER(packed, layer));
          PassSimple copy("NPR.Graph.InputCopy");
          copy.init();
          copy.state_set(DRW_STATE_WRITE_COLOR);
          copy.framebuffer_set(&copy_fb);
          copy.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_INPUT_COPY));
          copy.bind_texture("input_tx", resources[input.producer].texture->gpu_texture(), linear);
          copy.push_constant("input_layer", handles[j].index);
          copy.push_constant("target_extent", resources[reference].resolution);
          copy.push_constant("resample_mode", FILTER_GRAPH_RESAMPLE_LINEAR);
          copy.draw_procedural(GPU_PRIM_TRIS, 1, 3);
          inst_.manager->submit(copy);
          handles[j].index = FILTER_GRAPH_OUTPUT_MAX + layer++;
          copies++;
        }
        if (pack) {
          GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
        }
      }
      /* Validity is independent of opacity and shader parameters. The same region can serve
       * all passes at a given resolution, including consumers on different branches. */
      auto &tiles = result.region->tile_sets.lookup_or_add_default(result.resolution);
      const int2 grid = math::divide_ceil(result.resolution, int2(16));
      const bool classify_region = !tiles;
      if (classify_region) {
        tiles = std::make_unique<NPRRegionTiles>();
        tiles->resource_id = job.resource_id;
        tiles->active.resize(ceil_to_multiple_u(grid.x * grid.y, 4));
      }
      /* Keep the image in shader storage throughout the chain. Switching a sampled image to
       * a framebuffer clear can force an expensive layout transition on OpenGL. */
      {
        ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, "Prepare");
        PassSimple prepare("NPR.Region.Prepare");
        prepare.init();
        const eShaderType prepare_shader = step.format == gpu::TextureFormat::SFLOAT_16 ?
                                               NPR_PREPARE_VALUE :
                                           step.format == gpu::TextureFormat::SFLOAT_16_16 ?
                                               NPR_PREPARE_VECTOR : NPR_PREPARE;
        prepare.shader_set(inst_.shaders.static_shader_get(prepare_shader));
        prepare.bind_texture("region_tx", result.region->coverage.gpu_texture());
        prepare.bind_image("target_img", result.texture->gpu_texture());
        prepare.bind_ssbo("draw_args", &tiles->command);
        prepare.push_constant("reset_command", classify_region);
        prepare.dispatch(grid);
        prepare.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_SHADER_STORAGE);
        inst_.manager->submit(prepare);
      }
      if (classify_region) {
        ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, "Tiles");
        PassSimple classify("NPR.Region.Classify");
        classify.init();
        classify.shader_set(inst_.shaders.static_shader_get(NPR_TILES));
        classify.bind_texture("region_tx", result.region->coverage.gpu_texture());
        classify.push_constant("target_size", result.resolution);
        classify.bind_ssbo("npr_tiles", &tiles->active);
        classify.bind_ssbo("draw_args", &tiles->command);
        classify.dispatch(grid);
        classify.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
        inst_.manager->submit(classify);
      }
      {
        ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, step.node->name);
        inst_.filter_materials.render_local_pass(view, step.shader, npr_radiance_input_tx_, handles,
                                                 *source, *result.texture, result.region->coverage,
                                                 result.region->offsets, origin, size,
                                                 result.resolution, step.node->custom1, *tiles,
                                                 !(step.outputs & 1u) ? -1 :
                                                 step.reference < 0 ? 0 : handles[step.reference].index,
                                                 secondary ? secondary->gpu_texture() : nullptr);
      }
      for (const LocalPlan::Image input : images) {
        Resource &resource = resources[input.producer];
        if (--resource.remaining == 0) {
          if (resource.texture.use_count() == 1) {
            live--;
            live_bytes -= resource.bytes;
          }
          resource.texture.reset();
          resource.region.reset();
        }
      }
    }
    Resource &final_image = resources[plan.result.producer];
    transfer(*final_image.texture, final_image.layer + plan.layer(plan.result),
             *final_image.region, *final_image.region, 0);
    if (&projected == &visible.last() && overlap_size.x > 0) {
      transfer(*final_image.texture, 0, *final_image.region, *final_image.region, -1);
    }
    if (std::getenv("BLENDER_NPR_GRAPH_STATS")) {
      fprintf(stderr, "NPR_GRAPH id=%u origin=%d,%d size=%dx%d passes=%d peak=%d "
                      "color_bytes=%zu copies=%d\n",
              job.resource_id, origin.x, origin.y, size.x, size.y, int(plan.steps.size()) - 1,
              peak, peak_bytes, copies);
    }
  }
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE);
}

}  // namespace blender::eevee
