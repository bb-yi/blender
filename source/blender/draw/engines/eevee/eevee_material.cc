/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <algorithm>
#include <atomic>

#include "BLI_set.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "DNA_material_types.h"

#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_runtime.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_scene.hh"

#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "NOD_shader.h"
#include "NOD_npr_capture.hh"
#include "NOD_warning.hh"
#include "eevee_instance.hh"
#include "eevee_material.hh"

namespace blender::eevee {

bool material_depth_offset_uses_lights(GPUMaterial *gpumat)
{
  if (!GPU_material_has_depth_offset_output(gpumat) ||
      !GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS))
  {
    return false;
  }
  /* The compiled interface also works for materials that hit the shader pass cache. */
  gpu::Shader *shader = GPU_material_get_shader(gpumat);
  return shader && GPU_shader_get_ssbo_binding(shader, "light_cull_buf") >= 0;
}

bool material_tessellation_settings_get(blender::Material *mat,
                                        ShaderTessellationSettings &r_settings)
{
  if (mat == nullptr || mat->nodetree == nullptr) {
    return false;
  }
  /* The mesh data is read from storage buffers bound above the slots used by the engines.
   * Metal doesn't support enough storage buffers. */
  if (GPU_backend_get_type() == GPU_BACKEND_METAL ||
      GPU_max_shader_storage_buffer_bindings() <= MAT_TESS_ATTR_BUF_SLOT_LAST)
  {
    return false;
  }
  const bNode *node = ntreeShaderTessellationNode(mat->nodetree);
  if (node == nullptr) {
    return false;
  }
  r_settings = node_shader_tessellation_settings_get(*node);
  return true;
}

static bool material_depth_offset_affects_lighting(const blender::Material &material)
{
  return material.depth_offset_affect_lighting != 0;
}

static bool material_has_depth_offset_output(const MaterialPass &pass)
{
  return (pass.gpumat != nullptr) && GPU_material_has_depth_offset_output(pass.gpumat);
}

static bool material_uses_virtual_depth(const blender::Material &material,
                                        const MaterialPass &surface_pass)
{
  return GPU_material_has_gbuffer_output(surface_pass.gpumat, GPU_GBUFFER_DEPTH) ||
         (material_depth_offset_affects_lighting(material) &&
          material_has_depth_offset_output(surface_pass));
}

static void material_surface_stencil_state_set(PassMain::Sub &pass,
                                               const blender::Material *blender_mat,
                                               eMaterialPipeline pipeline_type,
                                               eMaterialProbe probe_capture,
                                               const bool outline_shell)
{
  if (probe_capture != MAT_PROBE_NONE) {
    return;
  }

  const MaterialStencilState stencil = !outline_shell &&
                                               blender_mat->stencil_mode == MA_STENCIL_STANDARD ?
                                           material_stencil_state_get(blender_mat) :
                                           MaterialStencilState{};
  if (pipeline_type == MAT_PIPE_DEFERRED) {
    uint8_t material_stencil_bits = 0u;
    if (!outline_shell && (blender_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW)) {
      material_stencil_bits |= uint8_t(DeferredLayerBase::StencilBits::THICKNESS_FROM_SHADOW);
    }
    /* Keep deferred shading gated by the same user stencil bits that the stencil prepass used.
     * The shared GBuffer pass cannot hold per-material user stencil state, so this is applied on
     * the concrete material sub-pass. */
    /* Siblings can share one ShaderKey and mutate stencil state. Explicitly restore the disabled
     * user test too, or a previous Standard material can reject this surface/shell. */
    const uint8_t reference = material_stencil_bits | (stencil.enabled ? stencil.reference : 0u);
    const uint8_t compare_mask = stencil.enabled ? stencil.read_mask : EEVEE_STENCIL_INTERNAL_MASK;

    pass.state_stencil_op(
        GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_REPLACE_VALUE);
    pass.state_stencil(EEVEE_STENCIL_INTERNAL_MASK, reference, compare_mask);
    pass.state_stencil_test(stencil.enabled ? stencil.test : GPU_STENCIL_ALWAYS);
    return;
  }

  if (ELEM(pipeline_type, MAT_PIPE_FORWARD, MAT_PIPE_DEFERRED_NPR)) {
    if (!stencil.enabled) {
      pass.state_stencil_op(GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP);
      pass.state_stencil(0u, 0u, 0u);
      pass.state_stencil_test(GPU_STENCIL_NONE);
      return;
    }
    pass.state_stencil_op(GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP);
    pass.state_stencil(0x0u, stencil.reference, stencil.read_mask);
    pass.state_stencil_test(stencil.test);
  }
}

static bNode *material_outline_shell_node_get(const blender::Material *blender_mat)
{
  if (blender_mat == nullptr || blender_mat->nodetree == nullptr) {
    return nullptr;
  }
  bNode *output = nullptr;
  for (bNode &node : blender_mat->nodetree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_OUTLINE_SHELL || node.is_muted()) {
      continue;
    }
    if (output == nullptr) {
      output = &node;
    }
    else if ((node.flag & NODE_DO_OUTPUT) && !(output->flag & NODE_DO_OUTPUT)) {
      output = &node;
    }
  }
  return output;
}

static float material_outline_shell_bounds_inflation(const bNode *node)
{
  if (node == nullptr) {
    return 0.0f;
  }
  const bNodeSocket *strength_socket = node->input_by_identifier("Strength"_ustr);
  if (strength_socket == nullptr || strength_socket->is_directly_linked()) {
    return 0.0f;
  }
  return math::abs(
      static_cast<const bNodeSocketValueFloat *>(strength_socket->default_value)->value);
}

static bool material_has_flag(const MaterialPass &pass, eGPUMaterialFlag flag)
{
  return (pass.gpumat != nullptr) && GPU_material_flag_get(pass.gpumat, flag);
}

static bool material_uses_glsl_function(const MaterialPass &pass)
{
  if (pass.gpumat == nullptr) {
    return false;
  }

  const int generated_source_count = GPU_material_generated_source_count(pass.gpumat);
  for (int i = 0; i < generated_source_count; i++) {
    const GPUMaterialGeneratedSource *source = GPU_material_generated_source_get(pass.gpumat, i);
    if (source != nullptr && source->filename.rfind("glsl_function_source_", 0) == 0) {
      return true;
    }
  }
  return false;
}

static void material_telemetry_features_update(Material &material)
{
  material.telemetry_uses_npr = material_has_flag(material.npr, GPU_MATFLAG_NPR);
  material.telemetry_uses_raycast =
      material_has_flag(material.shadow, GPU_MATFLAG_RAYCAST) ||
      material_has_flag(material.shading, GPU_MATFLAG_RAYCAST) ||
      material_has_flag(material.npr, GPU_MATFLAG_RAYCAST) ||
      material_has_flag(material.prepass, GPU_MATFLAG_RAYCAST) ||
      material_has_flag(material.capture, GPU_MATFLAG_RAYCAST);
  material.telemetry_uses_glsl_function =
      material_uses_glsl_function(material.shadow) ||
      material_uses_glsl_function(material.shading) ||
      material_uses_glsl_function(material.npr) ||
      material_uses_glsl_function(material.prepass) ||
      material_uses_glsl_function(material.capture);
}

static bool node_tree_uses_outline_control(const bNodeTree &ntree, Set<const bNodeTree *> &visited)
{
  if (visited.contains(&ntree)) {
    return false;
  }
  visited.add(&ntree);

  for (const bNode *node = static_cast<const bNode *>(ntree.nodes.first()); node != nullptr;
       node = node->next)
  {
    if (node->is_muted()) {
      continue;
    }
    if (node->type_legacy == SH_NODE_OUTLINE_CONTROL ||
        STREQ(node->idname, "ShaderNodeOutlineControl"))
    {
      return true;
    }
    if (node->type_legacy == NODE_GROUP && node->id != nullptr &&
        node_tree_uses_outline_control(*reinterpret_cast<const bNodeTree *>(node->id), visited))
    {
      return true;
    }
  }
  return false;
}

static bool node_tree_uses_hardware_shadow_query(const bNodeTree &ntree,
                                                 Set<const bNodeTree *> &visited)
{
  if (!visited.add(&ntree)) {
    return false;
  }

  for (const bNode *node = static_cast<const bNode *>(ntree.nodes.first()); node != nullptr;
       node = node->next)
  {
    if (node->is_muted()) {
      continue;
    }
    if (node->type_legacy == SH_NODE_GLSL_FUNCTION) {
      if (!node_shader_glsl_function_is_shadow_independent(*node)) {
        return true;
      }
      continue;
    }
    if (ELEM(node->type_legacy,
             SH_NODE_SHADER_INFO,
             SH_NODE_SHADERTORGB,
             SH_NODE_LIGHT_ACCUMULATION,
             SH_NODE_FOREACH_LIGHT_INPUT,
             SH_NODE_FOREACH_LIGHT_OUTPUT,
             SH_NODE_PRINCIPLED_NPR,
             SH_NODE_CUSTOM_NPR_SURFACE,
             SH_NODE_NPR_SURFACE_DIFFUSION,
             SH_NODE_SHADOW_RAYCAST))
    {
      return true;
    }
    if (node->type_legacy == NODE_GROUP && node->id != nullptr &&
        node_tree_uses_hardware_shadow_query(*reinterpret_cast<const bNodeTree *>(node->id),
                                             visited))
    {
      return true;
    }
  }
  return false;
}

bool material_node_trees_use_outline_control(const bNodeTree *nodetree, const bNodeTree *npr_tree)
{
  Set<const bNodeTree *> visited;
  if (nodetree != nullptr && node_tree_uses_outline_control(*nodetree, visited)) {
    return true;
  }
  if (npr_tree != nullptr && node_tree_uses_outline_control(*npr_tree, visited)) {
    return true;
  }
  return false;
}

bool material_node_trees_use_hardware_shadow_query(const bNodeTree *nodetree,
                                                   const bNodeTree *npr_tree)
{
  Set<const bNodeTree *> visited;
  if (nodetree != nullptr && node_tree_uses_hardware_shadow_query(*nodetree, visited)) {
    return true;
  }
  if (npr_tree != nullptr && node_tree_uses_hardware_shadow_query(*npr_tree, visited)) {
    return true;
  }
  return false;
}

