/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "DNA_mesh_types.h"
#include "draw_cache.hh"
#include "draw_common.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

void DeferredPipeline::sync_local_images(const ObjectHandle &object, const MaterialArray &materials)
{
  Set<const bNodeTree *> seen;
  for (const Material &material : materials.materials) {
    bNodeTree *tree = material.local_image_tree;
    if (!tree || !seen.add(tree)) {
      continue;
    }
    tree->ensure_topology_cache();
    for (const bNode *node : tree->nodes_by_type("ShaderNodeNPR_Output"_ustr)) {
      const bNodeSocket *socket = node->input_by_identifier("Passes"_ustr);
      if (socket && socket->is_directly_linked() && !node->is_muted()) {
        const uint tree_id = materials.materials.size() > 1 ? material.local_image_id : 0;
        opaque_layer_.sync_local_tree(object, socket, tree_id);
      }
      break;
    }
  }
}

void DeferredLayer::sync_local_tree(const ObjectHandle &object, const bNodeSocket *root,
                                    const uint tree_id)
{
  Vector<LocalImageOp, 4> ops;
  Set<const bNode *> visited;
  while (root && root->is_directly_linked()) {
    const bNodeLink *link = root->directly_linked_links().first();
    if (!link->is_used()) {
      break;
    }
    const bNode &node = *link->fromnode;
    if (!visited.add(&node)) {
      inst_.info_append_i18n("Cycle in local NPR image passes");
      return;
    }
    if (node.is_reroute()) {
      root = node.inputs.first();
      continue;
    }
    if (!ELEM(node.type_legacy, SH_NODE_NPR_IMAGE_EXTEND, SH_NODE_NPR_IMAGE_BLUR,
              SH_NODE_NPR_IMAGE_PASS)) {
      inst_.info_append_i18n("Connect a local NPR image pass to Passes");
      return;
    }
    root = node.inputs.first();
    if (node.is_muted()) {
      continue;
    }
    if (node.type_legacy == SH_NODE_NPR_IMAGE_PASS) {
      auto *material = reinterpret_cast<blender::Material *>(node.id);
      if (!inst_.filter_materials.sync_local_pass(material)) {
        return;
      }
      ops.append({SH_NODE_NPR_IMAGE_PASS, 0, 1.0f, material, node.custom1});
      continue;
    }
    if (node.custom1 == 0) {
      continue;
    }
    if (node.type_legacy == SH_NODE_NPR_IMAGE_EXTEND) {
      const bNodeSocket &opacity = node.input_socket(1);
      if (opacity.is_directly_linked()) {
        inst_.info_append_i18n("Local NPR extension requires a constant opacity");
        return;
      }
      const float alpha = math::clamp(opacity.default_value_typed<bNodeSocketValueFloat>()->value,
                                      0.0f, 1.0f);
      if (alpha > 0.0f) {
        ops.append({2, node.custom1, alpha});
      }
    }
    else {
      ops.append({3 + node.custom2, node.custom1, 1.0f});
    }
  }
  if (ops.is_empty()) {
    return;
  }
  std::reverse(ops.begin(), ops.end());
  const Mesh &mesh = DRW_object_get_data_for_drawing<Mesh>(*object.object);
  const std::optional<Bounds<float3>> bounds = mesh.bounds_min_max();
  if (!bounds) {
    return;
  }
  needs_local_owner_ |= tree_id != 0;
  for (const int i : IndexRange(object.instances_count())) {
    local_images_.append(
        {object.res_handle.sub_handle(i).index(), tree_id, object.object_to_world(i), *bounds, ops});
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
    int padding = 0;
    bool track_source = false;
    for (const LocalImageOp &op : job.ops) {
      track_source |= op.material != nullptr;
      if (op.type == 2) {
        track_source |= padding > 0;
        padding += op.radius;
      }
    }
    const int2 origin = math::max(int2(math::floor(math::max(lo, float2(0)) * float2(extent))) -
                                      int2(padding), int2(0));
    const int2 end = math::min(int2(math::ceil(math::min(hi, float2(1)) * float2(extent))) +
                                   int2(padding), extent);
    const int2 size = end - origin;
    if (size.x <= 0 || size.y <= 0) {
      continue;
    }
    if (std::getenv("BLENDER_NPR_LOCAL_DEBUG")) {
      fprintf(stderr, "NPR_LOCAL_ROI id=%u origin=%d,%d size=%dx%d view=%dx%d ops=%d\n",
              job.resource_id, origin.x, origin.y, size.x, size.y, extent.x, extent.y,
              int(job.ops.size()));
    }
    TextureFromPool ping("NPR.Local.Ping"), pong("NPR.Local.Pong"), seeds("NPR.Local.Seeds");
    const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
    const int layers = track_source ? 2 : 1;
    ping.acquire_2d_array(size, layers, RenderBuffers::color_format, usage);
    pong.acquire_2d_array(size, layers, RenderBuffers::color_format, usage);
    if (padding > 0) {
      seeds.acquire_2d_array(size, 1, RenderBuffers::color_format, usage);
    }
    Texture *source = std::addressof(pong);
    Texture *target = std::addressof(ping);
    auto dispatch = [&](int type, int radius, float opacity) {
      PassSimple pass("NPR.Local.Image");
      pass.init();
      pass.shader_set(shader);
      pass.bind_texture("instance_tx", &buffers.hwrt_receiver_id_tx);
      pass.bind_texture("owner_tx", owner ? owner : buffers.hwrt_receiver_id_tx.gpu_texture());
      pass.bind_texture("depth_tx", &buffers.depth_tx);
      pass.bind_texture("source_tx", source->gpu_texture());
      pass.bind_texture("seed_tx", type == 2 ? seeds.gpu_texture() : source->gpu_texture());
      pass.bind_image("combined_img", buffers.combined_tx);
      pass.bind_image("result_img", type == 1 ? seeds.gpu_texture() : target->gpu_texture());
      pass.push_constant("origin", origin);
      pass.push_constant("roi_size", size);
      pass.push_constant("instance_id", int(job.resource_id));
      pass.push_constant("tree_id", int(job.tree_id));
      pass.push_constant("operation", type);
      pass.push_constant("radius", radius);
      pass.push_constant("opacity", opacity);
      pass.dispatch(math::divide_ceil(size, int2(8)));
      inst_.manager->submit(pass);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
      if (type != 1) {
        std::swap(source, target);
      }
    };
    dispatch(0, 0, 1.0f);
    for (const LocalImageOp &op : job.ops) {
      if (op.material) {
        inst_.filter_materials.render_local_pass(
            view, op.material, *source, *target, origin, size, op.domain);
        std::swap(source, target);
        continue;
      }
      if (op.type == 2) {
        dispatch(1, op.radius, op.opacity);
      }
      dispatch(op.type, op.radius, op.opacity);
    }
    dispatch(5, 0, 1.0f);
  }
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE);
}

}  // namespace blender::eevee
