/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>

#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "DEG_depsgraph_query.hh"
#include "NOD_shader.h"
#include "eevee_decal.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

void DecalModule::begin_sync()
{
  materials_.clear();
  projectors_.clear();
  pass_.init();
  enabled_ = false;
  /* Receiver variants are chosen before mesh sync. The visible-ID iterator omits hidden
   * prototypes even when Geometry Nodes emits visible instances of them. */
  DEG_foreach_ID(inst_.depsgraph, [&](ID *id) {
    if (!enabled_ && id->id_type() == ID_OB && id_cast<Object *>(id)->type == OB_EMPTY) {
      const Object *object = DEG_get_evaluated(inst_.depsgraph, id_cast<Object *>(id));
      enabled_ = object->is_decal() && object->decal_material;
    }
  });
  if (!enabled_) {
    channels_tx_.free();
    normal_tx_.free();
  }
}

void DecalModule::sync_object(const ObjectRef &ref)
{
  const Object &object = *ref.object;
  blender::Material *material = object.decal_material;
  if (!enabled_ || !material || !material->nodetree || !object.decal_channels ||
      object.decal_opacity == 0.0f)
  {
    return;
  }
  GPUMaterial *gpu_material = materials_.lookup_or_add_cb(material, [&]() -> GPUMaterial * {
    bNodeTree *tree = material->nodetree;
    tree->ensure_topology_cache();
    const bNode *output = ntreeShaderOutputNode(tree, SHD_OUTPUT_EEVEE);
    const bNodeSocket *surface = output ? output->input_by_identifier("Surface"_ustr) : nullptr;
    if (!surface || !surface->link || surface->link->fromnode->type_legacy != SH_NODE_BSDF_PRINCIPLED) {
      inst_.info_append("Decals require a Principled BSDF connected to Material Output");
      return nullptr;
    }
    GPUMaterial *mat = inst_.shaders.material_shader_get(material,
                                                        tree,
                                                        MAT_PIPE_DECAL,
                                                        MAT_GEOM_MESH,
                                                        MAT_PROBE_NONE,
                                                        false,
                                                        inst_.materials.default_surface,
                                                        false);
    if (!mat || GPU_material_status(mat) != GPU_MAT_SUCCESS) {
      inst_.info_append("Decal material failed to compile");
      return nullptr;
    }
    inst_.manager->register_material_resources(mat);
    return mat;
  });
  if (!gpu_material) {
    return;
  }
  ResourceHandleRange handles = inst_.manager->unique_handle(ref);
  inst_.manager->extract_object_attributes(handles, ref, gpu_material);
  for (const int i : IndexRange(handles.id_range().size())) {
    projectors_.append({ObjectKey(ref, i),
                        gpu_material,
                        uint(handles.sub_handle(i).raw()),
                        object.decal_sort_order,
                        object.decal_channels,
                        float3(object.decal_size),
                        float4(object.decal_opacity,
                               object.decal_edge_fade,
                               object.decal_angle_fade,
                               object.decal_screen_fade)});
  }
}

void DecalModule::end_sync()
{
  if (!has_draws()) {
    return;
  }
  std::sort(projectors_.begin(), projectors_.end(), [](const Projector &a, const Projector &b) {
    return a.order == b.order ? a.key.stable_less_than(b.key) : a.order < b.order;
  });
  pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ALPHA_PREMUL);
  pass_.bind_resources(inst_.uniform_data);
  pass_.bind_resources(inst_.sampling);
  pass_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass_.bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.depth_tx);
  pass_.bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
  GPUMaterial *last_material = nullptr;
  /* PassSimple expands resource ranges into separate draws. Keep alpha ordering and use a
   * single procedural draw for each contiguous run of matching projector state. */
  for (int64_t first = 0; first < projectors_.size();) {
    const Projector &item = projectors_[first];
    int64_t end = first + 1;
    while (end < projectors_.size()) {
      const Projector &next = projectors_[end];
      if (next.resource != item.resource + (end - first) || next.material != item.material ||
          next.channels != item.channels || next.size != item.size || next.fade != item.fade)
      {
        break;
      }
      end++;
    }
    if (item.material != last_material) {
      pass_.material_set(*inst_.manager, item.material, true, inst_.anisotropic_filtering);
      last_material = item.material;
    }
    pass_.push_constant("decal_size", item.size);
    pass_.push_constant("decal_fade", item.fade);
    pass_.push_constant("decal_channels", item.channels);
    pass_.draw_procedural(GPU_PRIM_TRIS, 1, uint(end - first) * 6, 0, ResourceID(item.resource));
    first = end;
  }
}

void DecalModule::render(View &view, int2 extent, bool opaque)
{
  if (!enabled_) {
    return;
  }
  const bool draw = opaque && has_draws();
  const int2 size = draw ? extent : int2(1);
  constexpr auto usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;
  channels_tx_.ensure_2d_array(gpu::TextureFormat::UNORM_8_8_8_8, size, 4, usage);
  channels_tx_.ensure_layer_views();
  normal_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, size, usage);
  fb_.ensure(GPU_ATTACHMENT_NONE,
             GPU_ATTACHMENT_TEXTURE_LAYER(channels_tx_.layer_view(0), 0),
             GPU_ATTACHMENT_TEXTURE_LAYER(channels_tx_.layer_view(1), 0),
             GPU_ATTACHMENT_TEXTURE_LAYER(channels_tx_.layer_view(2), 0),
             GPU_ATTACHMENT_TEXTURE_LAYER(channels_tx_.layer_view(3), 0),
             GPU_ATTACHMENT_TEXTURE(normal_tx_));
  fb_.bind();
  fb_.clear_color(float4(0.0f));
  if (draw) {
    inst_.manager->submit(pass_, view);
  }
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
}

}  // namespace blender::eevee
