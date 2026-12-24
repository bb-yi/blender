/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Sync-time material proxies from Nuru c603d408e9f3.
 * Traversal uses bounded physical proxies, not the NPR display graph.
 */

#include "BKE_compute_context_cache.hh"
#include "BKE_image.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_object.hh"
#include "BLI_hash.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_rotation.hh"
#include "BLI_string_utf8.hh"
#include "DNA_image_types.h"
#include "DNA_node_types.h"
#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "GPU_vertex_format.hh"
#include "NOD_shader.h"
#include "NOD_socket_value_inference.hh"

#include "eevee_instance.hh"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace blender::eevee {

struct HardwareMaterialProxy : GPUHardwareRaytraceShadowMaterial {
  bool dynamic_shadow_alpha = false;
  bool dynamic_shadow_tint = false;
  GPUHardwareRaytraceShadowAlpha shadow_alpha;
};

static const bNodeLink *shadow_alpha_input_link(const bNodeSocket *socket)
{
  const bNodeLink *link = socket ? socket->link : nullptr;
  /* Resolve reroutes without changing the graph or following muted links. */
  while (link && (link->flag & NODE_LINK_VALID) && link->is_used()) {
    if (link->fromnode->type_legacy != NODE_REROUTE) {
      return link;
    }
    link = link->fromnode->input_sockets().first()->link;
  }
  return nullptr;
}

static GPUHardwareRaytraceShadowAlpha shadow_alpha_texture(const bNodeSocket *alpha_socket)
{
  const bNodeLink *alpha = shadow_alpha_input_link(alpha_socket);
  if (!alpha || alpha->fromnode->type_legacy != SH_NODE_TEX_IMAGE ||
      StringRef(alpha->fromsock->identifier) != "Alpha")
  {
    return {};
  }
  const bNode &node = *alpha->fromnode;
  blender::Image *image = id_cast<blender::Image *>(node.id);
  const auto *texture = static_cast<const NodeTexImage *>(node.storage);
  if (node.flag & NODE_MUTED || !image || !texture ||
      !ELEM(image->source, IMA_SRC_FILE, IMA_SRC_GENERATED) ||
      texture->projection != SHD_PROJ_FLAT ||
      !ELEM(texture->interpolation, SHD_INTERP_LINEAR, SHD_INTERP_CLOSEST))
  {
    return {};
  }

  GPUHardwareRaytraceShadowAlpha result;
  result.image = image;
  result.image_update = image->runtime ? image->runtime->update_count : 0;
  result.extension = texture->extension;
  result.nearest = texture->interpolation == SHD_INTERP_CLOSEST;
  SNPRINTF_UTF8(result.uv_attribute, "%s", "a");
  const bNodeLink *uv = shadow_alpha_input_link(node.input_by_identifier("Vector"_ustr));
  if (uv && uv->fromnode->type_legacy == SH_NODE_MAPPING) {
    const bNode &mapping = *uv->fromnode;
    if (mapping.flag & NODE_MUTED ||
        !ELEM(mapping.custom1, NODE_MAPPING_TYPE_POINT, NODE_MAPPING_TYPE_VECTOR))
    {
      return {};
    }
    const bNodeSocket *location = mapping.input_by_identifier("Location"_ustr);
    const bNodeSocket *rotation = mapping.input_by_identifier("Rotation"_ustr);
    const bNodeSocket *scale = mapping.input_by_identifier("Scale"_ustr);
    if (!location || location->link || !rotation || rotation->link || !scale || scale->link) {
      return {};
    }
    const float3 translation = mapping.custom1 == NODE_MAPPING_TYPE_POINT ?
                                   float3(location->default_value_typed<bNodeSocketValueVector>()->value) :
                                   float3(0);
    const float3 angles(rotation->default_value_typed<bNodeSocketValueVector>()->value);
    const float3 factors(scale->default_value_typed<bNodeSocketValueVector>()->value);
    const float4x4 transform = math::from_loc_rot_scale<float4x4>(
        translation, math::EulerXYZ(angles), factors);
    result.uv_x = float4(transform[0][0], transform[1][0], transform[3][0], 0);
    result.uv_y = float4(transform[0][1], transform[1][1], transform[3][1], 0);
    uv = shadow_alpha_input_link(mapping.input_by_identifier("Vector"_ustr));
    if (!uv) {
      return {};
    }
  }
  if (uv) {
    if (uv->fromnode->type_legacy != SH_NODE_UVMAP || !uv->fromnode->storage ||
        uv->fromnode->custom1 != 0 || (uv->fromnode->flag & NODE_MUTED))
    {
      return {};
    }
    const auto *uv_map = static_cast<const NodeShaderUVMap *>(uv->fromnode->storage);
    if (uv_map->uv_map[0]) {
      char safe_name[GPU_MAX_SAFE_ATTR_NAME];
      GPU_vertformat_safe_attr_name(uv_map->uv_map, safe_name, sizeof(safe_name));
      SNPRINTF_UTF8(result.uv_attribute, "a%s", safe_name);
    }
  }
  return result;
}

static float3 socket_color_value(const bNodeSocket *socket)
{
  if (socket == nullptr || socket->default_value == nullptr) {
    return float3(0.0f);
  }
  const float *rgba = static_cast<const bNodeSocketValueRGBA *>(socket->default_value)->value;
  return float3(rgba[0], rgba[1], rgba[2]);
}

