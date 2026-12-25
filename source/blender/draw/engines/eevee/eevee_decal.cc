/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>

#include "BKE_object.hh"
#include "BLI_math_vector.hh"
#include "BLT_translation.hh"
#include "DEG_depsgraph_light_linking.hh"
#include "DEG_depsgraph_query.hh"
#include "DRW_render.hh"
#include "GPU_capabilities.hh"
#include "draw_cache_impl.hh"
#include "draw_context_private.hh"
#include "eevee_decal.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

void DecalModule::begin_sync()
{
  materials_.clear();
  mesh_materials_.clear();
  ortho_materials_.clear();
  projectors_.clear();
  final_color_projectors_.clear();
  pass_.init();
  final_color_pass_.init();
  draw_count_ = 0;
  final_color_draw_count_ = 0;
  enabled_ = false;
  closure_bits_ = CLOSURE_NONE;
  /* Receiver variants are chosen before mesh sync. The visible-ID iterator omits hidden
   * prototypes even when Geometry Nodes emits visible instances of them. */
  DEG_foreach_ID(inst_.depsgraph, [&](ID *id) {
    if (!enabled_ && id->id_type() == ID_OB && id_cast<Object *>(id)->type == OB_EMPTY) {
      const Object *object = DEG_get_evaluated(inst_.depsgraph, id_cast<Object *>(id));
      enabled_ = object->is_decal() && object->decal_material;
    }
  });
}