static bool node_tree_is_forward_shadow_independent(const bNodeTree &ntree,
                                                    Set<const bNodeTree *> &visited,
                                                    bool &r_has_unlit_closure)
{
  if (!visited.add(&ntree)) {
    return true;
  }
  for (const bNode *node = static_cast<const bNode *>(ntree.nodes.first()); node != nullptr;
       node = node->next)
  {
    if (node->is_muted()) {
      continue;
    }
    if (ELEM(node->type_legacy,
             SH_NODE_SHADER_INFO,
             SH_NODE_SHADERTORGB,
             SH_NODE_LIGHT_ACCUMULATION,
             SH_NODE_FOREACH_LIGHT_INPUT,
             SH_NODE_FOREACH_LIGHT_OUTPUT,
             SH_NODE_PRINCIPLED_NPR,
             SH_NODE_CUSTOM_NPR_SURFACE,
             SH_NODE_NPR_SURFACE_DIFFUSION,
             SH_NODE_SHADOW_RAYCAST,
             SH_NODE_AMBIENT_OCCLUSION,
             SH_NODE_EEVEE_SPECULAR,
             SH_NODE_RAYCAST))
    {
      return false;
    }
    if (node->type_legacy == SH_NODE_GLSL_FUNCTION) {
      if (!node_shader_glsl_function_is_shadow_independent(*node)) {
        return false;
      }
      continue;
    }
    if (ELEM(node->type_legacy, SH_NODE_EMISSION, SH_NODE_BSDF_TRANSPARENT, SH_NODE_HOLDOUT)) {
      r_has_unlit_closure = true;
      continue;
    }
    if (node->type_legacy == NODE_GROUP) {
      if (node->id == nullptr ||
          !node_tree_is_forward_shadow_independent(
              *reinterpret_cast<const bNodeTree *>(node->id), visited, r_has_unlit_closure))
      {
        return false;
      }
      continue;
    }
    if (!ELEM(node->type_legacy,
              SH_NODE_ADD_SHADER,
              SH_NODE_MIX_SHADER,
              SH_NODE_OUTPUT_MATERIAL,
              SH_NODE_IMAGE_TO_CLOSURE,
              NODE_GROUP_INPUT,
              NODE_GROUP_OUTPUT,
              NODE_REROUTE,
              NODE_FRAME))
    {
      for (const bNodeSocket &sock : node->outputs) {
        if (ELEM(sock.type, SOCK_SHADER, SOCK_CLOSURE)) {
          return false;
        }
      }
    }
  }
  return true;
}

bool material_node_tree_is_forward_shadow_independent(const bNodeTree *nodetree,
                                                      const bNodeTree *npr_tree,
                                                      const bool has_depth_offset)
{
  if (nodetree == nullptr || npr_tree != nullptr || has_depth_offset) {
    return false;
  }
  Set<const bNodeTree *> visited;
  bool has_unlit_closure = false;
  return node_tree_is_forward_shadow_independent(*nodetree, visited, has_unlit_closure) &&
         has_unlit_closure;
}

/* -------------------------------------------------------------------- */
/** \name Material
 *
 * \{ */