static float socket_float_value(const bNodeSocket *socket)
{
  if (socket == nullptr || socket->default_value == nullptr) {
    return 0.0f;
  }
  return static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value;
}

static std::optional<float3> static_socket_color_value(const bNodeSocket *socket,
                                                       nodes::SocketValueInferencer &inferencer)
{
  if (!socket || !socket->link) {
    return socket_color_value(socket);
  }
  const bNodeLink *link = shadow_alpha_input_link(socket);
  if (link && link->fromnode->type_legacy == SH_NODE_RGB &&
      !(link->fromnode->flag & NODE_MUTED))
  {
    return socket_color_value(link->fromsock);
  }
  return inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float3>();
}

static float3 inferred_socket_color_value(const bNodeSocket *socket,
                                          nodes::SocketValueInferencer &inferencer)
{
  return static_socket_color_value(socket, inferencer).value_or(socket_color_value(socket));
}

static float inferred_socket_float_value(const bNodeSocket *socket,
                                         nodes::SocketValueInferencer &inferencer)
{
  if (socket == nullptr) {
    return 0.0f;
  }
  if (const std::optional<float> value = inferencer.get_socket_value({nullptr, socket})
                                               .get_if_primitive<float>())
  {
    return *value;
  }
  return socket_float_value(socket);
}

static bool inferred_socket_float_is_dynamic(const bNodeSocket *socket,
                                             nodes::SocketValueInferencer &inferencer)
{
  if (socket == nullptr || socket->link == nullptr) {
    return false;
  }
  /* Linked float inputs only stay static when the inferencer can constant-fold them. */
  return !inferencer.get_socket_value({nullptr, socket}).get_if_primitive<float>().has_value();
}