void DecalModule::sync_object(const ObjectRef &ref)
{
  const Object &object = *ref.object;
  blender::Material *material = object.decal_material;
  if (!enabled_ || !material || !material->nodetree ||
      object.decal_opacity == 0.0f)
  {
    return;
  }
  const bool use_mesh = object.decal_mode == DECAL_MESH;
  Mesh *mesh = nullptr;
  if (use_mesh) {
    if (!object.decal_source || !ELEM(object.decal_source->type, OB_MESH, OB_CURVES_LEGACY)) {
      return;
    }
    mesh = BKE_object_get_evaluated_mesh_no_subsurf(object.decal_source);
    if (!mesh) {
      return;
    }
  }
  const bool ortho = use_mesh && object.decal_mesh_projection == DECAL_MESH_ORTHOGRAPHIC;
  const eMaterialPipeline pipeline = ortho ? MAT_PIPE_ORTHO_DECAL :
                                     use_mesh ? MAT_PIPE_MESH_DECAL : MAT_PIPE_DECAL;
  auto &materials = ortho ? ortho_materials_ : use_mesh ? mesh_materials_ : materials_;
  GPUMaterial *gpu_material = materials.lookup_or_add_cb(material, [&]() -> GPUMaterial * {
    bNodeTree *tree = material->nodetree;
    ShaderModule::MaterialShaderRequest request;
    request.pipeline_type = pipeline;
    request.geometry_type = MAT_GEOM_MESH;
    request.probe_capture = MAT_PROBE_NONE;
    request.default_mat = inst_.materials.default_surface;
    request.use_outline = false;
    GPUMaterial *mat = inst_.shaders.material_shader_get(material, tree, request);
    if (!mat || GPU_material_status(mat) != GPU_MAT_SUCCESS) {
      inst_.info_append(RPT_("Decal material failed to compile"));
      return nullptr;
    }
    const eClosureBits bits = shader_closure_bits_from_flag(mat);
    if ((bits & (CLOSURE_TRANSMISSION | CLOSURE_SHADER_TO_RGBA)) ||
        GPU_material_principled_npr_v2_has(mat))
    {
      inst_.info_append(RPT_("Decal material uses unsupported transmission, SSS, Shader to RGB or NPR"));
      return nullptr;
    }
    inst_.manager->register_material_resources(mat);
    return mat;
  });
  if (!gpu_material) {
    return;
  }
  const DecalSettings &defaults = material->decal_settings;
  const bool override_final = (object.decal_override & DECAL_FINAL_COLOR) != 0;
  const DecalSettings &final_settings = override_final ? object.decal_settings : defaults;
  const bool is_final_color = final_settings.target == DECAL_TARGET_FINAL_COLOR;
  const auto settings = [&](int bit) -> const DecalSettings & {
    return (object.decal_override & bit) ? object.decal_settings : defaults;
  };
  const auto factor = [&](int bit, float DecalSettings::*member) {
    const DecalSettings &s = settings(bit);
    if (!defaults.use_channels && !(object.decal_override & bit)) {
      return 1.0f;
    }
    return (s.channels & bit) ? s.*member : 0.0f;
  };
  float4 influence(0.0f);
  float2 opacity(object.decal_opacity, 0.0f);
  int channels = 0;
  int modes = 0;
  if (is_final_color) {
    channels = DECAL_FINAL_COLOR;
    modes = 16 | ((int(final_settings.color_blend) & 7) << 5);
  }
  else {
    influence = float4(factor(DECAL_COLOR, &DecalSettings::diffuse),
                       factor(DECAL_ROUGHNESS, &DecalSettings::roughness),
                       factor(DECAL_REFLECTION, &DecalSettings::reflection),
                       factor(DECAL_NORMAL, &DecalSettings::normal));
    opacity = float2(object.decal_opacity, factor(DECAL_EMISSION, &DecalSettings::emission));
    for (int i = 0; i < 4; i++) {
      channels |= influence[i] > 0.0f ? 1 << i : 0;
    }
    channels |= opacity.y > 0.0f ? DECAL_EMISSION : 0;
    if (!channels) {
      return;
    }
    closure_bits_ |= shader_closure_bits_from_flag(gpu_material) &
                     (CLOSURE_DIFFUSE | CLOSURE_REFLECTION | CLOSURE_CLEARCOAT | CLOSURE_EMISSION);
    /* Emission is composited separately. Only effective surface overrides need per-lobe mixing. */
    modes = int(defaults.use_channels || influence != float4(1.0f)) |
            (int(settings(DECAL_NORMAL).combine_normal) << 1) |
            (int(settings(DECAL_EMISSION).add_emission) << 2);
  }
  Span<gpu::Batch *> mesh_batches;
  if (mesh) {
    Mesh &draw_mesh = DRW_mesh_get_for_drawing(*mesh);
    draw::DRW_mesh_batch_cache_validate(draw_mesh);
    mesh_batches = draw::DRW_mesh_batch_cache_get_surface_shaded(
        *object.decal_source, draw_mesh, {gpu_material});
    if (mesh_batches.is_empty()) {
      return;
    }
    draw::drw_batch_cache_generate_requested_delayed(object.decal_source);
  }
  ResourceHandleRange handles = use_mesh ? inst_.manager->mesh_decal_handle(ref) :
                                           inst_.manager->unique_handle(ref);
  inst_.manager->extract_object_attributes(handles, ref, gpu_material);
  const float3 limits = ortho ? float3(object.decal_depth_front,
                                      object.decal_depth_back,
                                      std::cos(object.decal_angle_fade)) :
                                float3(0.0f);
  Vector<Projector> &target_projectors = is_final_color ? final_color_projectors_ : projectors_;
  for (const int i : IndexRange(handles.id_range().size())) {
    const float4x4 matrix = ref.object_to_world(i);
    const float3 size = use_mesh ? float3(0.0f) : float3(object.decal_size);
    const float3 radius = (math::abs(matrix.x_axis()) * size.x +
                           math::abs(matrix.y_axis()) * size.y +
                           math::abs(matrix.z_axis()) * size.z) * 0.5f;
    target_projectors.append({ObjectKey(ref, i), gpu_material, uint(handles.sub_handle(i).raw()),
                              object.decal_sort_order, channels,
                              object.light_linking && object.light_linking->receiver_collection, size,
                              use_mesh && !ortho ? object.decal_max_distance : 0.0f,
                              ortho ? int(object.decal_projection_axis) : -1, limits,
                              influence, opacity, modes,
                              matrix.location(), radius, mesh_batches});
  }
}