MaterialModule::MaterialModule(Instance &inst) : inst_(inst)
{
  {
    diffuse_mat = BKE_id_new_nomain<blender::Material>("EEVEE default diffuse");
    bNodeTree *ntree = diffuse_mat->nodetree;

    /* Use 0.18 as it is close to middle gray. Middle gray is typically defined as 18% reflectance
     * of visible light and commonly used for VFX balls. */
    bNode *bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_BSDF_DIFFUSE);
    bNodeSocket *base_color = bke::node_find_socket(*bsdf, SOCK_IN, "Color"_ustr);
    copy_v3_fl((static_cast<bNodeSocketValueRGBA *>(base_color->default_value))->value, 0.18f);

    bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

    bke::node_add_link(*ntree,
                       *bsdf,
                       *bke::node_find_socket(*bsdf, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    bke::node_set_active(*ntree, *output);
    BKE_ntree_update_without_main(*ntree);
  }
  {
    metallic_mat = BKE_id_new_nomain<blender::Material>("EEVEE default metal");
    bNodeTree *ntree = metallic_mat->nodetree;

    bNode *bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_BSDF_GLOSSY);
    bNodeSocket *base_color = bke::node_find_socket(*bsdf, SOCK_IN, "Color"_ustr);
    copy_v3_fl((static_cast<bNodeSocketValueRGBA *>(base_color->default_value))->value, 1.0f);
    bNodeSocket *roughness = bke::node_find_socket(*bsdf, SOCK_IN, "Roughness"_ustr);
    (static_cast<bNodeSocketValueFloat *>(roughness->default_value))->value = 0.0f;

    bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

    bke::node_add_link(*ntree,
                       *bsdf,
                       *bke::node_find_socket(*bsdf, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    bke::node_set_active(*ntree, *output);
    BKE_ntree_update_without_main(*ntree);
  }
  {
    default_surface = reinterpret_cast<blender::Material *>(BKE_id_copy_ex(
        nullptr, &BKE_material_default_surface()->id, nullptr, LIB_ID_COPY_LOCALIZE));
    default_volume = reinterpret_cast<blender::Material *>(BKE_id_copy_ex(
        nullptr, &BKE_material_default_volume()->id, nullptr, LIB_ID_COPY_LOCALIZE));
  }
  {
    error_mat_ = BKE_id_new_nomain<blender::Material>("EEVEE default error");
    bNodeTree *ntree = error_mat_->nodetree;

    /* Use emission and output material to be compatible with both World and Material. */
    bNode *bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_EMISSION);
    bNodeSocket *color = bke::node_find_socket(*bsdf, SOCK_IN, "Color"_ustr);
    copy_v3_fl3(
        (static_cast<bNodeSocketValueRGBA *>(color->default_value))->value, 1.0f, 0.0f, 1.0f);

    bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

    bke::node_add_link(*ntree,
                       *bsdf,
                       *bke::node_find_socket(*bsdf, SOCK_OUT, "Emission"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    bke::node_set_active(*ntree, *output);
    BKE_ntree_update_without_main(*ntree);
  }
}

MaterialModule::~MaterialModule()
{
  BKE_id_free(nullptr, metallic_mat);
  BKE_id_free(nullptr, diffuse_mat);
  BKE_id_free(nullptr, default_surface);
  BKE_id_free(nullptr, default_volume);
  BKE_id_free(nullptr, error_mat_);
}

void MaterialModule::expression_diagnostics_publish(GPUMaterial *material) const
{
  if (material) {
    if (auto owner = expression_context_owner_.lock()) {
      GPU_material_expression_diagnostics_publish(
          material, expression_context_key_, owner, expression_sync_epoch_);
    }
  }
}

void MaterialModule::expression_diagnostics_begin_sync()
{
  static std::atomic<uint64_t> expression_sync_epoch{0};
  expression_sync_epoch_ = ++expression_sync_epoch;
  const auto &layer_context =
      DEG_get_input_view_layer(inst_.depsgraph)->runtime->shader_diagnostics_context;
  expression_context_owner_ = layer_context;
  expression_context_key_ = std::to_string(DEG_get_original(inst_.scene)->id.session_uid) + "/" +
                            std::to_string(layer_context->hash()) +
                            "/" + std::to_string(int(DEG_get_mode(inst_.depsgraph))) + "/" +
                            std::to_string(int(GPU_backend_get_type()));
}

void MaterialModule::begin_sync()
{
  const Scene *scene = inst_.scene;
  float frame = BKE_scene_frame_get(scene);

  bool frame_change = assign_if_different(material_frame, frame);
  bool time_change = assign_if_different(material_time, float(FRA2TIME(frame)));

  material_time_changed = (time_change || frame_change);

  queued_shaders_count = 0;
  queued_textures_count = 0;
  queued_optimize_shaders_count = 0;
  has_time_dependent_materials_ = false;
  has_planar_probe_reader_ = false;
  guide_depth_uses_lights_ = false;

  material_override = DEG_get_evaluated(inst_.depsgraph, inst_.view_layer->mat_override);

  depth_offset_shadow_disabled_mats_ = current_depth_offset_shadow_disabled_mats_;
  current_depth_offset_shadow_disabled_mats_.clear();

  uint64_t next_update = GPU_pass_global_compilation_count();
  gpu_pass_last_update_ = gpu_pass_next_update_;
  gpu_pass_next_update_ = next_update;

  material_map_.clear();
  node_tree_info_.clear();
  local_image_trees_.clear();
  capture_plans_.clear();
  node_tree_info_hits_ = 0;
  skipped_material_slots_ = 0;
  shader_map_.clear();
}

void MaterialModule::end_sync()
{
  queued_textures_count = inst_.manager->deferred_texture_count();
  if (inst_.is_baking() || !DEG_is_active(inst_.depsgraph)) {
    return;
  }

  /* Material settings and the hardware tracing route can change without a node tree update.
   * Reconcile this warning once after all users of the material have chosen their pipelines. */
  static const nodes::NodeWarning forward_warning{
      nodes::NodeWarningType::Warning,
      "G-buffer Output requires deferred shading. Set Render Method to Dithered, "
      "enable Depth Write, and use the default Depth Test."};
  for (const auto item : node_tree_info_.items()) {
    bNodeTree *tree = item.key ? item.key->nodetree : nullptr;
    const bNode *output = ntreeShaderGBufferOutputNode(tree);
    if (!output) {
      continue;
    }
    const bool warn = item.value.uses_forward_mesh_surface &&
                      ntreeShaderGBufferOutputHasInputs(*output);
    const bNodeTree *original = DEG_get_original(tree);
    std::lock_guard lock(original->runtime->shader_node_errors_mutex);
    auto &errors = original->runtime->shader_node_errors;
    if (warn) {
      errors.lookup_or_add_default(output->identifier).add(forward_warning);
    }
    else if (auto *warnings = errors.lookup_ptr(output->identifier)) {
      if (warnings->remove(forward_warning) && warnings->is_empty()) {
        errors.remove(output->identifier);
      }
    }
  }
}

int MaterialModule::npr_material_count() const
{
  Set<const blender::Material *> counted_materials;
  for (const auto item : material_map_.items()) {
    if (item.value.telemetry_uses_npr) {
      counted_materials.add(item.key.mat);
    }
  }
  return int(counted_materials.size());
}

int MaterialModule::raycast_material_count() const
{
  Set<const blender::Material *> counted_materials;
  for (const auto item : material_map_.items()) {
    if (item.value.telemetry_uses_raycast) {
      counted_materials.add(item.key.mat);
    }
  }
  return int(counted_materials.size());
}

int MaterialModule::glsl_function_material_count() const
{
  Set<const blender::Material *> counted_materials;
  for (const auto item : material_map_.items()) {
    if (item.value.telemetry_uses_glsl_function) {
      counted_materials.add(item.key.mat);
    }
  }
  return int(counted_materials.size());
}

bool MaterialModule::has_visible_outline_materials() const
{
  Set<const blender::Material *> counted_materials;
  for (const auto item : material_map_.items()) {
    blender::Material *material = item.key.mat;
    if (material == nullptr || !counted_materials.add(material)) {
      continue;
    }

    if (item.value.uses_outline_control) {
      return true;
    }
  }
  return false;
}

static bool output_node_has_connected_shader(const bNode &output)
{
  if (output.is_muted()) {
    return false;
  }
  const bNodeSocket *surface = output.input_by_identifier("Surface"_ustr);
  if (surface && surface->link && surface->link->is_used()) {
    return true;
  }
  const bNodeSocket *volume = output.input_by_identifier("Volume"_ustr);
  if (volume && volume->link && volume->link->is_used()) {
    return true;
  }
  return false;
}

/* The shader inliner also collects outputs from groups. Never replace an active, connected
 * EEVEE or All material output, even when supplied by a node group. */
static bool has_active_connected_eevee_output(const bNodeTree &tree,
                                              Set<const bNodeTree *> &visited)
{
  if (!visited.add(&tree)) {
    return false;
  }
  tree.ensure_topology_cache();
  const bNode *eevee_out = ntreeShaderOutputNode(const_cast<bNodeTree *>(&tree), SHD_OUTPUT_EEVEE);
  if (eevee_out != nullptr && eevee_out->type_legacy == SH_NODE_OUTPUT_MATERIAL &&
      ELEM(eevee_out->custom1, SHD_OUTPUT_ALL, SHD_OUTPUT_EEVEE) &&
      output_node_has_connected_shader(*eevee_out))
  {
    return true;
  }
  if (const bNode *gbuf_out = ntreeShaderGBufferOutputNode(&tree);
      gbuf_out != nullptr && !gbuf_out->is_muted() && ntreeShaderGBufferOutputHasInputs(*gbuf_out))
  {
    return true;
  }
  if (const bNode *ray_out = ntreeShaderRaySurfaceOutputNode(&tree);
      ray_out != nullptr && !ray_out->is_muted())
  {
    const bNodeSocket *ray_surface = ray_out->input_by_identifier("Surface"_ustr);
    if (ray_surface && ray_surface->link && ray_surface->link->is_used()) {
      return true;
    }
  }
  for (const bNode *group : tree.group_nodes()) {
    if (!group->is_muted() && group->id &&
        has_active_connected_eevee_output(*reinterpret_cast<const bNodeTree *>(group->id), visited))
    {
      return true;
    }
  }
  return false;
}

const MaterialNodeTreeInfo &MaterialModule::node_tree_info_get(const blender::Material *material)
{
  if (const MaterialNodeTreeInfo *info = node_tree_info_.lookup_ptr(material)) {
    node_tree_info_hits_++;
    return *info;
  }
  return node_tree_info_.lookup_or_add_cb(material, [&]() {
    MaterialNodeTreeInfo info;
    if (material == nullptr) {
      return info;
    }
    info.has_tessellation = material_tessellation_settings_get(
        const_cast<blender::Material *>(material), info.tessellation);
    info.has_depth_offset = material_output_has_depth_offset(material->nodetree);
    info.npr_tree = npr_tree_get(material->nodetree);
    if (inst_.path_tracing.enabled() && material->eevee_domain == MA_EEVEE_DOMAIN_SURFACE &&
        material->nodetree && !info.npr_tree)
    {
      bNodeTree &tree = *material->nodetree;
      tree.ensure_topology_cache();
      Set<const bNodeTree *> visited;
      if (!has_active_connected_eevee_output(tree, visited)) {
        const bNode *output = ntreeShaderOutputNode(&tree, SHD_OUTPUT_CYCLES);
        if (output != nullptr && output->type_legacy == SH_NODE_OUTPUT_MATERIAL &&
            output->custom1 == SHD_OUTPUT_CYCLES && !output->id &&
            output_node_has_connected_shader(*output))
        {
          info.pt_output_override = output;
        }
      }
    }
    if (info.npr_tree) {
      info.capture_plan = capture_plans_.lookup_or_add_cb(info.npr_tree, [&]() {
        return std::make_shared<nodes::npr::Plan>(nodes::npr::compile(*info.npr_tree));
      });
      const nodes::npr::Plan &plan = *info.capture_plan;
      if (!plan.error.empty()) {
        inst_.info_append_i18n("NPR capture: {}", plan.error);
        info.npr_tree = nullptr;
      }
      else if (!plan.steps.is_empty()) {
        info.capture_tree = info.npr_tree;
        info.local_image_id = int(local_image_trees_.index_of_or_add(info.capture_tree)) + 1;
        if (plan.geometry < 0 && !plan.geometry_writes) {
          info.npr_tree = nullptr;
        }
      }
    }
    bNode *shell = material_outline_shell_node_get(material);
    info.has_outline_shell = shell != nullptr;
    info.outline_shell_bounds_inflation = material_outline_shell_bounds_inflation(shell);
    info.uses_outline_control = material_node_trees_use_outline_control(material->nodetree,
                                                                        info.npr_tree);
    info.uses_hardware_shadow_query = material_node_trees_use_hardware_shadow_query(
        material->nodetree, info.npr_tree);
    info.forward_shadow_independent = material_node_tree_is_forward_shadow_independent(
        material->nodetree, info.npr_tree, info.has_depth_offset);
    return info;
  });
}

bool MaterialModule::material_uses_outline_control(const blender::Material *material)
{
  return node_tree_info_get(material).uses_outline_control;
}

MaterialPass MaterialModule::material_pass_get(Object *ob,
                                               blender::Material *blender_mat,
                                               eMaterialPipeline pipeline_type,
                                               eMaterialGeometry geometry_type,
                                               eMaterialProbe probe_capture,
                                               const bool register_pass,
                                               const SurfaceDrawState *state_override,
                                               const bool outline_shell,
                                               const bool stencil_marker,
                                               const bool stencil_writer_surface)
{
  if (blender_mat->eevee_domain == MA_EEVEE_DOMAIN_FILTER) {
    /* Filter materials are evaluated as a dedicated fullscreen post pass. */
    return MaterialPass();
  }

  const SurfaceDrawState body_state = surface_draw_state_body(*blender_mat);
  const SurfaceDrawState &state = (state_override != nullptr) ? *state_override : body_state;

  bNodeTree *ntree = (blender_mat->nodetree != nullptr) ? blender_mat->nodetree :
                                                          default_surface->nodetree;

  /* We can't defer compilation in viewport image render, since we can't re-sync.(See #130235) */
  bool use_deferred_compilation = !inst_.is_viewport_image_render;

  const bool is_volume = ELEM(pipeline_type, MAT_PIPE_VOLUME_OCCUPANCY, MAT_PIPE_VOLUME_MATERIAL);
  blender::Material *default_mat = is_volume ? default_volume : default_surface;

  /* Placeholder materials are not tessellated. The draw-calls are adjusted accordingly. */
  const eMaterialGeometry fallback_geometry_type = (geometry_type == MAT_GEOM_MESH_TESS) ?
                                                       MAT_GEOM_MESH :
                                                       geometry_type;

  MaterialPass matpass = MaterialPass();
  /* Keep a value copy: fallback material registration can grow the metadata map. */
  MaterialNodeTreeInfo node_tree_info = node_tree_info_get(blender_mat);
  if (pipeline_type == MAT_PIPE_DEFERRED_NPR && node_tree_info.capture_tree) {
    node_tree_info.local_attributes = inst_.pipelines.deferred.prepare_capture(
        *blender_mat, *node_tree_info.capture_tree);
  }
  const bool allow_hardware_shadows = inst_.raytracing.material_hardware_shadows_supported();
  ShaderModule::MaterialShaderRequest request;
  request.pipeline_type = pipeline_type;
  request.geometry_type = geometry_type;
  request.probe_capture = probe_capture;
  request.deferred_compilation = use_deferred_compilation;
  request.default_mat = default_mat;
  request.use_outline = inst_.scene->eevee.use_outline != 0;
  request.outline_shell = outline_shell;
  request.node_tree_info = &node_tree_info;
  request.stencil_writer_surface = stencil_writer_surface;
  request.receive_decals = inst_.decals.enabled();
  request.allow_hardware_shadows = allow_hardware_shadows;
  matpass.gpumat = inst_.shaders.material_shader_get(blender_mat, ntree, request);

  inst_.render_textures.material_sync(matpass.gpumat, true, true);
  has_time_dependent_materials_ |= GPU_material_is_time_dependent(matpass.gpumat);
  /* Read the active graph flag before substituting a queued material. Depth and shadow passes
   * can reuse a default shader without pruning inactive branches. */
  if (!has_planar_probe_reader_ &&
      !((ob->visibility_flag & OB_HIDE_CAMERA) || (ob->base_flag & BASE_INDIRECT_ONLY)) &&
      probe_capture == MAT_PROBE_NONE &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD, MAT_PIPE_DEFERRED_NPR))
  {
    has_planar_probe_reader_ = GPU_material_planar_probe_used(matpass.gpumat);
  }

  const GPUMaterialStatus material_status = GPU_material_status(matpass.gpumat);
  expression_diagnostics_publish(matpass.gpumat);
  bool shader_queued = false;
  bool optimize_queued = false;
  bool fallback_used = false;
  bool material_failed = false;

  const bool is_forward = ELEM(pipeline_type,
                               MAT_PIPE_FORWARD,
                               MAT_PIPE_PREPASS_FORWARD,
                               MAT_PIPE_PREPASS_FORWARD_VELOCITY,
                               MAT_PIPE_PREPASS_OVERLAP);

  switch (material_status) {
    case GPU_MAT_SUCCESS: {
      /* Determine optimization status for remaining compilations counter. */
      int optimization_status = GPU_material_optimization_status(matpass.gpumat);
      if (optimization_status == GPU_MAT_OPTIMIZATION_QUEUED) {
        queued_optimize_shaders_count++;
        optimize_queued = true;
      }
      break;
    }
    case GPU_MAT_QUEUED:
      queued_shaders_count++;
      shader_queued = true;
      if (ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH) ||
          outline_shell || stencil_marker) {
        inst_.telemetry.material_sync_add(shader_queued,
                                          optimize_queued,
                                          false,
                                          false,
                                          blender_mat->id.name + 2);
        return MaterialPass();
      }
      fallback_used = true;
      {
        ShaderModule::MaterialShaderRequest fallback_req;
        fallback_req.pipeline_type = pipeline_type;
        fallback_req.geometry_type = fallback_geometry_type;
        fallback_req.probe_capture = probe_capture;
        fallback_req.use_outline = inst_.scene->eevee.use_outline != 0;
        fallback_req.allow_hardware_shadows = allow_hardware_shadows;
        matpass.gpumat = inst_.shaders.material_shader_get(
            default_mat, default_mat->nodetree, fallback_req);
      }
      break;
    case GPU_MAT_FAILED:
    default:
      material_failed = true;
      if (GPU_material_flag_get(matpass.gpumat, GPU_MATFLAG_RAW_SHADOW_MAP) &&
          ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD) &&
          probe_capture == MAT_PROBE_NONE &&
          !((ob->visibility_flag & OB_HIDE_CAMERA) || (ob->base_flag & BASE_INDIRECT_ONLY)))
      {
        inst_.pipelines.require_native_shadows("custom shader reads shadow-map texels", blender_mat->id.name + 2);
      }
      if (!GPU_material_stencil_marker_error(matpass.gpumat).is_empty()) {
        inst_.info_append("Material {}: {}",
                          blender_mat->id.name + 2,
                          GPU_material_stencil_marker_error(matpass.gpumat).data());
      }
      else {
        const std::string error = GPU_material_error_message(matpass.gpumat);
        if (!error.empty()) {
          inst_.info_append("Material {}: {}", blender_mat->id.name + 2, error);
        }
      }
      if (ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH) ||
          outline_shell || stencil_marker) {
        inst_.telemetry.material_sync_add(shader_queued,
                                          optimize_queued,
                                          false,
                                          material_failed,
                                          blender_mat->id.name + 2);
        return MaterialPass();
      }
      fallback_used = true;
      {
        ShaderModule::MaterialShaderRequest error_req;
        error_req.pipeline_type = pipeline_type;
        error_req.geometry_type = fallback_geometry_type;
        error_req.probe_capture = probe_capture;
        error_req.use_outline = inst_.scene->eevee.use_outline != 0;
        error_req.allow_hardware_shadows = allow_hardware_shadows;
        matpass.gpumat = inst_.shaders.material_shader_get(
            error_mat_, error_mat_->nodetree, error_req);
      }
      break;
  }
  inst_.telemetry.material_sync_add(shader_queued,
                                    optimize_queued,
                                    fallback_used,
                                    material_failed,
                                    blender_mat->id.name + 2);
  /* Returned material should be ready to be drawn. */
  BLI_assert(GPU_material_status(matpass.gpumat) == GPU_MAT_SUCCESS);
  if (inst_.is_dlss_guide_render && !guide_depth_uses_lights_ &&
      ELEM(pipeline_type,
           MAT_PIPE_PREPASS_DEFERRED,
           MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
           MAT_PIPE_PREPASS_FORWARD,
           MAT_PIPE_PREPASS_FORWARD_VELOCITY,
           MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH))
  {
    guide_depth_uses_lights_ = material_depth_offset_uses_lights(matpass.gpumat);
  }

  inst_.manager->register_material_resources(matpass.gpumat);

  const bool is_transparent = GPU_material_flag_get(matpass.gpumat, GPU_MATFLAG_TRANSPARENT) ||
                              geometry_type == MAT_GEOM_GSPLAT;

  bool pass_updated = GPU_material_compilation_timestamp(matpass.gpumat) > gpu_pass_last_update_;

  if (inst_.is_viewport() && use_deferred_compilation && pass_updated) {
    inst_.sampling.reset();

    /* Tessellation changes the shape even without displacement (Phong smoothing). */
    const bool has_displacement = outline_shell ||
                                  GPU_material_has_tessellation_output(matpass.gpumat) ||
                                  (GPU_material_has_displacement_output(matpass.gpumat) &&
                                   (blender_mat->displacement_method != MA_DISPLACEMENT_BUMP));
    const bool has_volume = GPU_material_has_volume_output(matpass.gpumat);

    if (((pipeline_type == MAT_PIPE_SHADOW) && (is_transparent || has_displacement)) ||
        has_volume)
    {
      /* WORKAROUND: This is to avoid lingering shadows from default material.
       * Ideally, we should tag the caster object to update only the needed areas but that's a bit
       * more involved. */
      inst_.shadows.reset();
    }
  }

  const bool is_blended = outline_shell ?
                              blender_mat->outline_shell_transparency_method ==
                                  MA_OUTLINE_SHELL_BLENDED :
                              is_transparent;
  const bool is_late_registered_forward = is_forward &&
                                          (is_blended ||
                                           pipeline_type == MAT_PIPE_PREPASS_OVERLAP);
  if (!register_pass || is_volume || is_late_registered_forward) {
    /* Sub pass is generated later. */
    matpass.sub_pass = nullptr;
  }
  else {
    const bool hide_from_raycast = ob->visibility_flag & OB_HIDE_RAYCAST;
    ShaderKey shader_key(matpass.gpumat,
                         blender_mat,
                         pipeline_type,
                         probe_capture,
                         ob->refraction_layer_index,
                         hide_from_raycast,
                         state,
                         ob->use_npr_refraction_background &&
                             inst_.scene->eevee.npr_forward_refraction_mode == 1);

    PassMain::Sub *shader_sub = shader_map_.lookup_or_add_cb(shader_key, [&]() {
      /* First time encountering this shader. Create a sub that will contain materials using it. */
      return inst_.pipelines.material_add(
          ob, blender_mat, matpass.gpumat, pipeline_type, probe_capture, state);
    });

    if (shader_sub != nullptr) {
      /* Create a sub for this material as `shader_sub` is for sharing shader between materials. */
      matpass.sub_pass = &shader_sub->sub(GPU_material_get_name(matpass.gpumat));
      matpass.sub_pass->material_set(
          *inst_.manager, matpass.gpumat, true, inst_.anisotropic_filtering);
      inst_.raytracing.bind_hardware_material_scene(*matpass.sub_pass, matpass.gpumat);
      if (outline_shell && pipeline_type != MAT_PIPE_SHADOW &&
          (blender_mat->outline_shell_flag & MA_OUTLINE_SHELL_SELF_OCCLUSION))
      {
        matpass.sub_pass->bind_resources(inst_.outline_shell);
      }
      inst_.pipelines.deferred.bind_stencil_read_resources(*matpass.sub_pass, matpass.gpumat);
      gpu::Shader *shader = GPU_material_get_shader(matpass.gpumat);
      if (shader && ELEM(pipeline_type, MAT_PIPE_PREPASS_DEFERRED_VELOCITY, MAT_PIPE_PREPASS_FORWARD_VELOCITY)) {
        const bool separate_slots = GPU_shader_get_ssbo_binding(shader, "velocity_obj_prev_buf") ==
                                    MATERIAL_SHADOW_VELOCITY_FIRST_SLOT;
        inst_.velocity.bind_resources(*matpass.sub_pass, separate_slots);
      }
      const bool depth_uses_lights = ELEM(pipeline_type, MAT_PIPE_PREPASS_DEFERRED,
                                         MAT_PIPE_PREPASS_DEFERRED_VELOCITY, MAT_PIPE_PREPASS_PLANAR) &&
                                     shader && GPU_shader_get_ssbo_binding(shader, "light_cull_buf") >= 0;
      if (pipeline_type == MAT_PIPE_FORWARD ||
          depth_uses_lights ||
          (pipeline_type == MAT_PIPE_DEFERRED && (blender_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW)) ||
          (pipeline_type == MAT_PIPE_DEFERRED &&
           (GPU_material_flag_get(matpass.gpumat, GPU_MATFLAG_SHADER_TO_RGBA) ||
            GPU_material_flag_get(matpass.gpumat, GPU_MATFLAG_SHADER_INFO) ||
            GPU_material_has_glsl_light_shader_eval(matpass.gpumat) ||
            GPU_material_flag_get(matpass.gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS))))
      {
        matpass.sub_pass->bind_resources(inst_.lights);
        if (!depth_uses_lights || GPU_shader_get_sampler_binding(shader, "light_shader_tx") >= 0) {
          inst_.lights.bind_front_light_shader_resources(*matpass.sub_pass);
        }
        matpass.sub_pass->bind_resources(inst_.shadows);
      }
      if (ELEM(pipeline_type,
               MAT_PIPE_PREPASS_DEFERRED,
               MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
               MAT_PIPE_PREPASS_FORWARD,
               MAT_PIPE_PREPASS_FORWARD_VELOCITY,
               MAT_PIPE_PREPASS_PLANAR,
               MAT_PIPE_DEFERRED,
               MAT_PIPE_DEFERRED_NPR,
               MAT_PIPE_FORWARD,
               MAT_PIPE_CAPTURE))
      {
        matpass.sub_pass->push_constant("surface_cull_mode", int(state.cull_method));
      }
      if (ELEM(pipeline_type,
               MAT_PIPE_PREPASS_DEFERRED,
               MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
               MAT_PIPE_PREPASS_FORWARD,
               MAT_PIPE_PREPASS_FORWARD_VELOCITY,
               MAT_PIPE_PREPASS_PLANAR))
      {
        matpass.sub_pass->push_constant("hwrt_cast_shadow_overlap", false);
        matpass.sub_pass->push_constant("hwrt_shadow_receiver", false);
      }
      material_surface_stencil_state_set(
          *matpass.sub_pass, blender_mat, pipeline_type, probe_capture, state.is_outline_shell);
      if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
        if (node_tree_info.capture_tree && probe_capture == MAT_PROBE_NONE) {
          matpass.sub_pass->push_constant("npr_tree_id", node_tree_info.local_image_id);
        }
        matpass.sub_pass->bind_resources(inst_.gbuffer);
        matpass.sub_pass->bind_resources(inst_.uniform_data);
        matpass.sub_pass->bind_resources(inst_.sampling);
        matpass.sub_pass->bind_resources(inst_.hiz_buffer.front);
        matpass.sub_pass->bind_resources(inst_.lights);
        inst_.lights.bind_npr_front_light_shader_resources(*matpass.sub_pass);
        matpass.sub_pass->bind_resources(inst_.shadows);
        if (probe_capture != MAT_PROBE_NONE) {
          /* Probe NPR passes rebind the material shader on the material sub-pass. Re-apply the
           * probe-specific push constants here so the final draw call keeps the capture settings. */
          matpass.sub_pass->push_constant("use_split_radiance", true);
          matpass.sub_pass->push_constant("use_radiance_input_for_combined", false);
        }
      }
    }
    else {
      matpass.sub_pass = nullptr;
    }
  }

  return matpass;
}