static const bNodeSocket *material_output_surface_socket(const blender::Material *blender_mat)
{
  const bNode *output_node = ntreeShaderOutputNode(
      const_cast<bNodeTree *>(blender_mat->nodetree), SHD_OUTPUT_EEVEE);
  if (output_node == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(*output_node, SOCK_IN, "Surface"_ustr);
}

struct LinkedShaderNode {
  const bNode *node = nullptr;
  /** Accumulated Mix/Add Shader weight along the path from the surface output. */
  float weight = 1.0f;
};

static void linked_shader_nodes_append(const bNodeSocket *shader_socket,
                                       nodes::SocketValueInferencer &inferencer,
                                       const int depth,
                                       const float weight,
                                       Vector<LinkedShaderNode> &nodes)
{
  if (shader_socket == nullptr || shader_socket->link == nullptr || depth > 16) {
    return;
  }
  const bNode *node = shader_socket->link->fromnode;
  if (node == nullptr) {
    return;
  }

  switch (node->type_legacy) {
    case NODE_REROUTE: {
      const Span<const bNodeSocket *> inputs = node->input_sockets();
      if (!inputs.is_empty()) {
        linked_shader_nodes_append(inputs[0], inferencer, depth + 1, weight, nodes);
      }
      return;
    }
    case SH_NODE_ADD_SHADER: {
      const Span<const bNodeSocket *> inputs = node->input_sockets();
      if (inputs.size() > 0) {
        linked_shader_nodes_append(inputs[0], inferencer, depth + 1, weight, nodes);
      }
      if (inputs.size() > 1) {
        linked_shader_nodes_append(inputs[1], inferencer, depth + 1, weight, nodes);
      }
      return;
    }
    case SH_NODE_MIX_SHADER: {
      const Span<const bNodeSocket *> inputs = node->input_sockets();
      if (inputs.size() < 3) {
        return;
      }
      const float fac = math::clamp(inferred_socket_float_value(inputs[0], inferencer), 0.0f, 1.0f);
      if (fac < 1.0f - 1.0e-3f) {
        linked_shader_nodes_append(inputs[1], inferencer, depth + 1, weight * (1.0f - fac), nodes);
      }
      if (fac > 1.0e-3f) {
        linked_shader_nodes_append(inputs[2], inferencer, depth + 1, weight * fac, nodes);
      }
      return;
    }
    default:
      nodes.append({node, weight});
      return;
  }
}

static Vector<LinkedShaderNode> linked_shader_nodes_weighted_from_surface(
    const blender::Material *blender_mat, nodes::SocketValueInferencer &inferencer)
{
  Vector<LinkedShaderNode> nodes;
  linked_shader_nodes_append(
      material_output_surface_socket(blender_mat), inferencer, 0, 1.0f, nodes);
  return nodes;
}

static Vector<const bNode *> linked_shader_nodes_from_surface(const blender::Material *blender_mat,
                                                             nodes::SocketValueInferencer &inferencer)
{
  Vector<const bNode *> nodes;
  for (const LinkedShaderNode &linked :
       linked_shader_nodes_weighted_from_surface(blender_mat, inferencer))
  {
    nodes.append(linked.node);
  }
  return nodes;
}

static HardwareMaterialProxy material_hardware_proxy(const blender::Material *blender_mat,
                                                     const bool allow_linear_shadow_alpha = false)
{
  HardwareMaterialProxy proxy;
  if (blender_mat == nullptr || blender_mat->nodetree == nullptr) {
    return proxy;
  }

  blender_mat->nodetree->ensure_topology_cache();
  blender_mat->nodetree->ensure_interface_cache();
  ResourceScope scope;
  bke::ComputeContextCache compute_context_cache;
  nodes::SocketValueInferencer inferencer{
      *blender_mat->nodetree, scope, compute_context_cache};
  /* A transparent camera branch says nothing about the shadow closure. Only bypass
   * material replay when the active shadow path ends at a known opaque shader. */
  const bNodeLink *surface = shadow_alpha_input_link(material_output_surface_socket(blender_mat));
  const bNodeLink *branch = surface;
  while (branch && branch->fromnode->type_legacy == SH_NODE_MIX_SHADER &&
         !(branch->fromnode->flag & NODE_MUTED))
  {
    const auto inputs = branch->fromnode->input_sockets();
    const bNodeLink *factor = shadow_alpha_input_link(inputs[0]);
    if (!factor || factor->fromnode->type_legacy != SH_NODE_LIGHT_PATH ||
        (factor->fromnode->flag & NODE_MUTED))
    {
      break;
    }
    const StringRef output = factor->fromsock->identifier;
    if (output != "Is Camera Ray" && output != "Is Shadow Ray") {
      break;
    }
    branch = shadow_alpha_input_link(inputs[output == "Is Shadow Ray" ? 2 : 1]);
  }
  if (branch && branch != surface && !(branch->fromnode->flag & NODE_MUTED)) {
    const bNode &node = *branch->fromnode;
    bool opaque = ELEM(node.type_legacy, SH_NODE_EMISSION, SH_NODE_BSDF_DIFFUSE);
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      const bNodeSocket *alpha = node.input_by_identifier("Alpha"_ustr);
      const bNodeSocket *transmission = node.input_by_identifier("Transmission Weight"_ustr);
      opaque = alpha && transmission && !alpha->link && !transmission->link &&
               socket_float_value(alpha) == 1.0f && socket_float_value(transmission) == 0.0f;
    }
    if (opaque) {
      proxy.flags |= GPU_HARDWARE_RAYTRACE_CONSTANT_SHADOW_ALPHA;
      return proxy;
    }
  }
  const Vector<const bNode *> nodes = linked_shader_nodes_from_surface(blender_mat, inferencer);
  const bool alpha_enabled = (blender_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) != 0;
  if (blender_mat->thickness_mode == MA_THICKNESS_SLAB) {
    proxy.flags |= GPU_HARDWARE_RAYTRACE_THIN_WALLED;
  }

  /* Camera cutouts retain raster coverage. Non-constant mixes are evaluated at the
   * intersection. For glass the GPU uses the same optical parameters as PT. */
  for (const bNode *node : nodes) {
    const bool principled = ELEM(node->type_legacy, SH_NODE_BSDF_PRINCIPLED, SH_NODE_PRINCIPLED_NPR);
    const bool clear = node->type_legacy == SH_NODE_BSDF_TRANSPARENT;
    const bool translucent = node->type_legacy == SH_NODE_BSDF_TRANSLUCENT;
    if (!principled && !clear && !translucent &&
        !ELEM(node->type_legacy, SH_NODE_BSDF_GLASS, SH_NODE_BSDF_REFRACTION))
    {
      continue;
    }
    auto input = [&](const UString name) { return bke::node_find_socket(*node, SOCK_IN, name); };
    auto scalar = [&](const UString name) {
      return inferred_socket_float_value(input(name), inferencer);
    };
    if (principled && alpha_enabled) {
      const bNodeSocket *alpha = input("Alpha"_ustr);
      const bool direct = surface && surface->fromnode == node && !(node->flag & NODE_MUTED);
      proxy.dynamic_shadow_alpha = inferred_socket_float_is_dynamic(alpha, inferencer);
      if (direct && proxy.dynamic_shadow_alpha) {
        proxy.shadow_alpha = shadow_alpha_texture(alpha);
        if (!allow_linear_shadow_alpha && !proxy.shadow_alpha.nearest) {
          proxy.shadow_alpha = {};
        }
      }
      else if (direct && alpha) {
        proxy.flags |= GPU_HARDWARE_RAYTRACE_CONSTANT_SHADOW_ALPHA;
        proxy.color_alpha.w = math::clamp(scalar("Alpha"_ustr), 0.0f, 1.0f);
      }
    }
    float transmission = translucent ? 0.5f : 1.0f;
    if (principled) {
      const bNodeSocket *weight = input("Transmission Weight"_ustr);
      const bool dynamic = inferred_socket_float_is_dynamic(weight, inferencer);
      transmission = dynamic ? 1.0f : inferred_socket_float_value(weight, inferencer);
      if (transmission <= 1.0e-3f) {
        continue;
      }
      proxy.dynamic_shadow_tint = dynamic;
    }
    const bNodeSocket *color = input(principled ? "Base Color"_ustr : "Color"_ustr);
    proxy.dynamic_shadow_tint |= !static_socket_color_value(color, inferencer).has_value();
    proxy.color_alpha = float4(inferred_socket_color_value(color, inferencer), proxy.color_alpha.w);
    proxy.params = float4(scalar("Roughness"_ustr),
                          principled ? scalar("Metallic"_ustr) : 0.0f,
                          transmission,
                          (clear || translucent) ? 1.0f : scalar("IOR"_ustr));
    break;
  }
  return proxy;
}