void DecalModule::build_pass(draw::PassSimple &pass,
                             Vector<Projector> &projectors,
                             draw::StorageArrayBuffer<uint, 128> &sorted_ids,
                             int &draw_count)
{
  if (projectors.is_empty()) {
    return;
  }
  std::sort(projectors.begin(), projectors.end(), [](const Projector &a, const Projector &b) {
    return a.order == b.order ? a.key.stable_less_than(b.key) : a.order < b.order;
  });
  /* GN can interleave several prototypes. Index draw resources in sorted decal order
   * so those instances can still share a draw without changing their blend order. */
  sorted_ids.trim_to_next_power_of_2(projectors.size());
  for (const int64_t i : projectors.index_range()) {
    sorted_ids.get_or_resize(i) = ResourceID(projectors[i].resource).index();
  }
  sorted_ids.push_update();
  pass.bind_ssbo(DRW_RESOURCE_ID_SLOT, &sorted_ids);
  pass.bind_ssbo(DECAL_LINK_BUF_SLOT, &link_words_);
  /* The framebuffer is attachmentless. A nonzero write mask keeps rasterization enabled
   * on OpenGL, where GPU_WRITE_NONE translates to GL_RASTERIZER_DISCARD. */
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
  pass.bind_image(GBUF_HEADER_SLOT, &inst_.gbuffer.header_tx);
  pass.bind_image(GBUF_CLOSURE_SLOT, &inst_.gbuffer.closure_tx);
  pass.bind_image(GBUF_NORMAL_SLOT, &inst_.gbuffer.normal_tx);
  pass.bind_image(DECAL_RADIANCE_SLOT, &inst_.render_buffers.combined_tx);
  pass.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
  pass.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.sampling);
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.depth_tx);
  pass.bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
  GPUMaterial *last_material = nullptr;
  /* One command per compatible run. The vertex shaders index sorted_ids directly. */
  for (int64_t first = 0; first < projectors.size();) {
    const Projector &item = projectors[first];
    int64_t end = first + 1;
    while (end < projectors.size()) {
      const Projector &next = projectors[end];
      if (next.material != item.material ||
          next.channels != item.channels || next.size != item.size || next.influence != item.influence ||
          next.opacity != item.opacity || next.modes != item.modes ||
          next.max_distance != item.max_distance || next.projection_axis != item.projection_axis ||
          next.projection_limits != item.projection_limits || end - first >= 128)
      {
        break;
      }
      if (!item.mesh_batches.is_empty()) {
        /* Preserve instance order across mesh material slots. A single batch can use
         * ordered pixel interlock even when the instances overlap. */
        if (!GPU_fragment_shader_interlock_support() || item.mesh_batches.size() != 1 ||
            next.mesh_batches.data() != item.mesh_batches.data())
        {
          break;
        }
        end++;
        continue;
      }
      /* Only disjoint volumes can update the same images in a single draw. */
      bool overlaps = false;
      for (int64_t j = first; j < end; j++) {
        const Projector &other = projectors[j];
        const float3 distance = math::abs(next.center - other.center);
        const float3 radius = next.radius + other.radius;
        if (distance.x <= radius.x && distance.y <= radius.y && distance.z <= radius.z) {
          overlaps = true;
          break;
        }
      }
      if (overlaps) {
        break;
      }
      end++;
    }
    if (item.material != last_material) {
      pass.material_set(*inst_.manager, item.material, true, inst_.anisotropic_filtering);
      last_material = item.material;
    }
    pass.push_constant("decal_influence", item.influence);
    pass.push_constant("decal_opacity", item.opacity);
    /* Per-instance masks keep differently linked decals in the same draw. Skip both
     * object lookups for the common case where the whole batch is unrestricted. */
    bool linked = false;
    for (int64_t i = first; i < end; i++) {
      linked |= projectors[i].linked;
    }
    pass.push_constant("decal_modes", item.modes | (int(linked) << 3));
    pass.push_constant("decal_link_stride", int(link_stride_));
    pass.push_constant("decal_channels", item.channels);
    if (item.mesh_batches.is_empty()) {
      pass.push_constant("decal_size", item.size);
      pass.draw_procedural(GPU_PRIM_TRIS, 1, uint(end - first) * 6, uint(first) * 6);
      draw_count++;
    }
    else {
      pass.push_constant("decal_first_resource", int(first));
      const bool ortho = item.projection_axis >= 0;
      if (ortho) {
        pass.push_constant("decal_axis", item.projection_axis);
        pass.push_constant("decal_limits", item.projection_limits);
      }
      else {
        pass.push_constant("decal_max_distance", item.max_distance);
      }
      for (gpu::Batch *batch : item.mesh_batches) {
        if (!batch) {
          continue;
        }
        /* Each projected triangle covers the bounding rectangle of a triangular prism.
         * The fragment shader tests the exact volume before touching the G-buffer. */
        const auto draw = [&](uint instances, uint len, uint start) {
          if (ortho) {
            pass.draw_expand(batch, GPU_PRIM_TRIS, 2, instances, len, start);
          }
          else {
            pass.draw(batch, instances, len, start);
          }
          draw_count++;
        };
        int len, start, base, instances;
        GPU_batch_draw_parameter_get(batch, &len, &start, &base, &instances);
        if (GPU_fragment_shader_interlock_support()) {
          draw(uint(end - first), len, ortho ? start : 0);
        }
        else {
          /* Without hardware ordering a single indexed draw may race with itself.
           * Extraction is complete at end_sync, so use the actual index range. */
          for (int vertex = 0; vertex + 2 < len; vertex += 3) {
            draw(1, 3, ortho ? start + vertex : vertex);
            pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
          }
        }
      }
    }
    if (end < projectors.size()) {
      pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    }
    first = end;
  }
}

