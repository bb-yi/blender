/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include "BKE_attribute.hh"
#include "BLI_bounds.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "DNA_mesh_types.h"
#include "NOD_npr_capture.hh"
#include "draw_cache.hh"
#include "draw_common.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

struct DeferredLayer::LocalPlan {
  struct Step : nodes::npr::Plan::Step {
    GPUMaterial *shader = nullptr;
    gpu::TextureFormat storage_format = RenderBuffers::color_format;
    Vector<FilterGraphInputHandleData> handles;
    Vector<int> additional_inputs;
    int storage = 0;
    int consumers = 0;
  };
  Vector<Step> steps;
  Vector<const GPUMaterialAttribute *> attributes;
  int geometry = -1;
  int padding = 0;

  bool compile(Instance &inst, blender::Material &material, bNodeTree &tree)
  {
    const nodes::npr::Plan &plan = *inst.materials.node_tree_info_get(&material).capture_plan;
    if (!plan.error.empty() || plan.steps.is_empty()) {
      return false;
    }
    geometry = plan.geometry;
    steps.resize(plan.steps.size());
    for (const int i : steps.index_range().drop_front(1)) {
      Step &step = steps[i];
      static_cast<nodes::npr::Plan::Step &>(step) = plan.steps[i];
      step.storage = i;
      if (i == geometry) {
        continue;
      }
      if (step.inputs.size() > FILTER_GRAPH_INPUT_MAX) {
        inst.info_append_i18n("NPR capture '{}': too many image inputs", step.name);
        return false;
      }
      padding = math::max(padding, step.padding);
      if (step.inputs.is_empty()) {
        steps[0].consumers++;
      }
      const int reference = step.inputs.is_empty() ? 0 : step.inputs.first();
      for (const int producer : step.inputs) {
        Step &input = steps[producer];
        input.consumers++;
        FilterGraphInputHandleData handle = {};
        handle.type = TEX_HANDLE_FILTER_GRAPH_TEXTURE;
        handle.source_kind = input.format == nodes::npr::ImageFormat::Color ?
                                 FILTER_GRAPH_SOURCE_INTERMEDIATE : FILTER_GRAPH_SOURCE_DATA;
        if (input.storage != steps[reference].storage) {
          int binding = 0;
          for (const int other : step.additional_inputs) {
            if (steps[other].storage == input.storage) {
              break;
            }
            binding++;
          }
          if (binding == step.additional_inputs.size()) {
            step.additional_inputs.append(producer);
          }
          handle.index = (binding + 1) * FILTER_GRAPH_OUTPUT_MAX;
        }
        step.handles.append(handle);
      }
      if (step.radius >= 0) {
        step.storage = steps[reference].storage;
        step.storage_format = steps[reference].storage_format;
        continue;
      }
      step.storage_format = ShaderModule::npr_image_format(int(step.format));
      step.shader = inst.filter_materials.sync_local_pass(
          &material, &tree, i, step.additional_inputs.size());
      if (!step.shader) {
        return false;
      }
      inst.pipelines.needs_npr_emission |= GPU_material_flag_get(step.shader, GPU_MATFLAG_NPR_EMISSION);
      inst.pipelines.needs_pt_components |= inst.path_tracing.enabled() &&
                                            (GPU_material_npr_features_get(step.shader) &
                                             GPU_MAT_NPR_DEFERRED_LIGHT);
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
            inst.info_append_i18n("NPR Pass '{}': too many mesh attributes", step.name.c_str());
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

Span<const GPUMaterialAttribute *> DeferredPipeline::prepare_capture(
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
  if (std::none_of(materials.materials.begin(), materials.materials.end(), [](const Material &material) {
        return material.local_image_tree != nullptr;
      })) {
    return;
  }
  const Mesh &mesh = DRW_object_get_data_for_drawing<Mesh>(*object.object);
  const std::optional<Bounds<float3>> bounds = mesh.bounds_min_max();
  if (!bounds) {
    return;
  }
  const bool multiple = materials.materials.size() > 1;
  /* Match the evaluated face slots used by the draw batches. Accumulate all slots in one
   * traversal, including disconnected parts that share a capture tree. Instance transforms
   * are applied later. Edit and sculpt drawing can use separate geometry. */
  Map<const bNodeTree *, Bounds<float3>> regions;
  const bool by_slot = multiple && object.object->mode == OB_MODE_OBJECT && mesh.faces_num > 0;
  if (by_slot) {
    const auto faces = mesh.faces();
    const Span<int> corners = mesh.corner_verts();
    const Span<float3> positions = mesh.vert_positions();
    const VArray<int> slots = *mesh.attributes().lookup_or_default<int>(
        "material_index", bke::AttrDomain::Face, 0);
    for (const int face : faces.index_range()) {
      const int slot = std::clamp(slots[face], 0, int(materials.materials.size()) - 1);
      const bNodeTree *tree = materials.materials[slot].local_image_tree;
      if (!tree) {
        continue;
      }
      const Span<int> verts = corners.slice(faces[face]);
      Bounds<float3> &box = regions.lookup_or_add_cb(tree, [&]() {
        return Bounds<float3>(positions[verts.first()], positions[verts.first()]);
      });
      for (const int vertex : verts) {
        math::min_max(positions[vertex], box.min, box.max);
      }
    }
  }
  Set<const bNodeTree *> seen;
  for (const Material &material : materials.materials) {
    const bNodeTree *tree = material.local_image_tree;
    if (!tree || !seen.add(tree)) {
      continue;
    }
    const Bounds<float3> *box = by_slot ? regions.lookup_ptr(tree) : &*bounds;
    if (box) {
      const uint tree_id = multiple ? material.local_image_id : 0;
      opaque_layer_.sync_local_tree(object, material, tree_id, *box);
    }
  }
}

void DeferredLayer::sync_local_tree(const ObjectHandle &object,
                                    const Material &material,
                                    const uint tree_id,
                                    const Bounds<float3> &bounds)
{
  const auto &plan = local_plans_.lookup(material.local_image_tree);
  if (!plan) {
    return;
  }
  needs_local_owner_ |= tree_id != 0;
  for (const int i : IndexRange(object.instances_count())) {
    /* Resource indices may be reordered across frames. Use persistent instance identity. */
    uint owner = 0;
    if (inst_.is_viewport() && plan->steps.last().padding > 0) {
      const uint64_t key = draw::ObjectKey(object, i).hash();
      owner = (uint(key ^ (key >> 32)) * 2654435761u + tree_id * 2246822519u) >> 25;
    }
    local_images_.append({object.res_handle.sub_handle(i).index(),
                          owner,
                          tree_id,
                          object.object_to_world(i),
                          bounds,
                          plan});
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
  auto &motion = buffers.extension_motion;
  if (inst_.motion_blur.postfx_enabled() || inst_.film.reprojects_history()) {
    int2 lo = extent, hi(0);
    for (const ProjectedJob &job : visible) {
      if (job.job->plan->steps.last().padding > 0) {
        lo = math::min(lo, job.origin);
        hi = math::max(hi, job.end);
      }
    }
    if (hi.x > lo.x && hi.y > lo.y) {
      /* Jittered projections fluctuate by one pixel. Avoid reallocating for each
       * shutter sample while keeping the crop bounded by the render extent. */
      const int2 size = math::min(extent, math::divide_ceil(hi - lo + 1, int2(4)) * 4);
      motion.allocate(lo, size);
    }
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
      int2 resolution;
      /* Texel centers map onto a grid fixed in screen space, independent of downstream padding. */
      float4 grid = float4(1, 1, 0, 0);
      int remaining;
      size_t bytes = 0;
    };
    Array<Resource> resources(plan.steps.size());
    auto surface = std::make_shared<Region>();
    surface->coverage.acquire_2d(size, gpu::TextureFormat::UINT_8, usage);
    surface->offsets.acquire_2d(int2(1), gpu::TextureFormat::SINT_16_16, usage);
    auto transfer = [&](Texture &image, int layer, Region &input, Region &output, int radius,
                        bool geometry = false, Region *other = nullptr) {
      const char *operation = other ? "Union" : radius > 0 ? "Extend" : (layer < 0 ? "Extract" : "Composite");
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
      pass.bind_image("extension_img", motion.input);
      pass.push_constant("extension_origin", motion.origin);
      pass.push_constant("extension_owner", int(job.motion_owner));
      /* Only extraction writes this RGBA storage image. Numeric inputs are sampled only. */
      pass.bind_image("result_img", layer < 0 ? image.gpu_texture() : buffers.rp_color_tx.gpu_texture());
      pass.bind_texture("depth_tx", &buffers.depth_tx);
      pass.bind_texture("coverage_tx", input.coverage.gpu_texture());
      pass.bind_texture("offset_tx", input.offsets.gpu_texture());
      pass.bind_texture("row_mask_tx", other ? other->coverage.gpu_texture() :
                                         radius > 0 ? mask.gpu_texture() : input.coverage.gpu_texture());
      pass.bind_texture("other_offset_tx", other ? other->offsets.gpu_texture() : input.offsets.gpu_texture());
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
      pass.dispatch(math::divide_ceil(radius == -1 ? overlap_size : size, int2(8)));
      inst_.manager->submit(pass);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    };
    int live = 0, peak = 0, max_inputs = 0;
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
      const int reference = step.inputs.is_empty() ? 0 : step.inputs.first();
      if (!extract) {
        result.region = resources[reference].region;
      }
      if (step.radius >= 0) {
        Resource &input = resources[reference];
        /* The transparent area already exists in the padded image. Only the region changes. */
        result.texture = input.texture;
        result.bytes = input.bytes;
        result.grid = input.grid;
        result.resolution = input.resolution;
        if (step.radius > 0) {
          result.region = std::make_shared<Region>();
          result.region->coverage.acquire_2d(size, gpu::TextureFormat::UINT_8, usage);
          result.region->offsets.acquire_2d(size, gpu::TextureFormat::SINT_16_16, usage);
          transfer(*result.texture, 0, *input.region, *result.region, step.radius);
        }
        if (--input.remaining == 0) {
          input.texture.reset();
          input.region.reset();
        }
        continue;
      }
      Vector<gpu::Texture *> region_inputs;
      if (!extract) {
        /* The surface is a subset of every region. Only distinct extended masks need merging. */
        Set<const Region *> seen;
        result.region = surface;
        for (const int j : step.inputs.index_range()) {
          const Resource &image = resources[step.inputs[j]];
          const float2 step_px(image.grid.x, image.grid.y);
          const float2 offset_px(image.grid.z, image.grid.w);
          const float2 inv = 1.0f / (step_px * float2(image.resolution));
          handles[j].parameter = float4(inv.x, inv.y, -offset_px.x * inv.x, -offset_px.y * inv.y);
          if (image.region == surface || !seen.add(image.region.get())) {
            continue;
          }
          if (result.region == surface) {
            result.region = image.region;
            continue;
          }
          auto combined = std::make_shared<Region>();
          combined->coverage.acquire_2d(size, gpu::TextureFormat::UINT_8, usage);
          combined->offsets.acquire_2d(size, gpu::TextureFormat::SINT_16_16, usage);
          transfer(*image.texture, 0, *result.region, *combined, -2, false, image.region.get());
          result.region = std::move(combined);
        }
        for (const int j : step.region_queries) {
          region_inputs.append(resources[step.inputs[j]].region->offsets.gpu_texture());
        }
        if (step.scale != 1.0f) {
          const float2 start = math::ceil(float2(origin) * step.scale - 0.5f);
          const float2 end = math::ceil(float2(origin + size) * step.scale - 0.5f);
          for (int axis = 0; axis < 2; axis++) {
            const int count = int(end[axis] - start[axis]);
            result.resolution[axis] = math::max(count, 1);
            result.grid[axis] = count > 0 ? 1.0f / step.scale : float(size[axis]);
            result.grid[axis + 2] = count > 0 ? start[axis] / step.scale - origin[axis] : 0.0f;
          }
        }
      }
      {
        ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, "Acquire");
        result.texture = std::make_shared<TextureFromPool>("NPR.Graph.Image");
        result.texture->acquire_2d_array(result.resolution, 1, step.storage_format, usage);
      }
      live++;
      peak = math::max(peak, live);
      result.bytes = color_bytes(result.resolution, 1, step.storage_format);
      live_bytes += result.bytes;
      peak_bytes = math::max(peak_bytes, live_bytes);
      if (extract) {
        transfer(*result.texture, -1, *surface, *surface, 0, i == plan.geometry);
        continue;
      }
      Texture *source = resources[reference].texture.get();
      Vector<gpu::Texture *> additional_inputs;
      for (const int producer : step.additional_inputs) {
        additional_inputs.append(resources[producer].texture->gpu_texture());
      }
      max_inputs = math::max(max_inputs, 1 + int(additional_inputs.size()));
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
        const eShaderType prepare_shader = step.storage_format == gpu::TextureFormat::SFLOAT_16 ?
                                               NPR_PREPARE_VALUE :
                                           step.storage_format == gpu::TextureFormat::SFLOAT_16_16 ?
                                               NPR_PREPARE_VECTOR : NPR_PREPARE;
        prepare.shader_set(inst_.shaders.static_shader_get(prepare_shader));
        prepare.bind_texture("region_tx", result.region->coverage.gpu_texture());
        prepare.bind_image("target_img", result.texture->gpu_texture());
        prepare.bind_ssbo("draw_args", &tiles->command);
        prepare.push_constant("capture_grid", result.grid);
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
        classify.push_constant("capture_grid", result.grid);
        classify.push_constant("target_size", result.resolution);
        classify.bind_ssbo("npr_tiles", &tiles->active);
        classify.bind_ssbo("draw_args", &tiles->command);
        classify.dispatch(grid);
        classify.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
        inst_.manager->submit(classify);
      }
      {
        ScopedTelemetrySample time(inst_.telemetry, TelemetryStageId::NPRGraphWork, step.name.c_str());
        inst_.filter_materials.render_local_pass(view, step.shader, npr_radiance_input_tx_, handles,
                                                 *source, *result.texture, result.region->coverage,
                                                 result.region->offsets, origin,
                                                 result.resolution, result.grid, *tiles,
                                                 region_inputs, additional_inputs);
      }
      const int surface_id = 0;
      const Span<int> dependencies = step.inputs.is_empty() ? Span<int>(&surface_id, 1) :
                                                              step.inputs.as_span();
      for (const int producer : dependencies) {
        Resource &resource = resources[producer];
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
    Resource &final_image = resources.last();
    transfer(*final_image.texture, 0,
             *final_image.region, *final_image.region, 0);
    if (&projected == &visible.last() && overlap_size.x > 0) {
      transfer(*final_image.texture, 0, *final_image.region, *final_image.region, -1);
    }
    if (std::getenv("BLENDER_NPR_GRAPH_STATS")) {
      fprintf(stderr, "NPR_GRAPH id=%u origin=%d,%d size=%dx%d passes=%d peak=%d "
                      "color_bytes=%zu max_input_textures=%d\n",
              job.resource_id, origin.x, origin.y, size.x, size.y, int(plan.steps.size()) - 1,
              peak, peak_bytes, max_inputs);
    }
  }
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE);
}

}  // namespace blender::eevee