static uint64_t gpu_material_runtime_hash(GPUMaterial *gpu_material)
{
  if (gpu_material == nullptr) {
    return 0;
  }

  uint64_t hash = get_default_hash(
      GPU_material_uuid_get(gpu_material),
      GPU_material_graph_key_get(gpu_material),
      GPU_material_compilation_timestamp(gpu_material),
      uint64_t(GPU_material_flag(gpu_material)));
  for (const GPUMaterialTexture &texture : GPU_material_textures(gpu_material)) {
    hash = get_default_hash(hash,
                            texture.ima,
                            texture.iuser_available ? texture.iuser.framenr : 0,
                            texture.iuser_available ? texture.iuser.tile : 0,
                            texture.iuser_available ? texture.iuser.layer : 0);
    hash = get_default_hash(hash,
                            texture.iuser_available ? texture.iuser.pass : 0,
                            texture.iuser_available ? texture.iuser.multi_index : 0,
                            texture.iuser_available ? texture.iuser.view : 0);
  }
  return hash;
}

void SyncModule::begin_sync()
{
  tessellation_passes_.clear();
  raycast_batch_ids_.clear();
  raycast_batch_passes_.clear();
  object_attribute_requests_.clear();
  object_attribute_request_hits_ = 0;
  mesh_attribute_requests_ = 0;
  hardware_raytrace_sync_generation_++;
  hardware_raytrace_scene_entries_.clear();
  pending_shadow_materials_.clear();
  pending_shadow_shells_ = false;
  hardware_raytrace_scene_signature_ = 0;
  untraced_shadow_caster_ = nullptr;
}

GPUMaterial *MaterialModule::shadow_shader_get(blender::Material *material,
                                               const eMaterialPipeline pipeline,
                                               const bool outline_shell)
{
  /* Only interactive views can resync the caster after its hit shader finishes compiling. */
  const bool deferred = inst_.is_viewport() && !inst_.is_viewport_image_render;
  ShaderModule::MaterialShaderRequest request;
  request.pipeline_type = pipeline;
  request.geometry_type = MAT_GEOM_MESH;
  request.probe_capture = MAT_PROBE_NONE;
  request.deferred_compilation = deferred;
  request.use_outline = false;
  request.outline_shell = outline_shell;
  GPUMaterial *shader = inst_.shaders.material_shader_get(material, material->nodetree, request);
  const GPUMaterialStatus status = shader ? GPU_material_status(shader) : GPU_MAT_FAILED;
  inst_.telemetry.material_sync_add(
      status == GPU_MAT_QUEUED, false, false, status == GPU_MAT_FAILED, material->id.name + 2);
  if (status == GPU_MAT_QUEUED) {
    queued_shaders_count++;
    inst_.pipelines.require_native_shadows("shadow material replay is still compiling",
                                          material->id.name + 2);
    return nullptr;
  }
  if (status != GPU_MAT_SUCCESS) {
    if (shader && std::getenv("BLENDER_EEVEE_HWRT_CACHE_LOG")) {
      std::fprintf(stderr, "EEVEE HWRT shadow shader %s: %s\n",
                   material->id.name + 2, std::string(GPU_material_error_message(shader)).c_str());
    }
    const char *reason = outline_shell ? "unable to evaluate the outline shell caster" :
                         pipeline == MAT_PIPE_RAY_SHADOW_TINT ?
                             "unable to compile Ray Surface visibility" :
                             "unable to compile the shadow material";
    inst_.pipelines.require_native_shadows(reason, material->id.name + 2);
    return nullptr;
  }
  if (deferred && GPU_material_compilation_timestamp(shader) > gpu_pass_last_update_) {
    inst_.sampling.reset();
  }
  inst_.manager->register_material_resources(shader);
  return shader;
}

void SyncModule::capture_shadow_shell(const ObjectHandle &ob_handle, uint32_t blocker_set,
                                      const Material &material, gpu::Batch *batch, int material_slot)
{
  blender::Material *blender_mat = GPU_material_get_material(material.outline_shell_shadow.gpumat);
  GPUMaterial *geometry = inst_.materials.shadow_shader_get(
      blender_mat, MAT_PIPE_HARDWARE_SHELL_GEOMETRY, true);
  GPUMaterial *tint = material.has_outline_shell_transparent_shadows ?
                          inst_.materials.shadow_shader_get(blender_mat, MAT_PIPE_SHADOW_TINT, true) :
                          nullptr;
  if (!geometry || (material.has_outline_shell_transparent_shadows && !tint)) {
    return;
  }
  for (const int instance : IndexRange(ob_handle.instances_count())) {
    ResourceHandle handle = ob_handle.res_handle.sub_handle(instance);
    HardwareRaytraceSceneEntry entry{ObjectKey(ob_handle, instance)};
    entry.hit_eval_object = ob_handle.stable_hit_eval_object();
    entry.batch = batch;
    entry.shell_geometry_material = geometry;
    entry.resource_handle = handle;
    entry.object_to_world = ob_handle.object_to_world(instance);
    entry.material_slot = material_slot;
    entry.recalc = ID_RECALC_GEOMETRY;
    entry.shadow_blocker_set = blocker_set;
    entry.casts_shadow = true;
    entry.visible_raycast = false;
    entry.shadow_tint_material = tint;
    entry.shadow_material.flags = GPU_HARDWARE_RAYTRACE_SHADOW_ONLY_SHELL |
                        (tint ? GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA : 0u);
    hardware_raytrace_scene_entries_.append(std::move(entry));
    pending_shadow_shells_ = true;
  }
}