MaterialPass MaterialModule::stencil_writer_surface_get(Object *ob,
                                                        blender::Material *material,
                                                        eMaterialGeometry geometry_type)
{
  if (inst_.is_baking() ||
      ((ob->visibility_flag & OB_HIDE_CAMERA) || (ob->base_flag & BASE_INDIRECT_ONLY)) ||
      !material->stencil_enabled ||
      (material->stencil_write_mask & 15) == 0 || !geometry_type_has_surface(geometry_type) ||
      (material->stencil_pass_op == MA_STENCIL_OP_KEEP &&
       material->stencil_fail_op == MA_STENCIL_OP_KEEP &&
       material->stencil_zfail_op == MA_STENCIL_OP_KEEP))
  {
    return {};
  }
  SurfaceDrawState state = surface_draw_state_body(*material);
  state.color_write = true;
  state.depth_write = true;
  MaterialPass pass = material_pass_get(ob,
                                        material,
                                        MAT_PIPE_PREPASS_DEFERRED,
                                        geometry_type,
                                        MAT_PROBE_NONE,
                                        false,
                                        &state,
                                        false,
                                        true,
                                        true);
  pass.sub_pass = inst_.pipelines.deferred.stencil_surface_add(material, pass.gpumat);
  return pass;
}

Material &MaterialModule::material_sync(const ObjectHandle &ob_handle,
                                        blender::Material *blender_mat,
                                        eMaterialGeometry geometry_type,
                                        bool has_motion)
{
  Object *ob = ob_handle.object;
  bool hide_on_camera = (ob->visibility_flag & OB_HIDE_CAMERA) ||
                        (ob->base_flag & BASE_INDIRECT_ONLY);
  const short effective_vis = short(ob->visibility_flag |
                                    ((ob->base_flag & BASE_INDIRECT_ONLY) ? OB_HIDE_CAMERA : 0));
  const bool hide_from_raycast = ob->visibility_flag & OB_HIDE_RAYCAST;

  if (geometry_type == MAT_GEOM_VOLUME) {
    MaterialKey material_key(blender_mat,
                             geometry_type,
                             MAT_PIPE_VOLUME_MATERIAL,
                             effective_vis,
                             0,
                             inst_.scene->eevee.use_outline != 0);
    Material &mat = material_map_.lookup_or_add_cb(material_key, [&]() {
      Material mat = {};
      /* Native volumes cannot emit surface markers, but Marker Only must still hide the slot. */
      if (blender_mat->stencil_mode == MA_STENCIL_MARKER_ONLY) {
        return mat;
      }
      mat.uses_outline_control = material_uses_outline_control(blender_mat);
      mat.volume_occupancy = material_pass_get(
          ob, blender_mat, MAT_PIPE_VOLUME_OCCUPANCY, MAT_GEOM_VOLUME);
      mat.volume_material = material_pass_get(
          ob, blender_mat, MAT_PIPE_VOLUME_MATERIAL, MAT_GEOM_VOLUME);
      mat.has_volume = GPU_material_has_volume_output(mat.volume_material.gpumat);
      material_telemetry_features_update(mat);
      return mat;
    });
    inst_.render_textures.object_sync(ob_handle, mat);
    return mat;
  }

  const bool color_write = material_color_write_get(*blender_mat);
  const bool depth_write = material_depth_write_get(*blender_mat);
  const bool use_outline = inst_.scene->eevee.use_outline != 0;
  const MaterialNodeTreeInfo node_tree_info = node_tree_info_get(blender_mat);
  const bool uses_outline_control = node_tree_info.uses_outline_control;
  const bool use_forward_pipeline = node_tree_info.uses_forward_pipeline(*blender_mat);
  const bool is_filter_material = blender_mat->eevee_domain == MA_EEVEE_DOMAIN_FILTER;
  eMaterialPipeline surface_pipe, prepass_pipe;
  if (use_forward_pipeline) {
    surface_pipe = MAT_PIPE_FORWARD;
    prepass_pipe = has_motion ? MAT_PIPE_PREPASS_FORWARD_VELOCITY : MAT_PIPE_PREPASS_FORWARD;
  }
  else {
    surface_pipe = MAT_PIPE_DEFERRED;
    prepass_pipe = has_motion ? MAT_PIPE_PREPASS_DEFERRED_VELOCITY : MAT_PIPE_PREPASS_DEFERRED;
  }

  /**
   * NOTE: Use prepass_pipe instead of surface_pipe, since surface_pipe doesn't take velocity
   * variants into account, causing all users of the same material to use velocity or not based on
   * the first object that was synced.
   * Note that prepass already takes deferred vs forward into account.
   *
   * TODO: Find a cleaner solution.
   */
  MaterialKey material_key(blender_mat,
                           geometry_type,
                           prepass_pipe,
                           effective_vis,
                           ob->refraction_layer_index,
                           use_outline,
                           ob->use_npr_refraction_background &&
                               inst_.scene->eevee.npr_forward_refraction_mode == 1);

  Material &mat = material_map_.lookup_or_add_cb(material_key, [&]() {
    Material mat = {};
    mat.uses_outline_control = uses_outline_control;
    const ShaderTessellationSettings &tessellation = node_tree_info.tessellation;
    if (geometry_type == MAT_GEOM_MESH_TESS && node_tree_info.has_tessellation) {
      mat.tessellation_level = node_shader_tessellation_expansion(tessellation);
      mat.tessellation_view_dependent = tessellation.mode == SHD_TESSELLATION_SCREEN_EDGE &&
                                        tessellation.min_level != tessellation.max_level;
      mat.tessellation_position_dependent = tessellation.mode == SHD_TESSELLATION_DISTANCE &&
                                            tessellation.min_level != tessellation.max_level;
    }
    if (is_filter_material) {
      /* Filter-domain materials are scene fullscreen passes, not object surface materials. */
      material_telemetry_features_update(mat);
      return mat;
    }
    if (blender_mat->stencil_mode == MA_STENCIL_MARKER_ONLY) {
      /* Keep geometry for marker sampling, including the independent writer-surface capture.
       * No ordinary shading, shadow, shell, volume or light-probe capture is registered. */
      if (!inst_.is_baking() && geometry_type_has_surface(geometry_type)) {
        SurfaceDrawState marker_state = surface_draw_state_body(*blender_mat);
        marker_state.color_write = false;
        marker_state.depth_write = false;
        MaterialPass marker = material_pass_get(ob,
                                                blender_mat,
                                                MAT_PIPE_PREPASS_DEFERRED,
                                                geometry_type,
                                                MAT_PROBE_NONE,
                                                false,
                                                &marker_state,
                                                false,
                                                true);
        mat.shading.gpumat = marker.gpumat;
        mat.has_surface = marker.gpumat != nullptr;
        if (!hide_on_camera && blender_mat->stencil_enabled) {
          mat.stencil = marker;
          mat.stencil.sub_pass = inst_.pipelines.deferred.early_stencil_add(blender_mat,
                                                                            marker.gpumat);
        }
      }
      mat.stencil_writer_surface = stencil_writer_surface_get(ob, blender_mat, geometry_type);
      if (inst_.telemetry.enabled()) {
        material_telemetry_features_update(mat);
      }
      return mat;
    }
    auto mat_reads_hwrt_shadow = [](GPUMaterial *gpumat) -> bool {
      if (gpumat == nullptr) {
        return false;
      }
      const eGPUMaterialNPRFeature npr_shadows = GPU_MAT_NPR_SHADOW_STABLE |
                                                 GPU_MAT_NPR_SHADOW_TEMPORAL |
                                                 GPU_MAT_NPR_SHADOW_SOFT;
      if (GPU_material_flag_get(gpumat,
                                GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_GLSL_LIGHT_ACCESS |
                                    GPU_MATFLAG_GLSL_SHADOW_ACCESS | GPU_MATFLAG_SHADER_TO_RGBA |
                                    GPU_MATFLAG_NPR_FOREACH_LIGHT) ||
          GPU_material_principled_npr_v2_has(gpumat) ||
          (GPU_material_npr_features_get(gpumat) & npr_shadows) != 0)
      {
        return true;
      }
      gpu::Shader *shader = GPU_material_get_shader(gpumat);
      return shader != nullptr &&
             (GPU_shader_get_sampler_binding(shader, "shader_info_hardware_visibility_tx") >= 0 ||
              GPU_shader_get_uniform(shader, "forward_shadow_options") >= 0);
    };

    if (inst_.is_baking()) {
      if (!(ob->visibility_flag & OB_HIDE_PROBE_VOLUME)) {
        mat.capture = material_pass_get(ob, blender_mat, MAT_PIPE_CAPTURE, geometry_type);
      }
      /* TODO(fclem): Still need the shading pass for correct attribute extraction. Would be better
       * to avoid this shader compilation in another context. */
      mat.shading = material_pass_get(ob,
                                      blender_mat,
                                      surface_pipe,
                                      geometry_type,
                                      MAT_PROBE_NONE,
                                      !(hide_on_camera || !color_write));
      mat.npr = MaterialPass();
      mat.overlap_masking = MaterialPass();
      mat.outline_occlusion = MaterialPass();
      mat.lightprobe_sphere_prepass = MaterialPass();
      mat.lightprobe_sphere_shading = MaterialPass();
      mat.planar_probe_prepass = MaterialPass();
      mat.planar_probe_shading = MaterialPass();
      mat.volume_occupancy = MaterialPass();
      mat.volume_material = MaterialPass();
      mat.stencil = MaterialPass();
      mat.has_volume = false; /* TODO */
      mat.has_surface = GPU_material_has_surface_output(mat.shading.gpumat);
    }
    else {
      if (!hide_on_camera) {
        if (use_forward_pipeline && color_write && geometry_type_is_mesh(geometry_type)) {
          node_tree_info_.lookup(blender_mat).uses_forward_mesh_surface = true;
        }
        mat.prepass = material_pass_get(ob, blender_mat, prepass_pipe, geometry_type);
      }

      mat.shading = material_pass_get(ob,
                                      blender_mat,
                                      surface_pipe,
                                      geometry_type,
                                      MAT_PROBE_NONE,
                                      !(hide_on_camera || !color_write));
      if (!hide_on_camera && color_write && use_outline && mat.uses_outline_control &&
          geometry_type_is_mesh(geometry_type))
      {
        mat.outline_freestyle = material_pass_get(
            ob, blender_mat, MAT_PIPE_OUTLINE_FREESTYLE, MAT_GEOM_MESH);
      }
      const bool has_deferred_npr_tree = !hide_on_camera && (surface_pipe == MAT_PIPE_DEFERRED) &&
                                         (node_tree_info.npr_tree != nullptr);
      const bool capture_tree = node_tree_info.capture_tree && geometry_type_is_mesh(geometry_type) &&
                               !(blender_mat->blend_flag & MA_BL_SS_REFRACTION);
      const bool local_visible = capture_tree && !hide_on_camera && color_write &&
                                 surface_pipe == MAT_PIPE_DEFERRED;
      const bool capture_attributes = local_visible &&
          !inst_.pipelines.deferred.prepare_capture(*blender_mat, *node_tree_info.capture_tree).is_empty();
      const bool needs_npr_pass = !hide_on_camera && color_write && surface_pipe == MAT_PIPE_DEFERRED &&
                                  ((local_visible && (ob->totcol > 1 || capture_attributes)) ||
                                   (node_tree_info.npr_tree && material_has_flag(mat.shading, GPU_MATFLAG_NPR)) ||
                                   GPU_material_has_external_radiance(mat.shading.gpumat));
      mat.npr = needs_npr_pass ? material_pass_get(
                                     ob, blender_mat, MAT_PIPE_DEFERRED_NPR, geometry_type) :
                                 MaterialPass();
      if (local_visible && (!capture_attributes || mat.npr.gpumat)) {
        mat.local_image_tree = node_tree_info.capture_tree;
        mat.local_image_id = node_tree_info.local_image_id;
      }
      const bool is_default_surface = blender_mat == BKE_material_default_surface();
      const bool needs_raytrace_transmission_depth =
          (blender_mat->blend_flag & MA_BL_SS_REFRACTION) != 0;
      const bool needs_outline_occlusion =
          !hide_on_camera && color_write && use_outline && !mat.uses_outline_control &&
          !is_default_surface && needs_raytrace_transmission_depth;
      if (needs_outline_occlusion) {
        mat.outline_occlusion = material_pass_get(
            ob, blender_mat, MAT_PIPE_PREPASS_OVERLAP, geometry_type);
      }
      else {
        mat.outline_occlusion = MaterialPass();
      }
      if (material_has_flag(mat.npr, GPU_MATFLAG_RAYCAST) && mat.prepass.gpumat != nullptr) {
        mat.prepass.sub_pass = inst_.pipelines.deferred.prepass_add(
            blender_mat,
            surface_draw_state_body(*blender_mat),
            mat.prepass.gpumat,
            has_motion,
            ob->refraction_layer_index,
            hide_from_raycast,
            true);
        mat.prepass.sub_pass->material_set(
            *inst_.manager, mat.prepass.gpumat, true, inst_.anisotropic_filtering);
        inst_.raytracing.bind_hardware_material_scene(*mat.prepass.sub_pass, mat.prepass.gpumat);
        mat.prepass.sub_pass->push_constant(
            "surface_cull_mode", int(surface_draw_state_body(*blender_mat).cull_method));
        mat.prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", false);
        mat.prepass.sub_pass->push_constant("hwrt_shadow_receiver", false);
      }
      if (mat.prepass.sub_pass && !use_forward_pipeline && color_write && depth_write &&
          inst_.path_tracing.enabled() && inst_.raytracing.use_hardware_shadows() &&
          (mat_reads_hwrt_shadow(mat.shading.gpumat) || mat_reads_hwrt_shadow(mat.npr.gpumat)))
      {
        mat.prepass.sub_pass->push_constant("hwrt_shadow_receiver", true);
      }
      if (mat.prepass.sub_pass && !use_forward_pipeline && color_write && depth_write &&
          ob->type == OB_MESH && inst_.raytracing.use_hardware_shadows() &&
          !GPU_material_has_depth_offset_output(mat.shading.gpumat) &&
          !GPU_material_has_gbuffer_output(mat.shading.gpumat, GPU_GBUFFER_DEPTH) &&
          !(blender_mat->blend_flag & MA_BL_SS_REFRACTION) &&
          (GPU_material_has_shader_info_cast_shadow(mat.shading.gpumat) ||
           GPU_material_has_shader_info_cast_shadow(mat.npr.gpumat)))
      {
        mat.prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", true);
        inst_.pipelines.has_hardware_cast_shadow_overlap = true;
      }
      if (hide_on_camera || !color_write) {
        /* Only null the sub_pass.
         * `mat.shading.gpumat` is always needed for using the GPU_material API. */
        mat.shading.sub_pass = nullptr;
        mat.npr.sub_pass = nullptr;
      }

      mat.overlap_masking = MaterialPass();
      mat.capture = MaterialPass();
      mat.stencil = MaterialPass();

      if (inst_.needs_lightprobe_sphere_passes() && !(ob->visibility_flag & OB_HIDE_PROBE_CUBEMAP))
      {
        mat.lightprobe_sphere_prepass = material_pass_get(
            ob, blender_mat, MAT_PIPE_PREPASS_DEFERRED, geometry_type, MAT_PROBE_REFLECTION);
        mat.lightprobe_sphere_shading = material_pass_get(
            ob, blender_mat, MAT_PIPE_DEFERRED, geometry_type, MAT_PROBE_REFLECTION);
        mat.lightprobe_sphere_npr = has_deferred_npr_tree ? material_pass_get(
                                                      ob,
                                                      blender_mat,
                                                      MAT_PIPE_DEFERRED_NPR,
                                                     geometry_type,
                                                     MAT_PROBE_REFLECTION) :
                                                 MaterialPass();
        if (material_has_flag(mat.lightprobe_sphere_npr, GPU_MATFLAG_RAYCAST) &&
            mat.lightprobe_sphere_prepass.gpumat != nullptr)
        {
          mat.lightprobe_sphere_prepass.sub_pass = inst_.pipelines.probe.prepass_add(
              blender_mat, mat.lightprobe_sphere_prepass.gpumat, hide_from_raycast, true);
          mat.lightprobe_sphere_prepass.sub_pass->material_set(
              *inst_.manager,
              mat.lightprobe_sphere_prepass.gpumat,
              true,
              inst_.anisotropic_filtering);
          inst_.raytracing.bind_hardware_material_scene(
              *mat.lightprobe_sphere_prepass.sub_pass, mat.lightprobe_sphere_prepass.gpumat);
          mat.lightprobe_sphere_prepass.sub_pass->push_constant(
              "surface_cull_mode", int(surface_draw_state_body(*blender_mat).cull_method));
          mat.lightprobe_sphere_prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", false);
          mat.lightprobe_sphere_prepass.sub_pass->push_constant("hwrt_shadow_receiver", false);
        }
        if (mat.lightprobe_sphere_prepass.sub_pass && color_write && depth_write &&
            inst_.path_tracing.enabled() && inst_.raytracing.use_hardware_shadows())
        {
          mat.lightprobe_sphere_prepass.sub_pass->push_constant("hwrt_shadow_receiver", true);
        }
        if (mat.lightprobe_sphere_prepass.sub_pass && color_write && depth_write &&
            ob->type == OB_MESH && inst_.raytracing.use_hardware_shadows() &&
            !GPU_material_has_depth_offset_output(mat.lightprobe_sphere_shading.gpumat) &&
            !GPU_material_has_gbuffer_output(mat.lightprobe_sphere_shading.gpumat,
                                             GPU_GBUFFER_DEPTH) &&
            !(blender_mat->blend_flag & MA_BL_SS_REFRACTION) &&
            (GPU_material_has_shader_info_cast_shadow(mat.lightprobe_sphere_shading.gpumat) ||
             GPU_material_has_shader_info_cast_shadow(mat.lightprobe_sphere_npr.gpumat)))
        {
          mat.lightprobe_sphere_prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", true);
          inst_.pipelines.has_hardware_cast_shadow_overlap = true;
          inst_.pipelines.has_hardware_shadow_classification = true;
        }
      }
      else {
        mat.lightprobe_sphere_prepass = MaterialPass();
        mat.lightprobe_sphere_shading = MaterialPass();
        mat.lightprobe_sphere_npr = MaterialPass();
      }

      if (inst_.needs_planar_probe_passes() && !(ob->visibility_flag & OB_HIDE_PROBE_PLANAR)) {
        mat.planar_probe_prepass = material_pass_get(
            ob, blender_mat, MAT_PIPE_PREPASS_PLANAR, geometry_type, MAT_PROBE_PLANAR);
        mat.planar_probe_shading = material_pass_get(
            ob, blender_mat, MAT_PIPE_DEFERRED, geometry_type, MAT_PROBE_PLANAR);
        mat.planar_probe_npr = has_deferred_npr_tree ? material_pass_get(
                                                  ob,
                                                  blender_mat,
                                                  MAT_PIPE_DEFERRED_NPR,
                                                 geometry_type,
                                                 MAT_PROBE_PLANAR) :
                                             MaterialPass();
        if (material_has_flag(mat.planar_probe_npr, GPU_MATFLAG_RAYCAST) &&
            mat.planar_probe_prepass.gpumat != nullptr)
        {
          mat.planar_probe_prepass.sub_pass = inst_.pipelines.planar.prepass_add(
              blender_mat, mat.planar_probe_prepass.gpumat, hide_from_raycast, true);
          mat.planar_probe_prepass.sub_pass->material_set(
              *inst_.manager, mat.planar_probe_prepass.gpumat, true, inst_.anisotropic_filtering);
          inst_.raytracing.bind_hardware_material_scene(*mat.planar_probe_prepass.sub_pass,
                                                       mat.planar_probe_prepass.gpumat);
          mat.planar_probe_prepass.sub_pass->push_constant(
              "surface_cull_mode", int(surface_draw_state_body(*blender_mat).cull_method));
          mat.planar_probe_prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", false);
          mat.planar_probe_prepass.sub_pass->push_constant("hwrt_shadow_receiver", false);
        }
        if (mat.planar_probe_prepass.sub_pass && color_write && depth_write &&
            inst_.path_tracing.enabled() && inst_.raytracing.use_hardware_shadows())
        {
          mat.planar_probe_prepass.sub_pass->push_constant("hwrt_shadow_receiver", true);
        }
        if (mat.planar_probe_prepass.sub_pass && color_write && depth_write &&
            ob->type == OB_MESH && inst_.raytracing.use_hardware_shadows() &&
            !GPU_material_has_depth_offset_output(mat.planar_probe_shading.gpumat) &&
            !GPU_material_has_gbuffer_output(mat.planar_probe_shading.gpumat, GPU_GBUFFER_DEPTH) &&
            !(blender_mat->blend_flag & MA_BL_SS_REFRACTION) &&
            (GPU_material_has_shader_info_cast_shadow(mat.planar_probe_shading.gpumat) ||
             GPU_material_has_shader_info_cast_shadow(mat.planar_probe_npr.gpumat)))
        {
          mat.planar_probe_prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", true);
          inst_.pipelines.has_hardware_cast_shadow_overlap = true;
          inst_.pipelines.has_hardware_shadow_classification = true;
        }
      }
      else {
        mat.planar_probe_prepass = MaterialPass();
        mat.planar_probe_shading = MaterialPass();
        mat.planar_probe_npr = MaterialPass();
      }

      mat.has_surface = GPU_material_has_surface_output(mat.shading.gpumat);
      mat.has_volume = GPU_material_has_volume_output(mat.shading.gpumat);
      if (mat.has_volume && !hide_on_camera) {
        /* The volume of tessellated meshes is not tessellated. */
        const eMaterialGeometry volume_geometry_type = geometry_type_is_mesh(geometry_type) ?
                                                           MAT_GEOM_MESH :
                                                           geometry_type;
        mat.volume_occupancy = material_pass_get(
            ob, blender_mat, MAT_PIPE_VOLUME_OCCUPANCY, volume_geometry_type);
        mat.volume_material = material_pass_get(
            ob, blender_mat, MAT_PIPE_VOLUME_MATERIAL, volume_geometry_type);
      }
    }

    const MaterialPass surface_pass_for_depth_offset = mat.shading.gpumat != nullptr ? mat.shading :
                                                                                       mat.prepass;
    const bool disable_depth_offset_shadow = material_uses_virtual_depth(
        *blender_mat, surface_pass_for_depth_offset);
    /* Shadow maps cannot represent this material mode consistently because lighting evaluates the
     * depth-offset position while the caster geometry remains at the original surface. */
    const bool is_shadow_caster = !(ob->visibility_flag & OB_HIDE_SHADOW);
    if (is_shadow_caster) {
      const bool was_depth_offset_shadow_disabled = depth_offset_shadow_disabled_mats_.contains(
          blender_mat);
      if (disable_depth_offset_shadow) {
        current_depth_offset_shadow_disabled_mats_.add(blender_mat);
      }
      if (was_depth_offset_shadow_disabled != disable_depth_offset_shadow) {
        inst_.shadows.reset();
      }
    }
    if (is_shadow_caster && !disable_depth_offset_shadow) {
      const bool use_shadow_maps = (inst_.scene->eevee.flag & SCE_EEVEE_SHADOW_ENABLED) != 0 &&
                                   !inst_.path_tracing.enabled() &&
                                   !inst_.path_tracing.pipeline_pending() &&
                                   !inst_.raytracing.hardware_shadows_requested();
      if (use_shadow_maps) {
        mat.shadow = material_pass_get(ob, blender_mat, MAT_PIPE_SHADOW, geometry_type);
        mat.shadow.casts_shadow = mat.shadow.sub_pass != nullptr;
      }
      else {
        mat.shadow = MaterialPass();
        mat.shadow.casts_shadow = blender_mat->eevee_domain != MA_EEVEE_DOMAIN_FILTER;
      }
    }

    if (geometry_type == MAT_GEOM_MESH) {
      mat.pt_surface = inst_.path_tracing.surface_shader_get(blender_mat);
    }
    mat.is_alpha_blend_transparent = color_write && use_forward_pipeline &&
                                     material_has_flag(mat.shading, GPU_MATFLAG_TRANSPARENT);
    mat.has_transparent_shadows = !disable_depth_offset_shadow &&
                                  ((blender_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) != 0) &&
                                  material_has_flag(mat.shading, GPU_MATFLAG_TRANSPARENT);

    MaterialStencilState stencil = material_stencil_state_get(blender_mat);
    if (blender_mat->stencil_mode == MA_STENCIL_STANDARD && !hide_on_camera && mat.has_surface &&
        stencil.enabled && !mat.is_alpha_blend_transparent &&
        mat.prepass.gpumat != nullptr)
    {
      const bool use_forward_stencil_pipeline = blender_mat->surface_render_method ==
                                                MA_SURFACE_METHOD_FORWARD;
      MaterialPass stencil_pass = mat.prepass;
      if (!use_forward_stencil_pipeline && use_forward_pipeline) {
        const eMaterialPipeline stencil_prepass_pipe = has_motion ?
                                                           MAT_PIPE_PREPASS_DEFERRED_VELOCITY :
                                                           MAT_PIPE_PREPASS_DEFERRED;
        stencil_pass = material_pass_get(ob, blender_mat, stencil_prepass_pipe, geometry_type);
      }
      mat.stencil.gpumat = stencil_pass.gpumat;
      mat.stencil.sub_pass = use_forward_stencil_pipeline ?
                                 inst_.pipelines.forward.stencil_opaque_add(
                                     ob, blender_mat, mat.stencil.gpumat, has_motion, false) :
                                 inst_.pipelines.deferred.stencil_add(
                                     blender_mat,
                                     mat.stencil.gpumat,
                                     ob->refraction_layer_index,
                                     has_motion,
                                     material_has_flag(mat.npr, GPU_MATFLAG_RAYCAST));
      if (mat.stencil.sub_pass != nullptr) {
        /* The stencil pass is the 5.1-style material prepass for stencil-enabled surfaces. It
         * writes depth, prepass attachments, and user stencil in stencil_order before HiZ/shadows. */
        mat.prepass.sub_pass = nullptr;
        if (!use_forward_stencil_pipeline && !use_forward_pipeline && color_write && depth_write &&
            inst_.raytracing.use_hardware_shadows())
        {
          if (inst_.path_tracing.enabled() &&
              (mat_reads_hwrt_shadow(mat.shading.gpumat) || mat_reads_hwrt_shadow(mat.npr.gpumat)))
          {
            mat.stencil.sub_pass->push_constant("hwrt_shadow_receiver", true);
          }
          if (ob->type == OB_MESH &&
              !GPU_material_has_depth_offset_output(mat.shading.gpumat) &&
              !GPU_material_has_gbuffer_output(mat.shading.gpumat, GPU_GBUFFER_DEPTH) &&
              !(blender_mat->blend_flag & MA_BL_SS_REFRACTION) &&
              (GPU_material_has_shader_info_cast_shadow(mat.shading.gpumat) ||
               GPU_material_has_shader_info_cast_shadow(mat.npr.gpumat)))
          {
            mat.stencil.sub_pass->push_constant("hwrt_cast_shadow_overlap", true);
            inst_.pipelines.has_hardware_cast_shadow_overlap = true;
          }
        }
      }
    }

    if (!inst_.is_baking() && !hide_on_camera && stencil.enabled &&
        blender_mat->stencil_mode == MA_STENCIL_EARLY_MARKER &&
        geometry_type_has_surface(geometry_type))
    {
      SurfaceDrawState marker_state = surface_draw_state_body(*blender_mat);
      marker_state.color_write = false;
      marker_state.depth_write = false;
      mat.stencil = material_pass_get(ob,
                                      blender_mat,
                                      MAT_PIPE_PREPASS_DEFERRED,
                                      geometry_type,
                                      MAT_PROBE_NONE,
                                      false,
                                      &marker_state,
                                      false,
                                      true);
      mat.stencil.sub_pass = inst_.pipelines.deferred.early_stencil_add(blender_mat,
                                                                        mat.stencil.gpumat);
    }

    mat.stencil_writer_surface = stencil_writer_surface_get(ob, blender_mat, geometry_type);

    if (!inst_.is_baking() && !is_filter_material && geometry_type_is_mesh(geometry_type))
    {
      /* Shells are drawn using their own batch and are not tessellated. */
      const eMaterialGeometry shell_geometry_type = MAT_GEOM_MESH;
      if (node_tree_info.has_outline_shell) {
        mat.is_outline_shell_blended = blender_mat->outline_shell_transparency_method ==
                                        MA_OUTLINE_SHELL_BLENDED;
        mat.outline_shell_bounds_inflation = node_tree_info.outline_shell_bounds_inflation;
        const SurfaceDrawState shell_state = surface_draw_state_outline_shell(*blender_mat);
        const bool use_deferred = shell_state.depth_write &&
                                  shell_state.ztest_mode == MA_ZTEST_LESS_EQUAL &&
                                  blender_mat->outline_shell_render_method ==
                                      MA_OUTLINE_SHELL_DEFERRED;
        const bool use_prepass = !hide_on_camera && shell_state.depth_write;
        const eMaterialPipeline shell_prepass_pipe =
            use_deferred ? (has_motion ? MAT_PIPE_PREPASS_DEFERRED_VELOCITY :
                                        MAT_PIPE_PREPASS_DEFERRED) :
                           (has_motion ? MAT_PIPE_PREPASS_FORWARD_VELOCITY :
                                         MAT_PIPE_PREPASS_FORWARD);
        const eMaterialPipeline shell_shading_pipe = use_deferred ? MAT_PIPE_DEFERRED :
                                                                         MAT_PIPE_FORWARD;
        if (use_prepass) {
          mat.outline_shell_prepass = material_pass_get(ob,
                                                     blender_mat,
                                                     shell_prepass_pipe,
                                                     shell_geometry_type,
                                                     MAT_PROBE_NONE,
                                                     true,
                                                     &shell_state,
                                                     true);
        }
        if (!hide_on_camera) {
          mat.outline_shell_shading = material_pass_get(ob,
                                                     blender_mat,
                                                     shell_shading_pipe,
                                                     shell_geometry_type,
                                                     MAT_PROBE_NONE,
                                                     true,
                                                     &shell_state,
                                                     true);
        }
        /* Draw only when every pass required by the chosen route is available, otherwise the
         * surface would punch holes or depth-test against a missing prepass while compiling. */
        if (mat.outline_shell_shading.gpumat == nullptr ||
            (use_prepass && mat.outline_shell_prepass.gpumat == nullptr))
        {
          mat.outline_shell_prepass = MaterialPass();
          mat.outline_shell_shading = MaterialPass();
        }
        if (mat.outline_shell_prepass.sub_pass != nullptr && use_deferred &&
            inst_.raytracing.use_hardware_shadows())
        {
          if (inst_.path_tracing.enabled() &&
              mat_reads_hwrt_shadow(mat.outline_shell_shading.gpumat))
          {
            mat.outline_shell_prepass.sub_pass->push_constant("hwrt_shadow_receiver", true);
          }
          if (GPU_material_has_shader_info_cast_shadow(mat.outline_shell_shading.gpumat)) {
            mat.outline_shell_prepass.sub_pass->push_constant("hwrt_cast_shadow_overlap", true);
            inst_.pipelines.has_hardware_cast_shadow_overlap = true;
          }
        }
        /* Camera visibility must not disable independently enabled shadow casting. */
        if (is_shadow_caster &&
            (blender_mat->outline_shell_flag & MA_OUTLINE_SHELL_CAST_SHADOW))
        {
          mat.outline_shell_shadow = material_pass_get(ob,
                                                    blender_mat,
                                                    MAT_PIPE_SHADOW,
                                                    shell_geometry_type,
                                                    MAT_PROBE_NONE,
                                                    true,
                                                    &shell_state,
                                                    true);
          mat.has_outline_shell_transparent_shadows =
              mat.outline_shell_shadow.gpumat != nullptr &&
              GPU_material_outline_shell_has_alpha(mat.outline_shell_shadow.gpumat);
        }
      }
    }

    if (inst_.telemetry.enabled()) {
      material_telemetry_features_update(mat);
    }
    return mat;
  });

  inst_.render_textures.object_sync(ob_handle, mat);
  return mat;
}