void DecalModule::end_sync()
{
  if (!has_draws()) {
    return;
  }
  const deg::decal_linking::Table table = deg::decal_linking::table(inst_.depsgraph);
  if (table.revision != link_revision_) {
    link_stride_ = 0;
    const int64_t words = table.rows * table.stride;
    /* Storage buffers require 16-byte alignment. Never truncate the index or silently
     * turn an unrepresentable inclusion list into an unrestricted decal. */
    const int64_t padded = std::max<int64_t>(4, (words + 3) & ~int64_t(3));
    if (padded > int64_t(GPU_max_storage_buffer_size() / sizeof(uint)) || padded > INT32_MAX) {
      inst_.info_append(RPT_("Decal linking table exceeds GPU storage limit"));
      link_words_.resize(4);
    }
    else {
      link_words_.resize(padded);
      if (words > 0) {
        deg::decal_linking::fill_table(inst_.depsgraph, link_words_.as_span());
        link_words_.push_update();
        link_stride_ = uint(table.stride);
      }
    }
    link_revision_ = table.revision;
  }
  build_pass(pass_, projectors_, sorted_ids_, draw_count_);
  build_pass(final_color_pass_, final_color_projectors_, final_color_sorted_ids_, final_color_draw_count_);
}

void DecalModule::render(View &view, int2 extent)
{
  const std::string draws = std::to_string(draw_count_);
  ScopedTelemetrySample sample(inst_.telemetry, TelemetryStageId::Decals, draws.c_str());
  gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
  constexpr GPUBarrier barrier = GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_SHADER_IMAGE_ACCESS |
                                 GPU_BARRIER_TEXTURE_FETCH;
  GPU_memory_barrier(barrier);
  fb_.ensure(extent);
  fb_.bind();
  inst_.manager->submit(pass_, view);
  GPU_memory_barrier(barrier);
  GPU_framebuffer_bind(previous);
}

void DecalModule::render_final_color(View &view, int2 extent)
{
  const std::string draws = std::to_string(final_color_draw_count_);
  ScopedTelemetrySample sample(inst_.telemetry, TelemetryStageId::DecalsFinalColor, draws.c_str());
  gpu::FrameBuffer *previous = GPU_framebuffer_active_get();
  constexpr GPUBarrier barrier = GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_SHADER_IMAGE_ACCESS |
                                 GPU_BARRIER_TEXTURE_FETCH;
  GPU_memory_barrier(barrier);
  fb_.ensure(extent);
  fb_.bind();
  inst_.manager->submit(final_color_pass_, view);
  GPU_memory_barrier(barrier);
  GPU_framebuffer_bind(previous);
}

}  // namespace blender::eevee