bool SyncModule::prepare_shadow_shell_batches()
{
  if (!pending_shadow_shells_) {
    return false;
  }
  pending_shadow_shells_ = false;
  GPUVertFormat position_format = {};
  GPU_vertformat_attr_add(&position_format, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  bool have_draws = false;
  for (HardwareRaytraceSceneEntry &entry : hardware_raytrace_scene_entries_) {
    if (!entry.shell_geometry_material) {
      continue;
    }
    gpu::Batch *source = entry.batch;
    uint vertices = 0;
    Vector<gpu::VertBuf *> attributes;
    for (gpu::VertBuf *buffer : source->verts) {
      if (!buffer) {
        continue;
      }
      const GPUVertFormat *format = GPU_vertbuf_get_format(buffer);
      if (!vertices && GPU_vertformat_attr_id_get(format, "pos") >= 0) {
        vertices = GPU_vertbuf_get_vertex_len(buffer);
        if (format->attr_len == 1) {
          continue;
        }
      }
      attributes.append(buffer);
    }
    if (!vertices || attributes.size() >= GPU_BATCH_VBO_MAX_LEN) {
      const std::string reason = std::string("outline caster vertex layout is unsupported (") +
          GPU_material_get_name(entry.shell_geometry_material) + ")";
      inst_.raytracing.report_hardware_shadow_error(reason.c_str());
      return false;
    }
    gpu::VertBuf *positions = GPU_vertbuf_create_on_device(position_format, vertices);
    gpu::Batch *shell = GPU_batch_create_ex(GPU_PRIM_TRIS, positions, source->elem, GPU_BATCH_OWNS_VBO);
    for (gpu::VertBuf *attribute : attributes) {
      GPU_batch_vertbuf_add(shell, attribute, false);
    }
    inst_.raytracing.add_shadow_shell_geometry(entry.shell_geometry_material, source, positions,
                                               entry.resource_handle.sub_handle(0));
    entry.shell_batch = std::shared_ptr<gpu::Batch>(shell, GPU_batch_discard);
    entry.batch = shell;
    hardware_raytrace_scene_signature_ = get_default_hash(hardware_raytrace_scene_signature_, shell);
    have_draws = true;
  }
  return have_draws;
}

static GPUMaterial *shadow_replay_material(Instance &inst,
                                           GPUMaterial *gpu_material,
                                           HardwareMaterialProxy &proxy,
                                           bool supports_replay)
{
  blender::Material *material = GPU_material_get_material(gpu_material);
  const bool alpha = material && (material->blend_flag & MA_BL_TRANSPARENT_SHADOW) &&
                     !proxy.shadow_alpha.image &&
                     !(proxy.flags & GPU_HARDWARE_RAYTRACE_CONSTANT_SHADOW_ALPHA) &&
                     (proxy.dynamic_shadow_alpha ||
                      GPU_material_flag_get(gpu_material, GPU_MATFLAG_TRANSPARENT));
  const bool tint = proxy.dynamic_shadow_tint &&
                    (inst.path_tracing.enabled() ||
                     inst.scene->eevee.hardware_raytracing_shadow_transparency > 0.0f);
  if (!alpha && !tint) {
    return nullptr;
  }
  if (!supports_replay) {
    inst.pipelines.require_native_shadows("shadow material replay requires a mesh",
                                          material->id.name + 2);
    return nullptr;
  }
  GPUMaterial *replay = inst.materials.shadow_shader_get(material, MAT_PIPE_SHADOW_TINT);
  if (!replay) {
    return nullptr;
  }
  proxy.flags |= GPU_HARDWARE_RAYTRACE_DYNAMIC_SHADOW_TINT;
  if (alpha) {
    proxy.flags |= GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA;
  }
  return replay;
}

void SyncModule::capture_hardware_raytrace_scene_entry(const ObjectHandle &ob_handle,
                                                       uint32_t shadow_blocker_set,
                                                       const Material &material,
                                                       gpu::Batch *geom,
                                                       int material_slot,
                                                       bool is_sculpt)
{
  if (geom == nullptr || !GPU_viewport_hardware_raytracing_support() || inst_.is_baking()) {
    return;
  }
  if (inst_.raytracing.use_hardware_shadows() && material.outline_shell_shadow.sub_pass &&
      ob_handle.object->type == OB_MESH) {
    capture_shadow_shell(ob_handle, shadow_blocker_set, material, geom, material_slot);
  }
  const bool casts_shadow = material.shadow.sub_pass != nullptr;
  const bool hardware_shadow_caster = inst_.raytracing.use_hardware_shadows() && casts_shadow;
  if (hardware_shadow_caster && material.tessellation_level > 0) {
    untraced_shadow_caster_ = ob_handle.object;
  }
  GPUMaterial *gpumat = material.shading.gpumat;
  blender::Material *blender_mat = gpumat ? GPU_material_get_material(gpumat) : nullptr;
  const bool visible_raycast = material.has_surface &&
                               !(ob_handle.object->visibility_flag & OB_HIDE_RAYCAST) &&
                               (!blender_mat ||
                                blender_mat->surface_render_method != MA_SURFACE_METHOD_FORWARD);
  if (!hardware_shadow_caster && !visible_raycast) {
    return;
  }
  if (hardware_shadow_caster && blender_mat && !material.has_ray_surface &&
      ob_handle.instances_count() > 0)
  {
    pending_shadow_materials_.append(
        {gpumat, IndexRange(hardware_raytrace_scene_entries_.size(), ob_handle.instances_count())});
  }

  const uint64_t material_hash = material.has_ray_surface ?
                                     gpu_material_runtime_hash(material.ray_shadow ?
                                                                   material.ray_shadow : gpumat) :
                                     0;
  const blender::Material *raycast_alpha_material =
      visible_raycast && !is_sculpt && gpumat &&
              GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) ?
          blender_mat :
          nullptr;

  auto mat_reads_hwrt_shadow = [](GPUMaterial *mat) -> bool {
    if (mat == nullptr) {
      return false;
    }
    const eGPUMaterialNPRFeature npr_shadows = GPU_MAT_NPR_SHADOW_STABLE |
                                               GPU_MAT_NPR_SHADOW_TEMPORAL |
                                               GPU_MAT_NPR_SHADOW_SOFT;
    if (GPU_material_flag_get(mat,
                              GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_GLSL_LIGHT_ACCESS |
                                  GPU_MATFLAG_GLSL_SHADOW_ACCESS | GPU_MATFLAG_SHADER_TO_RGBA |
                                  GPU_MATFLAG_NPR_FOREACH_LIGHT) ||
        GPU_material_principled_npr_v2_has(mat) ||
        (GPU_material_npr_features_get(mat) & npr_shadows) != 0)
    {
      return true;
    }
    gpu::Shader *shader = GPU_material_get_shader(mat);
    return shader != nullptr &&
           (GPU_shader_get_sampler_binding(shader, "shader_info_hardware_visibility_tx") >= 0 ||
            GPU_shader_get_ssbo_binding(shader, "material_shadow_hits") >= 0);
  };
  const bool hardware_shadow_receiver =
      (blender_mat && blender_mat->surface_render_method == MA_SURFACE_METHOD_FORWARD) ||
      mat_reads_hwrt_shadow(gpumat) || mat_reads_hwrt_shadow(material.npr.gpumat);

  /* 5.2 batches object instances into a resource range. Nuru's single object matrix cannot
   * describe that range: retain one entry and replay handle per actual instance. */
  for (const int instance : IndexRange(ob_handle.instances_count())) {
    hardware_raytrace_scene_entries_.append(
        {ObjectKey(ob_handle, instance),
         ob_handle.stable_hit_eval_object(),
         geom,
         int(ob_handle.recalc),
         ob_handle.res_handle.sub_handle(instance),
         ob_handle.object_to_world(instance),
         1,
         material_slot,
         is_sculpt,
         material.ray_shadow_material,
         material_hash,
         ob_handle.object->shadow_terminator_geometry_offset,
         shadow_blocker_set,
         casts_shadow,
         visible_raycast,
         false,
         hardware_shadow_receiver,
         true,
         nullptr,
         0,
         0,
         nullptr,
         {},
         material.ray_shadow,
         raycast_alpha_material});
  }
}