blender::Material *MaterialModule::material_from_slot(Object *ob, int slot)
{
  blender::Material *ma = BKE_object_material_get_eval(ob, slot + 1);
  if (ma == nullptr) {
    if (ob->type == OB_VOLUME) {
      return BKE_material_default_volume();
    }
    if (ob->type == OB_POINTCLOUD) {
      PointCloud &pointcloud = DRW_object_get_data_for_drawing<PointCloud>(*ob);
      if (pointcloud.type == PointCloudType::GSplat) {
        return BKE_material_default_gsplat();
      }
    }
    return BKE_material_default_surface();
  }
  return ma;
}

MaterialArray &MaterialModule::material_array_get(const ObjectHandle &ob_handle,
                                                  bool has_motion,
                                                  bool use_tessellation)
{
  Object *ob = ob_handle.object;

  material_array_.materials.clear();
  material_array_.gpu_materials.clear();
  material_array_.gpu_materials_npr.clear();
  material_array_.gpu_materials_outline_shell.clear();

  const int materials_len = BKE_object_material_used_with_fallback_eval(*ob);

  /* Preserve slot indexing, but don't prepare materials that no evaluated face can draw.
   * Edit/sculpt and empty meshes keep the established fallback path. */
  const VectorSet<int> *used_slots = nullptr;
  if (ob->type == OB_MESH && ob->mode == OB_MODE_OBJECT) {
    const Mesh &mesh = DRW_object_get_data_for_drawing<Mesh>(*ob);
    if (mesh.faces_num > 0 && mesh.runtime->edit_mesh == nullptr && materials_len > 1) {
      const VectorSet<int> &indices = mesh.material_indices_used();
      const int actual_slots = BKE_object_material_count_eval(*ob, mesh.id);
      if (!indices.is_empty() && std::all_of(indices.begin(), indices.end(), [&](const int i) {
            return i >= 0 && i < materials_len && i < actual_slots;
          }))
      {
        used_slots = &indices;
      }
    }
  }

  bool shell_self_occlusion = false;
  if (ob->type == OB_MESH && !inst_.is_baking() &&
      !((ob->visibility_flag & OB_HIDE_CAMERA) || (ob->base_flag & BASE_INDIRECT_ONLY)))
  {
    for (const int i : IndexRange(materials_len)) {
      if (used_slots != nullptr && !used_slots->contains(i)) {
        continue;
      }
      blender::Material *mat = material_override ? material_override : material_from_slot(ob, i);
      if ((mat->outline_shell_flag & MA_OUTLINE_SHELL_SELF_OCCLUSION) &&
          node_tree_info_get(mat).has_outline_shell)
      {
        shell_self_occlusion = true;
        break;
      }
    }
  }

  for (auto i : IndexRange(materials_len)) {
    if (used_slots != nullptr && !used_slots->contains(i)) {
      material_array_.materials.append(Material{});
      material_array_.gpu_materials.append(nullptr);
      material_array_.gpu_materials_npr.append(nullptr);
      material_array_.gpu_materials_outline_shell.append(nullptr);
      skipped_material_slots_++;
      continue;
    }
    blender::Material *blender_mat = (material_override) ? material_override :
                                                           material_from_slot(ob, i);
    eMaterialGeometry geometry_type = to_material_geometry(ob);
    if (geometry_type == MAT_GEOM_MESH && use_tessellation && !inst_.is_baking() &&
        node_tree_info_get(blender_mat).has_tessellation)
    {
      geometry_type = MAT_GEOM_MESH_TESS;
    }
    Material &mat = material_sync(ob_handle, blender_mat, geometry_type, has_motion);

    /* \note Perform a whole copy since next material_sync() can move the Material memory location
     * (i.e: because of its container growing) */
    material_array_.materials.append(mat);
    if (shell_self_occlusion) {
      material_array_.materials.last().uses_shell_self_occlusion = true;
      material_array_.materials.last().outline_shell_self_depth = material_pass_get(
          ob,
          blender_mat,
          MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH,
          geometry_type,
          MAT_PROBE_NONE,
          false);
    }
    material_array_.gpu_materials.append(mat.shading.gpumat);
    material_array_.gpu_materials_npr.append(mat.npr.gpumat);
    GPUMaterial *shell_gpumat = mat.outline_shell_shading.gpumat;
    if (shell_gpumat == nullptr) {
      shell_gpumat = mat.outline_shell_prepass.gpumat;
    }
    if (shell_gpumat == nullptr) {
      /* Shadow-only shells still need a mesh batch with their displacement attributes. */
      shell_gpumat = mat.outline_shell_shadow.gpumat;
    }
    material_array_.gpu_materials_outline_shell.append(shell_gpumat);
  }
  return material_array_;
}

