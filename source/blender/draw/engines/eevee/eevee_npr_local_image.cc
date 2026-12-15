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
  /* Track sockets per group instance. Multiple nodes may share the same group definition. */
  Vector<const bNode *> groups;
  Vector<Set<const bNodeSocket *>> visited;
  visited.append_as();
  while (root && root->is_directly_linked()) {
    const bNodeLink *link = root->directly_linked_links().first();
    if (!link->is_used()) {
      break;
    }
    const bNode &node = *link->fromnode;
    if (!visited.last().add(root)) {
      inst_.info_append_i18n("Cycle in local NPR image passes");
      return;
    }
    if (node.is_reroute()) {
      root = node.inputs.first();
      continue;
    }
    if (node.is_group()) {
      if (node.is_muted()) {
        root = link->fromsock->internal_link_input();
        continue;
      }
      const bNodeTree *group = reinterpret_cast<const bNodeTree *>(node.id);
      if (!group || groups.contains(&node)) {
        inst_.info_append_i18n("Missing or recursive local NPR image group");
        return;
      }
      group->ensure_topology_cache();
      const bNode *output = group->group_output_node();
      root = output ? output->input_by_identifier(link->fromsock->identifier_ustr()) : nullptr;
      if (!root) {
        inst_.info_append_i18n("Missing local NPR image group output");
        return;
      }
      groups.append(&node);
      visited.append_as();
      continue;
    }
    if (node.is_group_input() && !groups.is_empty()) {
      root = groups.pop_last()->input_by_identifier(link->fromsock->identifier_ustr());
      visited.remove_last();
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
        ops.append({NPR_LOCAL_EXTEND, node.custom1, alpha});
      }
    }
    else {
      ops.append({node.custom2 == 0 ? NPR_LOCAL_BLUR_X : NPR_LOCAL_BLUR_Y, node.custom1, 1.0f});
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
  struct Region {
    const LocalImageJob *job;
    int2 origin;
    int2 end;
    const LocalImageOp *last_extend;
    bool track_source;
  };
  Vector<Region> regions;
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
    const LocalImageOp *last_extend = nullptr;
    for (const LocalImageOp &op : job.ops) {
      track_source |= op.material != nullptr;
      if (op.type == NPR_LOCAL_EXTEND) {
        last_extend = &op;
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
    regions.append({&job, origin, end, last_extend, track_source});
  }
  if (regions.is_empty()) {
    return;
  }

  /* Only regions that intersect another job need a separate ownership pass. Keep a
   * single pooled rectangle around intersections, leaving isolated objects on the fast path. */
  std::sort(regions.begin(), regions.end(), [](const Region &a, const Region &b) {
    return a.origin.x < b.origin.x;
  });
  int2 overlap_origin = extent, overlap_end(0);
  for (const int i : regions.index_range()) {
    const Region &a = regions[i];
    for (int j = i + 1; j < regions.size() && regions[j].origin.x < a.end.x; j++) {
      const Region &b = regions[j];
      if (!a.last_extend && !b.last_extend) {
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
  const bool has_overlap = overlap_size.x > 0;
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  TextureFromPool winner("NPR.Local.Winner"), overlay("NPR.Local.Overlay");
  const int2 storage_size = math::max(overlap_size, int2(1));
  winner.acquire_2d(storage_size, gpu::TextureFormat::UINT_32, usage);
  overlay.acquire_2d(storage_size, RenderBuffers::color_format, usage);
  if (has_overlap) {
    winner.clear(uint4(0u));
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }

  auto run = [&](const Region &region, const bool nominate, const bool composite) {
    const LocalImageJob &job = *region.job;
    const int2 origin = composite ? overlap_origin : region.origin;
    const int2 size = composite ? overlap_size : region.end - origin;
    const bool competes = region.last_extend && has_overlap &&
                          region.origin.x < overlap_end.x && region.origin.y < overlap_end.y &&
                          region.end.x > overlap_origin.x && region.end.y > overlap_origin.y;
    if (nominate && !competes) {
      return;
    }
    TextureFromPool ping("NPR.Local.Ping"), pong("NPR.Local.Pong"), seeds("NPR.Local.Seeds");
    const int layers = (region.track_source || competes) ? 2 : 1;
    const int2 texture_size = composite ? int2(1) : size;
    ping.acquire_2d_array(texture_size, layers, RenderBuffers::color_format, usage);
    pong.acquire_2d_array(texture_size, layers, RenderBuffers::color_format, usage);
    if (region.last_extend && !composite) {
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
      pass.bind_texture("seed_tx", type == NPR_LOCAL_EXTEND ? seeds.gpu_texture() : source->gpu_texture());
      pass.bind_image("combined_img", buffers.combined_tx);
      pass.bind_image("result_img", type == NPR_LOCAL_SEED ? seeds.gpu_texture() : target->gpu_texture());
      pass.bind_image("winner_img", winner);
      pass.bind_image("overlay_img", overlay);
      pass.push_constant("overlap_origin", overlap_origin);
      pass.push_constant("overlap_size", overlap_size);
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
      if (type != NPR_LOCAL_SEED) {
        std::swap(source, target);
      }
    };
    if (composite) {
      dispatch(NPR_LOCAL_COMPOSITE, 0, 1.0f);
      return;
    }
    dispatch(NPR_LOCAL_EXTRACT, 0, 1.0f);
    for (const LocalImageOp &op : job.ops) {
      /* Shading and blur preserve coverage. Ownership depends only on the Extend operations. */
      if (nominate && op.type != NPR_LOCAL_EXTEND) {
        continue;
      }
      if (op.material) {
        inst_.filter_materials.render_local_pass(
            view, op.material, *source, *target, origin, size, op.domain);
        std::swap(source, target);
        continue;
      }
      if (op.type == NPR_LOCAL_EXTEND) {
        dispatch(NPR_LOCAL_SEED, op.radius, op.opacity);
      }
      dispatch(op.type, op.radius, op.opacity);
      if (competes && &op == region.last_extend && !nominate) {
        dispatch(NPR_LOCAL_SELECT, 0, 1.0f);
      }
    }
    dispatch(nominate ? NPR_LOCAL_NOMINATE : NPR_LOCAL_RESOLVE, 0, 1.0f);
  };
  if (has_overlap) {
    for (const Region &region : regions) {
      run(region, true, false);
    }
  }
  for (const Region &region : regions) {
    run(region, false, false);
  }
  if (has_overlap) {
    run(regions.first(), false, true);
  }
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE);
}

}  // namespace blender::eevee