/* Delay camera-surface classification until per-light demand is known. PT can
 * often use its own scene exclusively. Ray Surface resources were bound at mesh sync. */
void SyncModule::resolve_shadow_materials()
{
  if (pending_shadow_materials_.is_empty() || !inst_.raytracing.use_hardware_shadows()) {
    return;
  }
  const bool pt_enabled = inst_.path_tracing.enabled();
  for (const PendingShadowMaterial &pending : pending_shadow_materials_) {
    GPUMaterial *gpu_material = pending.material;
    blender::Material *material = GPU_material_get_material(gpu_material);
    HardwareRaytraceSceneEntry &first = hardware_raytrace_scene_entries_[pending.instances.first()];
    HardwareMaterialProxy proxy = material_hardware_proxy(material, pt_enabled);
    if (pt_enabled && proxy.shadow_alpha.image == nullptr) {
      const PathTracingModule::ShadowProxyHint hint =
          inst_.path_tracing.material_shadow_proxy_hint(material);
      if (hint.valid && !hint.has_ray_surface) {
        proxy.color_alpha = hint.color_alpha;
        proxy.params = float4(hint.roughness, hint.metallic, hint.transmission, hint.ior);
        proxy.flags &= ~(GPU_HARDWARE_RAYTRACE_THIN_WALLED |
                         GPU_HARDWARE_RAYTRACE_DYNAMIC_SHADOW_TINT |
                         GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA);
        if (hint.thin_walled) {
          proxy.flags |= GPU_HARDWARE_RAYTRACE_THIN_WALLED;
        }
        proxy.flags |= GPU_HARDWARE_RAYTRACE_CONSTANT_SHADOW_ALPHA;
        proxy.dynamic_shadow_alpha = false;
        proxy.dynamic_shadow_tint = false;
      }
    }
    GPUMaterial *replay = shadow_replay_material(inst_, gpu_material, proxy, !first.is_sculpt);
    const uint64_t hash = gpu_material_runtime_hash(replay ? replay : gpu_material);
    for (const int index : pending.instances) {
      HardwareRaytraceSceneEntry &entry = hardware_raytrace_scene_entries_[index];
      entry.shadow_material = proxy;
      entry.shadow_alpha = proxy.shadow_alpha;
      entry.shadow_tint_material = replay;
      entry.material_runtime_hash = hash;
      if (proxy.shadow_alpha.image) {
        entry.raycast_alpha_material = nullptr;
      }
    }
  }
}