Material MaterialModule::material_get(const ObjectHandle &ob_handle,
                                      bool has_motion,
                                      int mat_nr,
                                      eMaterialGeometry geometry_type)
{
  blender::Material *blender_mat = (material_override) ?
                                       material_override :
                                       material_from_slot(ob_handle.object, mat_nr);

  return material_sync(ob_handle, blender_mat, geometry_type, has_motion);
}

ShaderGroups MaterialModule::default_materials_load(bool block_until_ready)
{
  bool shaders_are_ready = true;
  const bool use_outline = inst_.scene != nullptr && inst_.scene->eevee.use_outline != 0;
  const bool allow_hardware_shadows = inst_.raytracing.material_hardware_shadows_supported();
  auto request_shader =
      [&](blender::Material *mat, eMaterialPipeline pipeline, eMaterialGeometry geom) {
        ShaderModule::MaterialShaderRequest req;
        req.pipeline_type = pipeline;
        req.geometry_type = geom;
        req.probe_capture = MAT_PROBE_NONE;
        req.deferred_compilation = !block_until_ready;
        req.use_outline = use_outline;
        req.allow_hardware_shadows = allow_hardware_shadows;
        GPUMaterial *gpu_mat = inst_.shaders.material_shader_get(mat, mat->nodetree, req);
        shaders_are_ready = shaders_are_ready && GPU_material_status(gpu_mat) == GPU_MAT_SUCCESS;
      };

  request_shader(default_surface, MAT_PIPE_PREPASS_DEFERRED, MAT_GEOM_MESH);
  request_shader(default_surface, MAT_PIPE_PREPASS_DEFERRED_VELOCITY, MAT_GEOM_MESH);
  request_shader(default_surface, MAT_PIPE_DEFERRED, MAT_GEOM_MESH);
  const bool use_shadow_maps = inst_.scene != nullptr &&
                               (inst_.scene->eevee.flag & SCE_EEVEE_SHADOW_ENABLED) != 0 &&
                               !inst_.path_tracing.enabled() &&
                               !inst_.path_tracing.pipeline_pending() &&
                               !inst_.raytracing.hardware_shadows_requested();
  if (use_shadow_maps) {
    request_shader(default_surface, MAT_PIPE_SHADOW, MAT_GEOM_MESH);
  }

  return shaders_are_ready ? DEFAULT_MATERIALS : NONE;
}

/** \} */

}  // namespace blender::eevee