void SyncModule::finalize_hardware_raytrace_scene_entries()
{
  if (!inst_.raytracing.use_hardware_scene()) {
    hardware_raytrace_scene_entries_.clear();
    return;
  }
  const bool shadows = inst_.raytracing.use_hardware_shadows();
  const bool raycast = inst_.raytracing.use_hardware_raycast();
  hardware_raytrace_scene_entries_.remove_if([&](const HardwareRaytraceSceneEntry &entry) {
    return !(shadows && entry.casts_shadow) && !(raycast && entry.visible_raycast);
  });

  Map<const blender::Material *, GPUHardwareRaytraceShadowAlpha> raycast_alpha;
  for (HardwareRaytraceSceneEntry &entry : hardware_raytrace_scene_entries_) {
    if (raycast && entry.raycast_alpha_material && entry.raycast_alpha_material->nodetree) {
      entry.shadow_alpha = raycast_alpha.lookup_or_add_cb(entry.raycast_alpha_material, [&]() {
        const bNodeTree &tree = *entry.raycast_alpha_material->nodetree;
        tree.ensure_topology_cache();
        tree.ensure_interface_cache();
        ResourceScope scope;
        bke::ComputeContextCache compute_context_cache;
        nodes::SocketValueInferencer inferencer{tree, scope, compute_context_cache};
        for (const bNode *node : linked_shader_nodes_from_surface(entry.raycast_alpha_material,
                                                                inferencer))
        {
          if (node->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
            return shadow_alpha_texture(bke::node_find_socket(*node, SOCK_IN, "Alpha"_ustr));
          }
        }
        return GPUHardwareRaytraceShadowAlpha{};
      });
      entry.raycast_only_alpha = entry.shadow_alpha.image != nullptr;
    }
    entry.raycast_alpha_material = nullptr;
    const bool needs_terminator = entry.shadow_terminator_geometry_offset > 0.0f &&
                                  (!inst_.path_tracing.enabled() || entry.hardware_shadow_receiver);
    entry.needs_surface_normals = raycast || needs_terminator;
    entry.raycast_batch_id = raycast && entry.visible_raycast && !entry.is_sculpt ?
                                 raycast_batch_ids_.lookup_default(entry.batch, 0) :
                                 0;
    hardware_raytrace_scene_signature_ = get_default_hash(
        hardware_raytrace_scene_signature_,
        entry.object_key.hash(),
        entry.batch,
        entry.material_slot,
        entry.is_sculpt,
        get_default_hash(entry.material_runtime_hash,
                         entry.casts_shadow,
                         entry.visible_raycast,
                         entry.needs_surface_normals,
                         entry.shadow_blocker_set,
                         entry.raycast_batch_id));
  }
}

void SyncModule::bind_shared_pathtracing_blases()
{
  if (!inst_.path_tracing.enabled() || !inst_.raytracing.use_hardware_shadows() ||
      inst_.raytracing.use_hardware_raycast() || inst_.raytracing.use_pt_hardware_shadows() ||
      hardware_raytrace_scene_entries_.is_empty())
  {
    return;
  }

  constexpr uint32_t non_opaque_flags = GPU_HARDWARE_RAYTRACE_DYNAMIC_SHADOW_TINT |
                                        GPU_HARDWARE_RAYTRACE_MATERIAL_SHADOW_ALPHA |
                                        GPU_HARDWARE_RAYTRACE_SHADOW_ONLY_SHELL;
  auto is_opaque_shadow_material = [&](const GPUHardwareRaytraceShadowMaterial &m) {
    return m.params.z <= 1e-3f && m.color_alpha.w >= 1.0f && (m.flags & non_opaque_flags) == 0u;
  };
  struct Group {
    Vector<int, 4> indices;
    const Object *ob = nullptr;
    uint32_t blocker_set = 0;
    GPUHardwareRaytraceShadowMaterial shadow_material;
    bool is_opaque = false;
    int sum_tris = 0;
    bool any_needs_normals = false;
    bool eligible = true;
    int reject_reason = 0;
  };
  int rej_cast = 0, rej_alpha = 0, rej_tint = 0, rej_trans = 0, rej_ca = 0, rej_flags = 0;
  int rej_bset = 0, rej_blas = 0, rej_tris = 0;
  Map<ObjectKey, Group> groups;
  for (const int i : hardware_raytrace_scene_entries_.index_range()) {
    const HardwareRaytraceSceneEntry &entry = hardware_raytrace_scene_entries_[i];
    if (entry.batch == nullptr || entry.hit_eval_object == nullptr ||
        entry.hit_eval_object->type != OB_MESH)
    {
      continue;
    }
    Group &g = groups.lookup_or_add(entry.object_key, Group{});
    if (g.indices.is_empty()) {
      g.ob = entry.hit_eval_object;
      g.blocker_set = entry.shadow_blocker_set;
      g.shadow_material = entry.shadow_material;
      g.is_opaque = is_opaque_shadow_material(entry.shadow_material);
    }
    g.indices.append(i);
    g.any_needs_normals |= entry.needs_surface_normals;
    int reason = 0;
    if (!entry.casts_shadow || entry.is_sculpt) {
      reason = 1;
    }
    else if (entry.shadow_alpha.image != nullptr) {
      reason = 2;
    }
    else if (entry.shadow_tint_material != nullptr) {
      reason = 3;
    }
    else if ((entry.shadow_material.flags & non_opaque_flags) != 0u) {
      reason = 6;
    }
    else if (entry.shadow_blocker_set != g.blocker_set) {
      reason = 7;
    }
    else if (!(g.is_opaque && is_opaque_shadow_material(entry.shadow_material)) &&
             !(entry.shadow_material == g.shadow_material))
    {
      reason = (entry.shadow_material.params.z != g.shadow_material.params.z) ? 4 : 5;
    }
    if (reason != 0) {
      if (g.eligible) {
        g.eligible = false;
        g.reject_reason = reason;
      }
      continue;
    }
    int tris = 0;
    if (entry.batch->elem != nullptr) {
      tris = int(entry.batch->elem->index_len_get() / 3u);
    }
    else if (entry.batch->verts[0] != nullptr) {
      tris = int(entry.batch->verts[0]->vertex_len / 3u);
    }
    g.sum_tris += tris;
  }

  Vector<bool> remove(hardware_raytrace_scene_entries_.size(), false);
  bool changed = false;
  int shared_groups = 0;
  int shared_tris = 0;
  int shared_normal_groups = 0;
  for (const auto &item : groups.items()) {
    const Group &g = item.value;
    if (!g.eligible || g.indices.is_empty()) {
      switch (g.reject_reason) {
        case 1: rej_cast++; break;
        case 2: rej_alpha++; break;
        case 3: rej_tint++; break;
        case 4: rej_trans++; break;
        case 5: rej_ca++; break;
        case 6: rej_flags++; break;
        case 7: rej_bset++; break;
        default: break;
      }
      continue;
    }
    int pt_tris = 0;
    uint64_t pt_update_sync = 0;
    const Mesh *pt_mesh = nullptr;
    const gpu::BottomLevelAS *pt_blas = inst_.path_tracing.shared_blas_for_object(
        g.ob, &pt_tris, &pt_update_sync, &pt_mesh);
    if (pt_blas == nullptr || pt_blas->handle_id() == 0 || pt_tris <= 0 ||
        (g.any_needs_normals && pt_mesh == nullptr))
    {
      rej_blas++;
      continue;
    }
    if (g.sum_tris != pt_tris) {
      rej_tris++;
      continue;
    }
    HardwareRaytraceSceneEntry &first = hardware_raytrace_scene_entries_[g.indices[0]];
    first.needs_surface_normals = g.any_needs_normals;
    first.shared_blas = pt_blas;
    first.shared_blas_handle = pt_blas->handle_id();
    first.shared_blas_update_sync = pt_update_sync;
    first.shared_mesh = g.any_needs_normals ? pt_mesh : nullptr;
    for (int k = 1; k < g.indices.size(); k++) {
      remove[g.indices[k]] = true;
    }
    changed = true;
    shared_groups++;
    shared_tris += pt_tris;
    if (g.any_needs_normals) {
      shared_normal_groups++;
    }
  }

  if (std::getenv("EEVEE_PT_DEBUG_RESET")) {
    printf(
        "PTDBG hwrt_shared_blas groups=%d normal_groups=%d tris=%d remaining=%d "
        "rej(cast=%d alpha=%d tint=%d trans=%d ca=%d flags=%d bset=%d blas=%d tris=%d)\n",
        shared_groups,
        shared_normal_groups,
        shared_tris,
        int(hardware_raytrace_scene_entries_.size()) -
            int(std::count(remove.begin(), remove.end(), true)),
        rej_cast,
        rej_alpha,
        rej_tint,
        rej_trans,
        rej_ca,
        rej_flags,
        rej_bset,
        rej_blas,
        rej_tris);
  }
  if (!changed) {
    return;
  }
  int write = 0;
  for (const int i : hardware_raytrace_scene_entries_.index_range()) {
    if (!remove[i]) {
      if (write != i) {
        hardware_raytrace_scene_entries_[write] = std::move(hardware_raytrace_scene_entries_[i]);
      }
      write++;
    }
  }
  hardware_raytrace_scene_entries_.resize(write);

  hardware_raytrace_scene_signature_ = 0;
  for (const HardwareRaytraceSceneEntry &entry : hardware_raytrace_scene_entries_) {
    hardware_raytrace_scene_signature_ = get_default_hash(
        hardware_raytrace_scene_signature_,
        entry.object_key.hash(),
        entry.batch,
        entry.material_slot,
        entry.is_sculpt,
        get_default_hash(entry.material_runtime_hash,
                         entry.casts_shadow,
                         entry.visible_raycast,
                         entry.needs_surface_normals,
                         get_default_hash(entry.shared_blas_handle,
                                          entry.shared_blas_update_sync,
                                          entry.shadow_blocker_set),
                         entry.raycast_batch_id));
  }
}

}  // namespace blender::eevee
