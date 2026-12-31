/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shader module that manage shader libraries, deferred compilation,
 * and static shader usage.
 */

#include "GPU_capabilities.hh"
#include "GPU_context.hh"

#include "BKE_material.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"

#include "DEG_depsgraph.hh"

#include "DNA_light_types.h"
#include "DNA_world_types.h"

#include "gpu_codegen.hh"
#include "gpu_shader_create_info.hh"

#include "NOD_npr_capture.hh"
#include "NOD_shader.h"

#include "eevee_shader.hh"

#include "eevee_pipeline.hh"
#include "eevee_renderbuffers.hh"
#include "eevee_shadow.hh"

#include "BLI_assert.hh"
#include "BLI_math_bits.hh"
#include "BLI_set.hh"
#include "BLI_string.hh"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fmt/format.h>

namespace blender::eevee {

bool material_output_has_depth_offset(bNodeTree *nodetree)
{
  if (nodetree == nullptr) {
    return false;
  }
  nodetree->ensure_topology_cache();
  bNode *output = ntreeShaderOutputNode(nodetree, SHD_OUTPUT_EEVEE);
  if (output == nullptr) {
    return false;
  }
  const bNodeSocket *depth_offset = output->input_by_identifier("Depth Offset"_ustr);
  return depth_offset != nullptr && depth_offset->is_available() &&
         depth_offset->is_directly_linked();
}

static bool material_depth_offset_affects_lighting(const blender::Material *material)
{
  return material == nullptr || material->depth_offset_affect_lighting != 0;
}

static uint64_t shader_node_tree_key_get(const bNodeTree *tree)
{
  if (tree == nullptr) {
    return 0;
  }
  const bNodeTree *original_tree = DEG_get_original(tree);
  return uint64_t(original_tree ? original_tree->id.session_uid : tree->id.session_uid);
}

static bool material_pipeline_supports_depth_offset(eMaterialPipeline pipeline_type,
                                                    eMaterialGeometry geometry_type)
{
  return geometry_type_has_surface(geometry_type) && ELEM(pipeline_type,
                                                          MAT_PIPE_PREPASS_FORWARD_VELOCITY,
                                                          MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
                                                          MAT_PIPE_PREPASS_OVERLAP,
                                                          MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH,
                                                          MAT_PIPE_PREPASS_FORWARD,
                                                          MAT_PIPE_PREPASS_DEFERRED,
                                                          MAT_PIPE_PREPASS_PLANAR,
                                                          MAT_PIPE_DEFERRED,
                                                          MAT_PIPE_DEFERRED_NPR,
                                                          MAT_PIPE_FORWARD);
}

static bool material_pipeline_supports_gbuffer(const eMaterialPipeline pipeline_type,
                                               const eMaterialGeometry geometry_type)
{
  return (geometry_type_is_mesh(geometry_type) || geometry_type == MAT_GEOM_WORLD_SURFACE) &&
         ELEM(pipeline_type,
              MAT_PIPE_PREPASS_DEFERRED,
              MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
              MAT_PIPE_DEFERRED,
              MAT_PIPE_DEFERRED_NPR);
}

static void material_tag_stencil_reads(GPUMaterial *gpumat,
                                       const eMaterialPipeline pipeline_type,
                                       const eMaterialGeometry geometry_type,
                                       const eMaterialProbe probe_capture)
{
  if (probe_capture != MAT_PROBE_NONE || ELEM(geometry_type, MAT_GEOM_WORLD, MAT_GEOM_VOLUME) ||
      !ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD))
  {
    return;
  }
  if (GPU_material_stencil_value_used(gpumat)) {
    GPU_material_stencil_value_readable_set(gpumat);
  }
  if (GPU_material_stencil_surface_used(gpumat)) {
    GPU_material_stencil_surface_readable_set(gpumat);
  }
}

class MaterialGeneratedSourceCache {
 public:
  enum ContentFlag : uint8_t {
    CONTENT_SCANNED = (1u << 0),
    CONTENT_LIGHT_SHADOW = (1u << 1),
    CONTENT_LIGHT_CAST_SHADOW_RAW = (1u << 2),
    CONTENT_SHADOW_MAP = (1u << 3),
    CONTENT_AMBIENT_LIGHTING = (1u << 4),
  };

 private:
  const GPUMaterial *gpumat_ = nullptr;
  Vector<const GPUMaterialGeneratedSource *> sources_;
  Map<StringRefNull, int> index_by_name_;
  mutable Vector<uint32_t> visit_stamp_;
  mutable uint32_t current_stamp_ = 0;
  mutable Vector<uint8_t> content_flags_;
  mutable Vector<int8_t> shadow_independent_memo_;

  uint32_t next_stamp() const
  {
    if (current_stamp_ == UINT32_MAX) {
      visit_stamp_.fill(0);
      current_stamp_ = 0;
    }
    return ++current_stamp_;
  }

  uint8_t content_flags_get(const int idx) const
  {
    uint8_t flags = content_flags_[idx];
    if (flags & CONTENT_SCANNED) {
      return flags;
    }
    flags = CONTENT_SCANNED;
    const std::string &src = sources_[idx]->content;
    const char *data = src.data();
    const size_t len = src.size();
    const auto is_ident = [](unsigned char ch) { return ch == '_' || std::isalnum(ch); };
    size_t i = 0;
    while (i < len) {
      if (!is_ident(static_cast<unsigned char>(data[i]))) {
        i++;
        continue;
      }
      const size_t start = i;
      i++;
      while (i < len && is_ident(static_cast<unsigned char>(data[i]))) {
        i++;
      }
      const StringRef token(data + start, i - start);
      switch (token.size()) {
        case 13:
          if (token == "moment_sat_tx") {
            flags |= CONTENT_SHADOW_MAP;
          }
          break;
        case 15:
          if (token == "shadow_atlas_tx") {
            flags |= CONTENT_SHADOW_MAP;
          }
          break;
        case 17:
          if (token == "glsl_light_shadow") {
            flags |= CONTENT_LIGHT_SHADOW;
          }
          break;
        case 18:
          if (token == "shadow_tilemaps_tx") {
            flags |= CONTENT_SHADOW_MAP;
          }
          break;
        case 21:
          if (token == "glsl_light_shadow_raw") {
            flags |= CONTENT_LIGHT_SHADOW;
          }
          else if (token == "glsl_ambient_lighting") {
            flags |= CONTENT_AMBIENT_LIGHTING;
          }
          break;
        case 22:
          if (token == "shadow_caster_atlas_tx") {
            flags |= CONTENT_SHADOW_MAP;
          }
          break;
        case 26:
          if (token == "glsl_light_cast_shadow_raw") {
            flags |= CONTENT_LIGHT_CAST_SHADOW_RAW;
          }
          break;
        case 28:
          if (token == "eevee_shadow_filter_material") {
            flags |= CONTENT_SHADOW_MAP;
          }
          break;
        default:
          break;
      }
    }
    content_flags_[idx] = flags;
    return flags;
  }

  bool dependency_tree_contains_rec(const StringRefNull dependency_name,
                                    const StringRefNull needle,
                                    const uint32_t stamp) const
  {
    if (dependency_name == needle) {
      return true;
    }
    if (dependency_name.is_empty()) {
      return false;
    }
    const int idx = find_index(dependency_name);
    if (idx < 0 || visit_stamp_[idx] == stamp) {
      return false;
    }
    visit_stamp_[idx] = stamp;
    for (const std::string &dependency : sources_[idx]->dependencies) {
      if (dependency_tree_contains_rec(StringRefNull(dependency.c_str()), needle, stamp)) {
        return true;
      }
    }
    return false;
  }

  bool dependency_source_has_flags_rec(const StringRefNull dependency_name,
                                       const uint8_t mask,
                                       const uint32_t stamp) const
  {
    if (dependency_name.is_empty()) {
      return false;
    }
    const int idx = find_index(dependency_name);
    if (idx < 0 || visit_stamp_[idx] == stamp) {
      return false;
    }
    visit_stamp_[idx] = stamp;
    if ((content_flags_get(idx) & mask) != 0) {
      return true;
    }
    for (const std::string &dependency : sources_[idx]->dependencies) {
      if (dependency_source_has_flags_rec(StringRefNull(dependency.c_str()), mask, stamp)) {
        return true;
      }
    }
    return false;
  }

  bool dependency_shadow_independent_rec(const StringRefNull dependency_name) const
  {
    if (dependency_name.is_empty()) {
      return true;
    }
    const int idx = find_index(dependency_name);
    if (idx < 0) {
      return true;
    }
    if (shadow_independent_memo_[idx] >= 0) {
      return shadow_independent_memo_[idx] != 0;
    }
    /* Break any hypothetical cycles optimistically, matching the prior visited-set traversal. */
    shadow_independent_memo_[idx] = 1;
    const GPUMaterialGeneratedSource *source = sources_[idx];
    bool independent = source->shadow_independent;
    if (independent) {
      for (const std::string &dep : source->dependencies) {
        if (!dependency_shadow_independent_rec(StringRefNull(dep.c_str()))) {
          independent = false;
          break;
        }
      }
    }
    shadow_independent_memo_[idx] = independent ? 1 : 0;
    return independent;
  }

 public:
  explicit MaterialGeneratedSourceCache(const GPUMaterial *gpumat) : gpumat_(gpumat)
  {
    const int count = GPU_material_generated_source_count(gpumat);
    sources_.reserve(count);
    index_by_name_.reserve(count);
    for (int i = 0; i < count; i++) {
      const GPUMaterialGeneratedSource *generated_source = GPU_material_generated_source_get(
          gpumat, i);
      if (generated_source != nullptr) {
        const int idx = sources_.size();
        sources_.append(generated_source);
        index_by_name_.add(StringRefNull(generated_source->filename.c_str()), idx);
      }
    }
    visit_stamp_.resize(sources_.size(), 0);
    content_flags_.resize(sources_.size(), 0);
    shadow_independent_memo_.resize(sources_.size(), -1);
  }

  const GPUMaterial *gpumat() const
  {
    return gpumat_;
  }

  int size() const
  {
    return sources_.size();
  }

  Span<const GPUMaterialGeneratedSource *> sources() const
  {
    return sources_;
  }

  int find_index(const StringRefNull filename) const
  {
    return index_by_name_.lookup_default(filename, -1);
  }

  const GPUMaterialGeneratedSource *source_at(const int index) const
  {
    return sources_[index];
  }

  bool graph_dependency_tree_contains(const GPUGraphOutput &graph, const StringRefNull needle) const
  {
    const uint32_t stamp = next_stamp();
    for (const StringRefNull dependency_name : graph.dependencies) {
      if (dependency_tree_contains_rec(dependency_name, needle, stamp)) {
        return true;
      }
    }
    return false;
  }

  bool graph_dependency_source_has_flags(const GPUGraphOutput &graph, const uint8_t mask) const
  {
    const uint32_t stamp = next_stamp();
    for (const StringRefNull dependency_name : graph.dependencies) {
      if (dependency_source_has_flags_rec(dependency_name, mask, stamp)) {
        return true;
      }
    }
    return false;
  }

  bool graph_sources_shadow_independent(const GPUGraphOutput &graph) const
  {
    for (const StringRefNull dependency_name : graph.dependencies) {
      if (!dependency_shadow_independent_rec(dependency_name)) {
        return false;
      }
    }
    return true;
  }
};

static void material_generated_dependency_append(const MaterialGeneratedSourceCache &source_cache,
                                                 const StringRefNull dependency_name,
                                                 Set<StringRefNull> &r_static_dependencies,
                                                 MutableSpan<uint8_t> r_emitted_generated_sources,
                                                 std::stringstream &r_generated_source_block)
{
  if (dependency_name.is_empty()) {
    return;
  }

  const int source_index = source_cache.find_index(dependency_name);
  if (source_index < 0) {
    if (dependency_name == "gpu_shader_material_shader_info.glsl" &&
        GPU_material_flag_get(source_cache.gpumat(), GPU_MATFLAG_SHADOW_FILTER_METHODS))
    {
      r_static_dependencies.add("eevee_shadow_filter_methods.bsl.hh");
    }
    r_static_dependencies.add(dependency_name);
    return;
  }

  if (r_emitted_generated_sources[source_index] != 0) {
    return;
  }
  r_emitted_generated_sources[source_index] = 1;

  const GPUMaterialGeneratedSource *generated_source = source_cache.source_at(source_index);
  for (const std::string &generated_dependency : generated_source->dependencies) {
    material_generated_dependency_append(source_cache,
                                         StringRefNull(generated_dependency.c_str()),
                                         r_static_dependencies,
                                         r_emitted_generated_sources,
                                         r_generated_source_block);
  }

  r_generated_source_block << generated_source->content;
  if (!generated_source->content.empty() && generated_source->content.back() != '\n') {
    r_generated_source_block << "\n";
  }
  r_generated_source_block << "\n";
}

static void material_graph_dependencies_append(const MaterialGeneratedSourceCache &source_cache,
                                               const Vector<StringRefNull> &dependencies,
                                               Set<StringRefNull> &r_static_dependencies,
                                               MutableSpan<uint8_t> r_emitted_generated_sources,
                                               std::stringstream &r_generated_source_block)
{
  for (const StringRefNull dependency_name : dependencies) {
    material_generated_dependency_append(source_cache,
                                         dependency_name,
                                         r_static_dependencies,
                                         r_emitted_generated_sources,
                                         r_generated_source_block);
  }
}

static Vector<std::string> material_dependencies_finalize(const Set<StringRefNull> &dependencies)
{
  Vector<std::string> result;
  result.reserve(dependencies.size());
  for (const StringRefNull dependency_name : dependencies) {
    result.append(dependency_name);
  }
  std::ranges::sort(result);
  return result;
}

static bool material_graph_uses_glsl_light_access(const MaterialGeneratedSourceCache &source_cache,
                                                  const GPUGraphOutput &graph)
{
  return source_cache.graph_dependency_tree_contains(
      graph, "gpu_shader_material_glsl_light_access.glsl");
}

static bool material_graph_uses_light_shadow(const MaterialGeneratedSourceCache &source_cache,
                                             const GPUGraphOutput &graph)
{
  return source_cache.graph_dependency_source_has_flags(
      graph, MaterialGeneratedSourceCache::CONTENT_LIGHT_SHADOW);
}

static bool material_graph_uses_shadow_map(const MaterialGeneratedSourceCache &source_cache,
                                           const GPUGraphOutput &graph)
{
  return source_cache.graph_dependency_source_has_flags(
      graph, MaterialGeneratedSourceCache::CONTENT_SHADOW_MAP);
}

static bool material_graph_uses_hiz_data(const MaterialGeneratedSourceCache &source_cache,
                                         const GPUGraphOutput &graph)
{
  return source_cache.graph_dependency_tree_contains(
      graph, "gpu_shader_material_curvature.glsl");
}

static bool material_codegen_uses_hiz_data(const MaterialGeneratedSourceCache &source_cache,
                                           const GPUCodegenOutput &codegen)
{
  if (material_graph_uses_hiz_data(source_cache, codegen.displacement) ||
      material_graph_uses_hiz_data(source_cache, codegen.surface) ||
      material_graph_uses_hiz_data(source_cache, codegen.volume) ||
      material_graph_uses_hiz_data(source_cache, codegen.thickness) ||
      material_graph_uses_hiz_data(source_cache, codegen.npr) ||
      material_graph_uses_hiz_data(source_cache, codegen.filter) ||
      material_graph_uses_hiz_data(source_cache, codegen.composite))
  {
    return true;
  }
  if (codegen.depth_offset.has_value() &&
      material_graph_uses_hiz_data(source_cache, *codegen.depth_offset))
  {
    return true;
  }
  if (codegen.light_shader.has_value() &&
      material_graph_uses_hiz_data(source_cache, *codegen.light_shader))
  {
    return true;
  }
  for (const GPUGraphOutput &graph : codegen.filter_outputs) {
    if (material_graph_uses_hiz_data(source_cache, graph)) {
      return true;
    }
  }
  for (const GPUGraphOutput &graph : codegen.material_functions) {
    if (material_graph_uses_hiz_data(source_cache, graph)) {
      return true;
    }
  }
  return false;
}

static bool material_graph_serialized_contains(const GPUGraphOutput &graph,
                                               const StringRefNull needle)
{
  return graph.serialized.find(needle.c_str()) != std::string::npos;
}

/* Only elide work in graphs whose generated functions are known to be read-only.
 * In particular a custom function can have observable side effects before a discard. */
static bool surface_sources_allow_shadow_elision(const MaterialGeneratedSourceCache &source_cache,
                                                const GPUCodegenOutput &codegen,
                                                const bool uses_depth_offset)
{
  const auto safe_graph = [&](const GPUGraphOutput &graph) {
    return !material_graph_serialized_contains(graph, "node_shadow_raycast(") &&
           source_cache.graph_sources_shadow_independent(graph);
  };
  return safe_graph(codegen.surface) && safe_graph(codegen.thickness) &&
         safe_graph(codegen.displacement) && safe_graph(codegen.npr) &&
         (!uses_depth_offset || safe_graph(*codegen.depth_offset)) &&
         std::ranges::all_of(codegen.material_functions, safe_graph);
}

/* Only these materials may defer receiver collection until after the surface graph.
 * Native closure lighting runs after the graph, including for translucent materials. */
static bool forward_surface_graph_is_shadow_independent(
    const MaterialGeneratedSourceCache &source_cache,
    const GPUMaterial *material,
    const GPUCodegenOutput &codegen,
    const bool uses_depth_offset)
{
  const eGPUMaterialFlag light_access = GPU_MATFLAG_LIGHTING | GPU_MATFLAG_NPR_FOREACH_LIGHT |
                                        GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_SHADER_TO_RGBA |
                                        GPU_MATFLAG_GLSL_LIGHT_ACCESS | GPU_MATFLAG_GLSL_SHADOW_ACCESS |
                                        GPU_MATFLAG_SHADOW_OFFSET | GPU_MATFLAG_RAW_SHADOW_MAP;
  return !GPU_material_flag_get(material, light_access) &&
         !GPU_material_principled_npr_v2_has(material) &&
         surface_sources_allow_shadow_elision(source_cache, codegen, uses_depth_offset);
}

static bool material_graph_uses_render_info(const GPUGraphOutput &graph)
{
  return material_graph_serialized_contains(graph, "node_render_info(");
}

static bool material_codegen_uses_render_info(const GPUCodegenOutput &codegen)
{
  if (material_graph_uses_render_info(codegen.displacement) ||
      material_graph_uses_render_info(codegen.surface) ||
      material_graph_uses_render_info(codegen.volume) ||
      material_graph_uses_render_info(codegen.thickness) ||
      material_graph_uses_render_info(codegen.npr) ||
      material_graph_uses_render_info(codegen.filter) ||
      material_graph_uses_render_info(codegen.composite))
  {
    return true;
  }
  if (codegen.depth_offset.has_value() && material_graph_uses_render_info(*codegen.depth_offset)) {
    return true;
  }
  if (std::any_of(codegen.gbuffer.begin(), codegen.gbuffer.end(), material_graph_uses_render_info))
  {
    return true;
  }
  if (codegen.light_shader.has_value() && material_graph_uses_render_info(*codegen.light_shader)) {
    return true;
  }
  for (const GPUGraphOutput &graph : codegen.filter_outputs) {
    if (material_graph_uses_render_info(graph)) {
      return true;
    }
  }
  for (const GPUGraphOutput &graph : codegen.material_functions) {
    if (material_graph_uses_render_info(graph)) {
      return true;
    }
  }
  return false;
}

static bool material_depth_offset_graph_has_unsupported_dependencies(
    const MaterialGeneratedSourceCache &source_cache, const GPUGraphOutput &graph)
{
  return material_graph_serialized_contains(graph, "node_shader_to_rgba(") ||
         material_graph_serialized_contains(graph, "node_shader_info(") ||
         material_graph_serialized_contains(graph, "node_scene_color(") ||
         material_graph_serialized_contains(graph, "node_screenspace_info(") ||
         material_graph_serialized_contains(graph, "node_light_probe_color(") ||
         source_cache.graph_dependency_source_has_flags(
             graph, MaterialGeneratedSourceCache::CONTENT_AMBIENT_LIGHTING) ||
         material_graph_uses_light_shadow(source_cache, graph);
}

/* -------------------------------------------------------------------- */
/** \name Module
 *
 * \{ */

ShaderModule *ShaderModule::module_get()
{
  return &get_static_cache().get();
}

void ShaderModule::module_free()
{
  get_static_cache().release();
}

ShaderModule::ShaderModule()
{
  for (auto i : IndexRange(MAX_SHADER_TYPE)) {
    const char *name = static_shader_create_info_name_get(eShaderType(i));
#ifndef NDEBUG
    if (name == nullptr) {
      std::cerr << "EEVEE: Missing case for eShaderType(" << i
                << ") in static_shader_create_info_name_get().";
      BLI_assert(0);
    }
    const GPUShaderCreateInfo *create_info = GPU_shader_create_info_get(name);
    BLI_assert_msg(create_info != nullptr, "EEVEE: Missing create info for static shader.");
#endif
    shaders_[i] = StaticShader(name);
  }
}

ShaderModule::~ShaderModule()
{
  /* Cancel compilation to avoid asserts on exit at ShaderCompiler destructor. */

  /* Specializations first, to avoid releasing the base shader while the specialization compilation
   * is still in flight. */
  for (Vector<AsyncSpecializationHandle> &handles : specialization_handles_.values()) {
    for (AsyncSpecializationHandle &handle : handles) {
      if (handle) {
        GPU_shader_async_specialization_cancel(handle);
      }
    }
  }
  for (AsyncSpecializationHandle &handle : probe_pipeline_handles_.values()) {
    if (handle) {
      GPU_shader_async_specialization_cancel(handle);
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Static shaders
 *
 * \{ */

static std::shared_ptr<const gpu::shader::PipelineState> deferred_pipeline_state(eShaderType shader)
{
  using gpu::TextureTargetFormat;
  const bool is_planar_probe = shader == DEFERRED_PLANAR_EVAL;
  const bool is_sphere_probe = shader == DEFERRED_CAPTURE_EVAL;
  const DRWState state = (is_planar_probe || is_sphere_probe) ? deferred_probe_light_state :
                                                               deferred_light_state;
  auto pipeline = std::make_shared<gpu::shader::PipelineState>();
  pipeline->primitive(GPU_PRIM_TRIS)
      .viewports(1)
      .state(draw::to_write_mask(state),
             draw::to_blend(state),
             draw::to_face_cull_test(state),
             draw::to_depth_test(state),
             draw::to_stencil_test(state),
             draw::to_stencil_op(state),
             draw::to_provoking_vertex(state));
  if (is_planar_probe) {
    pipeline->depth_format(TextureTargetFormat::SFLOAT_32_DEPTH)
        .color_format(TextureTargetFormat::UFLOAT_11_11_10);
  }
  else {
    pipeline->depth_format(TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
        .stencil_format(TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
        .color_format(is_sphere_probe ? TextureTargetFormat::SFLOAT_32_32_32_32 :
                                        TextureTargetFormat::SFLOAT_16_16_16_16);
  }
  return pipeline;
}

ShaderGroups ShaderModule::static_shaders_load(const ShaderGroups request_bits,
                                               bool block_until_ready,
                                               bool use_hardware_rt_shadows)
{
  std::lock_guard lock(mutex_);

  ShaderGroups ready = ShaderGroups::NONE;
  auto request = [&](ShaderGroups bit, Span<eShaderType> shader_types) {
    if (request_bits & bit) {
      bool all_loaded = true;
      bool any_failed = false;
      for (eShaderType shader : shader_types) {
        if (!shaders_[shader].is_ready() && !block_until_ready) {
          shaders_[shader].ensure_compile_async();
          all_loaded = false;
          continue;
        }
        gpu::Shader *program = shaders_[shader].get();
        if (!program) {
          all_loaded = false;
          any_failed = true;
        }
        else if (ELEM(shader, DEFERRED_CAPTURE_EVAL, DEFERRED_PLANAR_EVAL) &&
                 GPU_backend_get_type() == GPU_BACKEND_VULKAN)
        {
          AsyncSpecializationHandle &handle = probe_pipeline_handles_.lookup_or_add_cb(
              {shader, use_hardware_rt_shadows}, [&]() {
                gpu::shader::SpecializationConstants constants =
                    GPU_shader_get_default_constant_state(program);
                const int hwrt_loc = GPU_shader_get_constant(program, "use_hardware_rt_shadows");
                if (hwrt_loc >= 0) {
                  constants.set_value(hwrt_loc, use_hardware_rt_shadows);
                }
                return GPU_shader_async_specialization(
                    {program, constants, deferred_pipeline_state(shader)});
              });
          all_loaded &= GPU_shader_async_specialization_is_ready(handle, block_until_ready);
        }
      }
      if (any_failed) {
        failed_shader_groups_ |= bit;
      }
      if (all_loaded) {
        ready |= bit;
      }
    }
  };

#define AS_SPAN(arr) Span<eShaderType>(arr, ARRAY_SIZE(arr))
  {
    /* These are the slowest shaders by far. Submitting them first make sure they overlap with
     * other shaders compilation. */
    const eShaderType shader_list[] = {
        DEFERRED_LIGHT_TRIPLE,
        DEFERRED_LIGHT_SINGLE,
        DEFERRED_LIGHT_DOUBLE,
        DEFERRED_COMBINE};
    request(DEFERRED_LIGHTING_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        DEFERRED_AOV_CLEAR,
        (GPU_stencil_export_support() ? DEFERRED_TILE_CLASSIFY : DEFERRED_TILE_CLASSIFY_FALLBACK)};
    request(DEFERRED_GBUFFER_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        OUTLINE_DETECT,
        OUTLINE_DETECT_CACHED,
        OUTLINE_DETECT_SCALED,
        OUTLINE_DETECT_SCALED_CACHED,
        OUTLINE_CLASSIFY,
        OUTLINE_DISPATCH,
        SCREEN_DISPLACE_SCATTER,
        SCREEN_DISPLACE_RESOLVE,
        OUTLINE_JFA_INIT,
        OUTLINE_JFA_INIT_PACKED,
        OUTLINE_FACTOR_BLUR,
        OUTLINE_FACTOR_BLUR_SCALED,
        OUTLINE_JFA_STEP,
        OUTLINE_JFA_STEP_PACKED,
        OUTLINE_JFA_STEP_VISIBLE,
        OUTLINE_JFA_STEP_VISIBLE_PACKED,
        OUTLINE_RESOLVE,
        OUTLINE_RESOLVE_PACKED,
        OUTLINE_RESOLVE_SCALED,
        OUTLINE_RESOLVE_SCALED_PACKED,
        OUTLINE_UPSAMPLE};
    request(OUTLINE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {AMBIENT_OCCLUSION_PASS};
    request(AMBIENT_OCCLUSION_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {RENDERPASS_CLEAR, FILM_COPY, FILM_COMP_LINEAR};
    request(FILM_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {FILM_COMP, FILM_FRAG};
    request(FILM_RASTER_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {FILM_COMP_PANORAMIC, FILM_COMP_LINEAR_PANORAMIC};
    request(FILM_PANORAMIC_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {FILM_PRE_FX_CAPTURE,
                                       FILM_CRYPTOMATTE_POST,
                                       FILM_PASS_CONVERT_COMBINED,
                                       FILM_PASS_CONVERT_COMBINED_32,
                                       FILM_PASS_CONVERT_DEPTH,
                                       FILM_PASS_CONVERT_VALUE,
                                       FILM_PASS_CONVERT_COLOR,
                                       FILM_PASS_CONVERT_CRYPTOMATTE,
                                       NATIVE_POSTFX_OUTPUT_EXTRACT,
                                       NATIVE_POSTFX_OUTPUT_PACK_COLOR,
                                       NATIVE_POSTFX_OUTPUT_PACK_VALUE};
    request(FILM_RENDER_PASS_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {RENDER_TEXTURE_EXTRACT_RGBA16F,
                                       RENDER_TEXTURE_EXTRACT_RGBA32F,
                                       RENDER_TEXTURE_EXTRACT_R16F,
                                       RENDER_TEXTURE_EXTRACT_R32F,
                                       RENDER_TEXTURE_EXPORT_COLOR,
                                       RENDER_TEXTURE_EXPORT_VALUE};
    request(RENDER_TEXTURE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {DLSS5_COLOR_CONVERT,
                                       DLSS5_HDR_RECONSTRUCT,
                                       DLSS5_DEPTH_CONVERT,
                                       DLSS5_VELOCITY_CONVERT,
                                       DLSS_SR_PREPARE};
    request(DLSS5_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        FILTER_GRAPH_INPUT_COPY, FILTER_GRAPH_IMAGE_IMPORT, FILTER_GRAPH_RESOLVE,
        FILTER_GRAPH_OBJECT_MASK, FILTER_GRAPH_SDF_SEED, FILTER_GRAPH_SDF_FLOOD,
        FILTER_GRAPH_EXTEND, FILTER_GRAPH_SDF_DISTANCE, FILTER_GRAPH_VECTOR};
    request(FILTER_GRAPH_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {DEFERRED_CAPTURE_EVAL};
    request(DEFERRED_CAPTURE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {DEFERRED_PLANAR_EVAL};
    request(DEFERRED_PLANAR_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {DOF_BOKEH_LUT,
                                       DOF_DOWNSAMPLE,
                                       DOF_FILTER,
                                       DOF_GATHER_BACKGROUND_LUT,
                                       DOF_GATHER_BACKGROUND,
                                       DOF_GATHER_FOREGROUND_LUT,
                                       DOF_GATHER_FOREGROUND,
                                       DOF_GATHER_HOLE_FILL,
                                       DOF_REDUCE,
                                       DOF_RESOLVE_LUT,
                                       DOF_RESOLVE,
                                       DOF_SCATTER,
                                       DOF_SETUP,
                                       DOF_STABILIZE,
                                       DOF_TILES_DILATE_MINABS,
                                       DOF_TILES_DILATE_MINMAX,
                                       DOF_TILES_FLATTEN};
    request(DEPTH_OF_FIELD_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {HIZ_UPDATE, HIZ_UPDATE_LAYER};
    request(HIZ_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        FAST_GI_DENOISE, FAST_GI_RESOLVE, FAST_GI_SCAN, FAST_GI_SETUP, FAST_GI_TEMPORAL};
    request(FAST_GI_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {LIGHT_CULLING_SELECT,
                                       LIGHT_CULLING_SORT,
                                       LIGHT_CULLING_TILE,
                                       LIGHT_CULLING_ZBIN,
                                       LIGHT_SHAPE_DISPLAY,
                                       LIGHT_SHADOW_SETUP};
    request(LIGHT_CULLING_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        LIGHTPROBE_IRRADIANCE_BOUNDS, LIGHTPROBE_IRRADIANCE_OFFSET, LIGHTPROBE_IRRADIANCE_RAY};
    request(IRRADIANCE_BAKE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {MOTION_BLUR_GATHER,
                                       MOTION_BLUR_TILE_DILATE,
                                       MOTION_BLUR_TILE_FLATTEN_RGBA,
                                       MOTION_BLUR_TILE_FLATTEN_RG};
    request(MOTION_BLUR_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {RAY_DENOISE_BILATERAL,
                                       RAY_DENOISE_SPATIAL,
                                       RAY_DENOISE_TEMPORAL,
                                       RAY_GENERATE,
                                       RAY_TILE_CLASSIFY,
                                       RAY_TILE_COMPACT,
                                       RAY_TRACE_FALLBACK,
                                       RAY_TRACE_PLANAR,
                                       RAY_TRACE_SCREEN};
    request(RAYTRACING_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        RAY_FORWARD_RECEIVERS,
        RAY_MATERIAL_SHADOW_COPY,
        RAY_RECEIVER_MASK};
    request(HARDWARE_SHADOW_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {VOLUME_SCATTER_WITH_HWRT};
    request(VOLUME_HWRT_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SPHERE_PROBE_CONVOLVE,
                                       SPHERE_PROBE_IRRADIANCE,
                                       SPHERE_PROBE_REMAP,
                                       SPHERE_PROBE_SELECT,
                                       SPHERE_PROBE_SUNLIGHT};
    request(SPHERE_PROBE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {LIGHTPROBE_IRRADIANCE_WORLD, LIGHTPROBE_IRRADIANCE_LOAD};
    request(VOLUME_PROBE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SHADOW_CLIPMAP_CLEAR,
                                       SHADOW_PAGE_ALLOCATE,
                                       SHADOW_PAGE_CLEAR,
                                       SHADOW_PAGE_DEFRAG,
                                       SHADOW_PAGE_FREE,
                                       SHADOW_PAGE_MASK,
                                       SHADOW_PAGE_DILATE,
                                       SHADOW_TILEMAP_AMEND,
                                       SHADOW_TILEMAP_BOUNDS,
                                       SHADOW_TILEMAP_BOUNDS_STABILIZE,
                                       SHADOW_TILEMAP_FINALIZE,
                                       SHADOW_TILEMAP_RENDERMAP,
                                       SHADOW_TILEMAP_INIT,
                                       SHADOW_TILEMAP_TAG_UPDATE,
                                       SHADOW_TILEMAP_TAG_UPDATE_PROPAGATE,
                                       SHADOW_TILEMAP_TAG_USAGE_BOUNDS,
                                       SHADOW_TILEMAP_TAG_USAGE_OPAQUE,
                                       SHADOW_TILEMAP_TAG_USAGE_TRANSPARENT,
                                       SHADOW_VIEW_VISIBILITY};
    request(SHADOW_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SHADOW_MASK_FILTER, SHADOW_MASK_FILTER_LAYERED};
    request(SHADOW_FILTER_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SHADOW_NODE_CACHE_RESOLVE,
                                       SHADOW_NODE_CACHE_RESOLVE_CLASSIFIED};
    request(NODE_SHADOW_CACHE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SHADOW_MOMENT_SAT};
    request(SHADOW_MOMENT_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {
        PATHTRACING_COMPOSITE, PATHTRACING_GBUF_UNPACK, PATHTRACING_SHARC_RESOLVE};
    request(PATH_TRACING_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {PATHTRACING_TAA};
    request(SEQUENCE_TAA_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {PATHTRACING_CAUSTICS,
                                       PATHTRACING_COMPONENTS,
                                       PATHTRACING_NEEAT_RESOLVE,
                                       PATHTRACING_LIGHT_SHADERS,
                                       PATHTRACING_VALIDATION,
                                       PATHTRACING_WORLD};
    request(PATH_TRACING_EXTRA_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SUBSURFACE_CONVOLVE, SUBSURFACE_SETUP};
    request(SUBSURFACE_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SURFEL_CLUSTER_BUILD,
                                       SURFEL_LIGHT,
                                       SURFEL_LIST_BUILD,
                                       SURFEL_LIST_SORT,
                                       SHADOW_TILEMAP_TAG_USAGE_SURFELS,
                                       SURFEL_RAY};
    request(SURFEL_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {VERTEX_COPY};
    request(VERTEX_COPY_SHADERS, AS_SPAN(shader_list));
  }
  {
    const eShaderType shader_list[] = {SHADOW_TILEMAP_TAG_USAGE_VOLUME,
                                       VOLUME_DIFFUSION_SEED,
                                       VOLUME_DIFFUSION_FILTER,
                                       VOLUME_INTEGRATION,
                                       VOLUME_OCCUPANCY_CONVERT,
                                       VOLUME_RESOLVE,
                                       VOLUME_SCATTER,
                                       VOLUME_SCATTER_FILTER,
                                       VOLUME_SCATTER_WITH_LIGHTS};
    request(VOLUME_EVAL_SHADERS, AS_SPAN(shader_list));
  }
#undef AS_SPAN
  return ready;
}

bool ShaderModule::static_shaders_has_failed(const ShaderGroups request_bits)
{
  std::lock_guard lock(mutex_);
  return bool(failed_shader_groups_ & request_bits);
}

bool ShaderModule::request_specializations(bool block_until_ready,
                                           int closure_count,
                                           bool has_transmission,
                                           int render_buffers_shadow_id,
                                           int shadow_ray_count,
                                           int shadow_ray_step_count,
                                           bool use_split_indirect,
                                           bool use_lightprobe_eval,
                                           bool use_hardware_rt_shadows)
{
  BLI_assert(closure_count >= 1 && closure_count <= 3);
  std::lock_guard lock(mutex_);
  const auto key = [&](bool use_transmission) {
    return SpecializationsKey(render_buffers_shadow_id,
                              shadow_ray_count,
                              shadow_ray_step_count,
                              use_split_indirect,
                              use_lightprobe_eval,
                              use_hardware_rt_shadows,
                              use_transmission);
  };

  /* Each layer draws a prefix of the single/double/triple variants. Grow each prefix only
   * when needed, including when a later sync replaces a fallback material. */
  const IndexRange variants(1 + int(has_transmission));
  std::shared_ptr<const gpu::shader::PipelineState> pipeline;
  for (const int variant : variants) {
    const bool use_transmission = variant != 0;
    auto &handles = specialization_handles_.lookup_or_add_default(key(use_transmission));
    while (handles.size() < closure_count) {
      gpu::Shader *shader = static_shader_get(eShaderType(DEFERRED_LIGHT_SINGLE + handles.size()));
      if (!shader) {
        return false;
      }
      if (!pipeline && GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
        pipeline = deferred_pipeline_state(DEFERRED_LIGHT_SINGLE);
      }
      ShaderSpecialization specialization{shader, GPU_shader_get_default_constant_state(shader),
                                          pipeline};
      auto set_value = [&](const char *name, auto value) {
        specialization.constants.set_value(GPU_shader_get_constant(shader, name), value);
      };
      set_value("render_pass_shadow_id", render_buffers_shadow_id);
      set_value("use_split_indirect", use_split_indirect);
      set_value("use_lightprobe_eval", use_lightprobe_eval);
      set_value("use_transmission", use_transmission);
      set_value("use_hardware_rt_shadows", use_hardware_rt_shadows);
      set_value("shadow_ray_count", shadow_ray_count);
      set_value("shadow_ray_step_count", shadow_ray_step_count);
      handles.append(GPU_shader_async_specialization(specialization));
    }
  }

  /* Queue the whole layer before waiting. Other views may have requested a longer prefix. */
  bool is_ready = true;
  for (const int variant : variants) {
    auto &handles = specialization_handles_.lookup(key(variant != 0));
    for (AsyncSpecializationHandle &handle : handles.as_mutable_span().take_front(closure_count)) {
      is_ready &= GPU_shader_async_specialization_is_ready(handle, block_until_ready);
    }
  }

  return is_ready;
}

const char *ShaderModule::static_shader_create_info_name_get(eShaderType shader_type)
{
  switch (shader_type) {
    case AMBIENT_OCCLUSION_PASS:
      return "eevee_ambient_occlusion_pass";
    case BAKE_LIGHT_SHADER_SURFACE:
      return "eevee_bake_light_shader_surface_mesh";
    case FILM_COPY:
      return "eevee_film_copy_frag";
    case FILM_COMP:
      return "eevee_film_comp";
    case FILM_COMP_LINEAR:
      return "eevee_film_comp_linear";
    case FILM_PRE_FX_CAPTURE:
      return "eevee_film_pre_fx_capture";
    case FILM_COMP_PANORAMIC:
      return "eevee_film_comp_panoramic";
    case FILM_COMP_LINEAR_PANORAMIC:
      return "eevee_film_comp_linear_panoramic";
    case FILM_CRYPTOMATTE_POST:
      return "eevee_film_cryptomatte_post";
    case FILM_FRAG:
      return "eevee_film_frag";
    case FILM_PASS_CONVERT_COMBINED:
      return "eevee_film_pass_convert_combined";
    case FILM_PASS_CONVERT_COMBINED_32:
      return "eevee_film_pass_convert_combined_32";
    case FILM_PASS_CONVERT_DEPTH:
      return "eevee_film_pass_convert_depth";
    case FILM_PASS_CONVERT_VALUE:
      return "eevee_film_pass_convert_value";
    case FILM_PASS_CONVERT_COLOR:
      return "eevee_film_pass_convert_color";
    case FILM_PASS_CONVERT_CRYPTOMATTE:
      return "eevee_film_pass_convert_cryptomatte";
    case DLSS5_COLOR_CONVERT:
      return "eevee_dlss5_color_convert";
    case DLSS_SR_PREPARE:
      return "eevee_dlss_sr_prepare";
    case DLSS5_HDR_RECONSTRUCT:
      return "eevee_dlss5_hdr_reconstruct";
    case DLSS5_DEPTH_CONVERT:
      return "eevee_dlss5_depth_convert";
    case DLSS5_VELOCITY_CONVERT:
      return "eevee_dlss5_velocity_convert";
    case FILTER_GRAPH_OBJECT_MASK:
      return "eevee_filter_object_mask";
    case FILTER_GRAPH_SDF_SEED:
      return "eevee_filter_sdf_seed";
    case FILTER_GRAPH_SDF_FLOOD:
      return "compositor_jump_flooding";
    case FILTER_GRAPH_EXTEND:
      return "eevee_filter_extend";
    case FILTER_GRAPH_SDF_DISTANCE:
      return "eevee_filter_sdf_distance";
    case FILTER_GRAPH_IMAGE_IMPORT:
      return "eevee_filter_graph_image_import";
    case FILTER_GRAPH_INPUT_COPY:
      return "eevee_filter_graph_input_copy";
    case FILTER_GRAPH_VECTOR:
      return "eevee_filter_graph_vector";
    case FILTER_GRAPH_RESOLVE:
      return "eevee_filter_graph_resolve";
    case GEOMETRY_LINES_ACCUMULATE:
      return "eevee_geometry_lines_accumulate";
    case GEOMETRY_LINES_COMPOSITE:
      return "eevee_geometry_lines_composite";
    case GEOMETRY_LINES_DRAW:
      return "eevee_geometry_lines_draw";
    case GEOMETRY_LINES_DRAW_SAMPLES:
      return "eevee_geometry_lines_draw_samples";
    case GEOMETRY_LINES_EXPAND:
      return "eevee_geometry_lines_expand";
    case GEOMETRY_LINES_MASK_RESOLVE:
      return "eevee_geometry_lines_mask_resolve";
    case GEOMETRY_LINES_MASK_RESOLVE_SAMPLES:
      return "eevee_geometry_lines_mask_resolve_samples";
    case GEOMETRY_LINES_PRESENT:
      return "eevee_geometry_lines_present";
    case DEFERRED_COMBINE:
      return "eevee_deferred_combine";
    case DEFERRED_LIGHT_SINGLE:
      return "eevee_deferred_light_single";
    case DEFERRED_LIGHT_DOUBLE:
      return "eevee_deferred_light_double";
    case DEFERRED_LIGHT_TRIPLE:
      return "eevee_deferred_light_triple";
    case OUTLINE_DETECT:
      return "eevee_outline_detect";
    case OUTLINE_DETECT_CACHED:
      return "eevee_outline_detect_cached";
    case OUTLINE_DETECT_SCALED:
      return "eevee_outline_detect_scaled";
    case OUTLINE_DETECT_SCALED_CACHED:
      return "eevee_outline_detect_scaled_cached";
    case OUTLINE_CLASSIFY:
      return "eevee_outline_classify";
    case OUTLINE_DISPATCH:
      return "eevee_outline_dispatch";
    case SCREEN_DISPLACE_SCATTER:
      return "eevee_screen_displace_scatter";
    case SCREEN_DISPLACE_RESOLVE:
      return "eevee_screen_displace_resolve";
    case OUTLINE_JFA_INIT:
      return "eevee_outline_jfa_init";
    case OUTLINE_JFA_INIT_PACKED:
      return "eevee_outline_jfa_init_packed";
    case OUTLINE_FACTOR_BLUR:
      return "eevee_outline_factor_blur";
    case OUTLINE_FACTOR_BLUR_SCALED:
      return "eevee_outline_factor_blur_scaled";
    case OUTLINE_JFA_STEP:
      return "eevee_outline_jfa_step";
    case OUTLINE_JFA_STEP_PACKED:
      return "eevee_outline_jfa_step_packed";
    case OUTLINE_JFA_STEP_VISIBLE:
      return "eevee_outline_jfa_step_visible";
    case OUTLINE_JFA_STEP_VISIBLE_PACKED:
      return "eevee_outline_jfa_step_visible_packed";
    case OUTLINE_RESOLVE:
      return "eevee_outline_resolve";
    case OUTLINE_RESOLVE_PACKED:
      return "eevee_outline_resolve_packed";
    case OUTLINE_RESOLVE_SCALED:
      return "eevee_outline_resolve_scaled";
    case OUTLINE_RESOLVE_SCALED_PACKED:
      return "eevee_outline_resolve_scaled_packed";
    case OUTLINE_UPSAMPLE:
      return "eevee_outline_upsample";
    case DEFERRED_AOV_CLEAR:
      return "eevee_deferred_aov_clear";
    case DEFERRED_CAPTURE_EVAL:
      return "eevee_deferred_sphere_eval";
    case DEFERRED_PLANAR_EVAL:
      return "eevee_deferred_planar_eval";
    case DEFERRED_THICKNESS_AMEND:
      return "eevee_deferred_thickness_amend";
    case DEFERRED_TILE_CLASSIFY:
      return "eevee_deferred_tile_classify";
    case STENCIL_VALUE_VISUALIZE:
      return "eevee_stencil_value_visualize";
    case DEFERRED_TILE_CLASSIFY_FALLBACK:
      return "eevee_deferred_tile_classify_fallback";
    case STENCIL_SNAPSHOT_VISUALIZE:
      return "eevee_stencil_snapshot_visualize";
    case HIZ_DEBUG:
      return "eevee_hiz_debug";
    case HIZ_UPDATE:
      return "eevee_hiz_update";
    case HIZ_UPDATE_LAYER:
      return "eevee_hiz_update_layer";
    case FAST_GI_DENOISE:
      return "eevee_fast_gi_denoise";
    case FAST_GI_TEMPORAL:
      return "eevee_fast_gi_temporal";
    case FAST_GI_RESOLVE:
      return "eevee_fast_gi_resolve";
    case FAST_GI_SCAN:
      return "eevee_fast_gi_scan";
    case FAST_GI_SETUP:
      return "eevee_fast_gi_setup";
    case LOOKDEV_COPY_WORLD:
      return "eevee_lookdev_copy_world";
    case LOOKDEV_DISPLAY:
      return "eevee_lookdev_display";
    case MOTION_BLUR_GATHER:
      return "eevee_motion_blur_gather";
    case MOTION_BLUR_TILE_DILATE:
      return "eevee_motion_blur_tiles_dilate";
    case MOTION_BLUR_TILE_FLATTEN_RGBA:
      return "eevee_motion_blur_tiles_flatten_rgba";
    case MOTION_BLUR_TILE_FLATTEN_RG:
      return "eevee_motion_blur_tiles_flatten_rg";
    case NATIVE_POSTFX_OUTPUT_EXTRACT:
      return "eevee_native_postfx_output_extract";
    case NATIVE_POSTFX_OUTPUT_PACK_COLOR:
      return "eevee_native_postfx_output_pack_color";
    case NATIVE_POSTFX_OUTPUT_PACK_VALUE:
      return "eevee_native_postfx_output_pack_value";
    case DEBUG_SURFELS:
      return "eevee_debug_surfels";
    case DEBUG_IRRADIANCE_GRID:
      return "eevee_debug_irradiance_grid";
    case DEBUG_GBUFFER:
      return "eevee_debug_gbuffer";
    case DISPLAY_PROBE_VOLUME:
      return "eevee_display_lightprobe_volume";
    case DISPLAY_PROBE_SPHERE:
      return "eevee_display_lightprobe_sphere";
    case DISPLAY_PROBE_PLANAR:
      return "eevee_display_lightprobe_planar";
    case DOF_BOKEH_LUT:
      return "eevee_depth_of_field_bokeh_lut";
    case DOF_DOWNSAMPLE:
      return "eevee_depth_of_field_downsample";
    case DOF_FILTER:
      return "eevee_depth_of_field_filter";
    case DOF_GATHER_FOREGROUND_LUT:
      return "eevee_depth_of_field_gather_foreground_lut";
    case DOF_GATHER_FOREGROUND:
      return "eevee_depth_of_field_gather_foreground_no_lut";
    case DOF_GATHER_BACKGROUND_LUT:
      return "eevee_depth_of_field_gather_background_lut";
    case DOF_GATHER_BACKGROUND:
      return "eevee_depth_of_field_gather_background_no_lut";
    case DOF_GATHER_HOLE_FILL:
      return "eevee_depth_of_field_hole_fill";
    case DOF_REDUCE:
      return "eevee_depth_of_field_reduce";
    case DOF_RESOLVE:
      return "eevee_depth_of_field_resolve_no_lut";
    case DOF_RESOLVE_LUT:
      return "eevee_depth_of_field_resolve_lut";
    case DOF_SETUP:
      return "eevee_depth_of_field_setup";
    case DOF_SCATTER:
      return "eevee_depth_of_field_scatter";
    case DOF_STABILIZE:
      return "eevee_depth_of_field_stabilize";
    case DOF_TILES_DILATE_MINABS:
      return "eevee_depth_of_field_tiles_dilate_minabs";
    case DOF_TILES_DILATE_MINMAX:
      return "eevee_depth_of_field_tiles_dilate_minmax";
    case DOF_TILES_FLATTEN:
      return "eevee_depth_of_field_tiles_flatten";
    case LIGHT_CULLING_DEBUG:
      return "eevee_light_culling_debug";
    case LIGHT_CULLING_SELECT:
      return "eevee_light_culling_cull";
    case LIGHT_CULLING_SORT:
      return "eevee_light_culling_sort";
    case LIGHT_CULLING_TILE:
      return "eevee_light_culling_tile";
    case LIGHT_CULLING_ZBIN:
      return "eevee_light_culling_zbin";
    case LIGHT_SHAPE_DISPLAY:
      return "eevee_light_shape_display";
    case LIGHT_SHADOW_SETUP:
      return "eevee_light_shadow_setup";
    case RAY_DENOISE_SPATIAL:
      return "eevee_raytracing_denoise_spatial";
    case RAY_DENOISE_TEMPORAL:
      return "eevee_raytracing_denoise_temporal";
    case RAY_DENOISE_BILATERAL:
      return "eevee_raytracing_denoise_bilateral";
    case RAY_GENERATE:
      return "eevee_ray_generate";
    case RAY_TRACE_FALLBACK:
      return "eevee_ray_trace_fallback";
    case RAY_TRACE_PLANAR:
      return "eevee_ray_trace_planar";
    case RAY_TRACE_SCREEN:
      return "eevee_ray_trace_screen";
    case RAY_TILE_CLASSIFY:
      return "eevee_ray_tile_classify";
    case RAY_TILE_COMPACT:
      return "eevee_ray_tile_compact";
    case RAY_FORWARD_RECEIVERS:
      return "eevee_ray_forward_receivers";
    case RAY_MATERIAL_SHADOW_COPY:
      return "eevee_ray_material_shadow_copy";
    case RAY_RECEIVER_MASK:
      return "eevee_ray_receiver_mask";
    case RENDERPASS_CLEAR:
      return "eevee_renderpass_clear";
    case STENCIL_SNAPSHOT:
      return "eevee_stencil_snapshot";
    case RENDER_TEXTURE_EXTRACT_RGBA16F:
      return "eevee_render_texture_extract_rgba16f";
    case RENDER_TEXTURE_EXTRACT_RGBA32F:
      return "eevee_render_texture_extract_rgba32f";
    case RENDER_TEXTURE_EXTRACT_R16F:
      return "eevee_render_texture_extract_r16f";
    case RENDER_TEXTURE_EXTRACT_R32F:
      return "eevee_render_texture_extract_r32f";
    case RENDER_TEXTURE_EXPORT_COLOR:
      return "eevee_render_texture_export_color";
    case RENDER_TEXTURE_EXPORT_VALUE:
      return "eevee_render_texture_export_value";
    case LIGHTPROBE_IRRADIANCE_BOUNDS:
      return "eevee_lightprobe_volume_bounds";
    case LIGHTPROBE_IRRADIANCE_OFFSET:
      return "eevee_lightprobe_volume_offset";
    case LIGHTPROBE_IRRADIANCE_RAY:
      return "eevee_lightprobe_volume_ray";
    case LIGHTPROBE_IRRADIANCE_LOAD:
      return "eevee_lightprobe_volume_load";
    case LIGHTPROBE_IRRADIANCE_WORLD:
      return "eevee_lightprobe_volume_world";
    case SPHERE_PROBE_CONVOLVE:
      return "eevee_lightprobe_sphere_convolve";
    case SPHERE_PROBE_REMAP:
      return "eevee_lightprobe_sphere_remap";
    case SPHERE_PROBE_IRRADIANCE:
      return "eevee_lightprobe_sphere_irradiance";
    case SPHERE_PROBE_SELECT:
      return "eevee_lightprobe_sphere_select";
    case SPHERE_PROBE_SUNLIGHT:
      return "eevee_lightprobe_sphere_sunlight";
    case SHADOW_CLIPMAP_CLEAR:
      return "eevee_shadow_tilemap_bounds_init";
    case SHADOW_DEBUG:
      return "eevee_shadow_debug";
    case SHADOW_NODE_CACHE_RESOLVE:
      return "eevee_shadow_node_cache_resolve";
    case SHADOW_NODE_CACHE_RESOLVE_CLASSIFIED:
      return "eevee_shadow_node_cache_resolve_classified";
    case SHADOW_MASK_FILTER:
      return "eevee_shadow_mask_filter";
    case SHADOW_MASK_FILTER_LAYERED:
      return "eevee_shadow_mask_filter_layered";
    case SHADOW_PAGE_ALLOCATE:
      return "eevee_shadow_page_allocate";
    case SHADOW_MOMENT_SAT:
      return "eevee_shadow_moment_sat";
    case SHADOW_PAGE_CLEAR:
      return "eevee_shadow_page_clear";
    case SHADOW_PAGE_DEFRAG:
      return "eevee_shadow_page_defrag";
    case SHADOW_PAGE_FREE:
      return "eevee_shadow_page_free";
    case SHADOW_PAGE_MASK:
      return "eevee_shadow_page_mask";
    case SHADOW_PAGE_DILATE:
      return "eevee_shadow_page_dilate";
    case SHADOW_TILEMAP_AMEND:
      return "eevee_shadow_tilemap_amend";
    case SHADOW_TILEMAP_BOUNDS:
      return "eevee_shadow_tilemap_bounds";
    case SHADOW_TILEMAP_BOUNDS_STABILIZE:
      return "eevee_shadow_tilemap_bounds_stabilize";
    case SHADOW_TILEMAP_FINALIZE:
      return "eevee_shadow_tilemap_finalize";
    case SHADOW_TILEMAP_RENDERMAP:
      return "eevee_shadow_tilemap_rendermap";
    case SHADOW_TILEMAP_INIT:
      return "eevee_shadow_tilemap_init";
    case SHADOW_TILEMAP_TAG_UPDATE:
      return "eevee_shadow_tag_update";
    case SHADOW_TILEMAP_TAG_USAGE_BOUNDS:
      return "eevee_shadow_tag_usage_bounds";
    case SHADOW_TILEMAP_TAG_UPDATE_PROPAGATE:
      return "eevee_shadow_tag_update_propagate";
    case SHADOW_TILEMAP_TAG_USAGE_OPAQUE:
      return "eevee_shadow_tag_usage_opaque";
    case SHADOW_TILEMAP_TAG_USAGE_SURFELS:
      return "eevee_shadow_tag_usage_surfels";
    case SHADOW_TILEMAP_TAG_USAGE_TRANSPARENT:
      return "eevee_shadow_tag_usage_transparent";
    case SHADOW_TILEMAP_TAG_USAGE_VOLUME:
      return "eevee_shadow_tag_usage_volume";
    case SHADOW_VIEW_VISIBILITY:
      return "eevee_shadow_view_visibility";
    case PATHTRACING_CAUSTICS:
      return "eevee_pathtracing_caustics";
    case PATHTRACING_COMPOSITE:
      return "eevee_pathtracing_composite";
    case PATHTRACING_COMPONENTS:
      return "eevee_pathtracing_components";
    case PATHTRACING_GBUF_UNPACK:
      return "eevee_pathtracing_gbuf_unpack";
    case PATHTRACING_NEEAT_RESOLVE:
      return "eevee_pathtracing_neeat_resolve";
    case PATHTRACING_SHARC_RESOLVE:
      return "eevee_pathtracing_sharc_resolve";
    case PATHTRACING_LIGHT_SHADERS:
      return "eevee_pathtracing_light_shaders";
    case PATHTRACING_TAA:
      return "eevee_pathtracing_taa";
    case PATHTRACING_VALIDATION:
      return "eevee_pathtracing_validation";
    case PATHTRACING_WORLD:
      return "eevee_pathtracing_world";
    case SUBSURFACE_CONVOLVE:
      return "eevee_subsurface_convolve";
    case SUBSURFACE_SETUP:
      return "eevee_subsurface_setup";
    case SURFEL_CLUSTER_BUILD:
      return "eevee_surfel_cluster_build";
    case SURFEL_LIGHT:
      return "eevee_surfel_light";
    case SURFEL_LIST_BUILD:
      return "eevee_surfel_list_build";
    case SURFEL_LIST_FLATTEN:
      return "eevee_surfel_list_flatten";
    case SURFEL_LIST_PREFIX:
      return "eevee_surfel_list_prefix";
    case SURFEL_LIST_PREPARE:
      return "eevee_surfel_list_prepare";
    case SURFEL_LIST_SORT:
      return "eevee_surfel_list_sort";
    case SURFEL_RAY:
      return "eevee_surfel_ray";
    case TRANSPARENCY_RESOLVE:
      return "eevee_forward_resolve";
    case VERTEX_COPY:
      return "eevee_vertex_copy";
    case VOLUME_DIFFUSION_SEED:
      return "eevee_volume_diffusion_seed";
    case VOLUME_DIFFUSION_FILTER:
      return "eevee_volume_diffusion_filter";
    case VOLUME_INTEGRATION:
      return "eevee_volume_integration";
    case VOLUME_OCCUPANCY_CONVERT:
      return "eevee_volume_occupancy_convert";
    case VOLUME_RESOLVE:
      return "eevee_volume_resolve";
    case NPR_LAYER_VOLUME:
      return "eevee_volume_layer_resolve";
    case NPR_PREPARE:
      return "eevee_npr_prepare";
    case NPR_PREPARE_VALUE:
      return "eevee_npr_prepare_value";
    case NPR_PREPARE_VECTOR:
      return "eevee_npr_prepare_vector";
    case NPR_REGION_MASK:
      return "eevee_npr_region_mask";
    case NPR_TILES:
      return "eevee_npr_tiles";
    case NPR_LOCAL_IMAGE:
      return "eevee_npr_local_image";
    case VOLUME_SCATTER:
      return "eevee_volume_scatter";
    case VOLUME_SCATTER_FILTER:
      return "eevee_volume_scatter_filter";
    case VOLUME_SCATTER_WITH_LIGHTS:
      return "eevee_volume_scatter_with_lights";
    case VOLUME_SCATTER_WITH_HWRT:
      return "eevee_volume_scatter_with_hwrt";
    /* To avoid compiler warning about missing case. */
    case MAX_SHADER_TYPE:
      return "";
  }
  return "";
}

gpu::Shader *ShaderModule::static_shader_get(eShaderType shader_type)
{
  return shaders_[shader_type].get();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name GPU Materials
 *
 * \{ */

/* Helper class to get free sampler slots for materials. */
class SlotAllocator {
  /* Material textures must avoid all sampler slots reserved by ShaderCreateInfos, including NPR
   * fixed slots above GPU_max_textures() used by filter and shadow resources. */
  uint64_t available_samplers_ = ~uint64_t(0u);
  /* Dynamic material samplers are counted separately from engine-reserved binding slots. */
  int requested_material_samplers_ = 0;
  bool sampler_overflow_ = false;

  uint32_t available_vertex_id_ = ~uint32_t(0u);
  uint32_t available_storage_slots_ = ~uint32_t(0u);
  bool storage_overflow_ = false;
  bool vertex_id_overflow_ = false;

  Set<std::string> visited_infos;

  void reserve_slots_recursive(const gpu::shader::ShaderCreateInfo &info,
                               const Span<gpu::shader::CompilationConstant> constants,
                               const gpu::shader::ShaderCreateInfo::Conditions &info_conditions,
                               bool is_gpumat_info = true)
  {
    using namespace blender::gpu::shader;
    /* The same info can be included with different conditions. */
    if (!info_conditions.is_empty() && info_conditions.evaluate(constants) == false) {
      return;
    }

    if (!visited_infos.add_overwrite(info.name_)) {
      /* Avoid infinite recursion or visiting an info more than once. */
      return;
    }

    auto is_used = [&](const ShaderCreateInfo::Resource &res) {
      ShaderCreateInfo::Conditions conditions = res.conditions;
      conditions.extend(info_conditions);
      return conditions.evaluate(constants);
    };

    for (const ShaderCreateInfo::VertIn &vert_in : info.vertex_inputs_) {
      available_vertex_id_ &= ~(uint32_t(1) << vert_in.index);
    }
    for (const ShaderCreateInfo::Resource &res : info.pass_resources_) {
      if (res.bind_type == ShaderCreateInfo::Resource::STORAGE_BUFFER && is_used(res)) {
        available_storage_slots_ &= ~(uint32_t(1) << res.slot);
      }
      if (res.bind_type == ShaderCreateInfo::Resource::SAMPLER && is_used(res)) {
        reserve_sampler_slot(res.slot);
      }
    }
    for (const ShaderCreateInfo::Resource &res : info.geometry_resources_) {
      if (res.bind_type == ShaderCreateInfo::Resource::STORAGE_BUFFER && is_used(res)) {
        available_storage_slots_ &= ~(uint32_t(1) << res.slot);
      }
      if (res.bind_type == ShaderCreateInfo::Resource::SAMPLER && is_used(res)) {
        reserve_sampler_slot(res.slot);
      }
    }
    for (const ShaderCreateInfo::Resource &res : info.batch_resources_) {
      if (res.bind_type == ShaderCreateInfo::Resource::STORAGE_BUFFER && is_used(res)) {
        available_storage_slots_ &= ~(uint32_t(1) << res.slot);
      }
    }
    if (!is_gpumat_info) {
      /* Don't assign slots for material textures until all the internal engine slots are reserved,
       * they may overlap with our internal slots. */
      for (const ShaderCreateInfo::Resource &res : info.batch_resources_) {
        if (res.bind_type == ShaderCreateInfo::Resource::SAMPLER && is_used(res)) {
          reserve_sampler_slot(res.slot);
        }
      }
    }

    for (const auto &additional_info : info.additional_infos_) {
      const ShaderCreateInfo &other_info = *reinterpret_cast<const ShaderCreateInfo *>(
          GPU_shader_create_info_get(additional_info.name.c_str()));

      ShaderCreateInfo::Conditions conditions = additional_info.conditions;
      /* Combine the condition on the current info onto its additional infos. */
      conditions.extend(info_conditions);

      /** WATCH: Recursive. */
      reserve_slots_recursive(other_info, constants, conditions, false);
    }
  }

 public:
  int get_next_storage()
  {
    /* Pass submission binds this independently of material resources. */
    available_storage_slots_ &= ~(uint32_t(1) << DRW_RESOURCE_ID_SLOT);
    if (available_storage_slots_ == 0) {
      storage_overflow_ = true;
      return -1;
    }
    return bitscan_forward_clear_uint(&available_storage_slots_);
  }

  bool storage_overflow() const
  {
    return storage_overflow_;
  }

  void reserve_slots(const gpu::shader::ShaderCreateInfo &info,
                     const Span<gpu::shader::CompilationConstant> constants)
  {
    reserve_slots_recursive(info, constants, {});
  }

  void reserve_slots(const gpu::shader::ShaderCreateInfo &info)
  {
    visited_infos.clear();
    reserve_slots_recursive(info, info.compilation_constants_, {});
  }

  void assign_material_samplers(gpu::shader::ShaderCreateInfo &info)
  {
    reserve_slots(info);
    for (auto &resource : info.batch_resources_) {
      if (resource.bind_type == gpu::shader::ShaderCreateInfo::Resource::BindType::SAMPLER) {
        /* Assign non overlapping slots for material textures. */
        resource.slot = get_next_sampler();
      }
    }
  }

  void reserve_sampler_slot(int slot)
  {
    reserve_sampler(slot);
  }

  bool sampler_overflow() const
  {
    return sampler_overflow_;
  }

  int requested_sampler_count() const
  {
    return requested_material_samplers_;
  }

  bool vertex_id_overflow() const
  {
    return vertex_id_overflow_;
  }

  int get_next_sampler()
  {
    requested_material_samplers_++;
    if (requested_material_samplers_ > GPU_max_textures() || available_samplers_ == 0) {
      /* Should result in compilation failure. */
      sampler_overflow_ = true;
      return -1;
    }

    int next_sampler = bitscan_forward_clear_uint64(&available_samplers_);
    return next_sampler;
  }

  void reserve_sampler_range(const int slot_first, const int slot_last)
  {
    if (slot_first < 0 || slot_last < slot_first) {
      return;
    }
    for (int slot = slot_first; slot <= slot_last; slot++) {
      if (slot < 64) {
        available_samplers_ &= ~(uint64_t(1) << slot);
      }
    }
  }

  void reserve_sampler(const int slot)
  {
    if (slot >= 0 && slot < 64) {
      available_samplers_ &= ~(uint64_t(1) << slot);
    }
  }

  void set_vertex_input(int index)
  {
    uint32_t bit = uint32_t(1) << index;
    if ((available_vertex_id_ & bit) == 0) {
      /* Should result in compilation failure. */
      vertex_id_overflow_ = true;
    }
    available_vertex_id_ &= ~bit;
  }
};

static bool create_info_contains_additional_info(const gpu::shader::ShaderCreateInfo &info,
                                                 const StringRefNull create_info_name,
                                                 Set<StringRefNull> &visited_infos,
                                                 Span<gpu::shader::CompilationConstant> constants)
{
  using namespace blender::gpu::shader;

  for (const ShaderCreateInfo::AdditionalInfo &additional_info : info.additional_infos_) {
    if (!additional_info.conditions.evaluate(constants)) {
      continue;
    }
    if (additional_info.name == create_info_name) {
      return true;
    }
    if (!visited_infos.add(additional_info.name)) {
      continue;
    }
    const ShaderCreateInfo *nested_info = reinterpret_cast<const ShaderCreateInfo *>(
        GPU_shader_create_info_get(additional_info.name.c_str()));
    if (nested_info != nullptr && create_info_contains_additional_info(
                                      *nested_info, create_info_name, visited_infos, constants))
    {
      return true;
    }
  }
  return false;
}

static bool create_info_contains_additional_info(const gpu::shader::ShaderCreateInfo &info,
                                                 const StringRefNull create_info_name)
{
  Set<StringRefNull> visited_infos;
  return create_info_contains_additional_info(
      info, create_info_name, visited_infos, info.compilation_constants_);
}

static void add_create_info_and_reserve(gpu::shader::ShaderCreateInfo &info,
                                        SlotAllocator &slots,
                                        StringRefNull create_info_name)
{
  using namespace blender::gpu::shader;

  if (create_info_name.is_empty()) {
    return;
  }

  const ShaderCreateInfo *create_info = reinterpret_cast<const ShaderCreateInfo *>(
      GPU_shader_create_info_get(create_info_name.c_str()));
  if (!create_info_contains_additional_info(info, create_info_name)) {
    info.additional_info(create_info_name);
  }
  slots.reserve_slots(*create_info, info.compilation_constants_);
}

static void reserve_deferred_npr_pass_samplers(SlotAllocator &slots)
{
  /* Keep this in sync with DeferredLayerBase::npr_pass_sync(). These pass-level bindings can
   * collide with material image textures even when the active material create-info does not
   * declare the corresponding sampler. */
  slots.reserve_sampler(RBUFS_UTILITY_TEX_SLOT);
  slots.reserve_sampler(HIZ_TEX_SLOT);
  slots.reserve_sampler(SHADOW_TILEMAPS_TEX_SLOT);
  slots.reserve_sampler(SHADOW_ATLAS_TEX_SLOT);
  slots.reserve_sampler(VOLUME_PROBE_TEX_SLOT);
  slots.reserve_sampler(SPHERE_PROBE_TEX_SLOT);
  slots.reserve_sampler(OBJECT_ID_TEX_SLOT);
  slots.reserve_sampler(PREPASS_NORMAL_TEX_SLOT);
  slots.reserve_sampler_range(GBUF_CLOSURE_TEX_SLOT, GBUF_HEADER_TEX_SLOT);
  slots.reserve_sampler(NPR_RADIANCE_TEX_SLOT);
  slots.reserve_sampler_range(DIRECT_RADIANCE_NPR_TX_SLOT_1, DIRECT_RADIANCE_NPR_TX_SLOT_1 + 2);
  slots.reserve_sampler_range(INDIRECT_RADIANCE_NPR_TX_SLOT_1,
                              INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 2);
  slots.reserve_sampler(PT_NPR_COMPONENTS_TEX_SLOT);
  slots.reserve_sampler(VOLUME_SCATTERING_TEX_SLOT);
  slots.reserve_sampler(VOLUME_TRANSMITTANCE_TEX_SLOT);
  slots.reserve_sampler(BACK_HIZ_TX_SLOT);
  slots.reserve_sampler(BACK_RADIANCE_TX_SLOT);
  slots.reserve_sampler_range(RENDER_TEXTURE_COLOR_TX_SLOT_0, RENDER_TEXTURE_HISTORY_TX_SLOT_3);
  slots.reserve_sampler(LIGHT_SHADER_NPR_TEX_SLOT);
  slots.reserve_sampler(SCENE_SHADOW_TEX_SLOT);
  slots.reserve_sampler(SHADOW_CASTER_ATLAS_TEX_SLOT);
}

static int material_texture_reserved_slot_last(const eMaterialPipeline pipeline_type,
                                               const eMaterialGeometry geometry_type)
{
  if (pipeline_type == MAT_PIPE_FILTER) {
    return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_FILTER;
  }
  if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
    return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_NPR;
  }
  if (geometry_type == MAT_GEOM_WORLD) {
    if (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) {
      return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_WORLD_VOLUME;
    }
    return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_WORLD;
  }

  switch (pipeline_type) {
    case MAT_PIPE_DEFERRED:
      return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_HYBRID;
    case MAT_PIPE_FORWARD:
      return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_FORWARD;
    case MAT_PIPE_BAKE_COLOR:
      return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_BAKE;
    case MAT_PIPE_DECAL:
    case MAT_PIPE_MESH_DECAL:
    case MAT_PIPE_ORTHO_DECAL:
      return PREPASS_NORMAL_TEX_SLOT;
    case MAT_PIPE_OUTLINE_FREESTYLE:
      return OUTLINE_INFO_TEX_SLOT;
    case MAT_PIPE_HARDWARE_SHELL_GEOMETRY:
    case MAT_PIPE_PT_SURFACE:
    case MAT_PIPE_PREPASS_FORWARD_VELOCITY:
    case MAT_PIPE_PREPASS_DEFERRED_VELOCITY:
    case MAT_PIPE_PREPASS_OVERLAP:
    case MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH:
    case MAT_PIPE_PREPASS_FORWARD:
    case MAT_PIPE_PREPASS_DEFERRED:
    case MAT_PIPE_PREPASS_PLANAR:
    case MAT_PIPE_SHADOW:
    case MAT_PIPE_VOLUME_OCCUPANCY:
    case MAT_PIPE_VOLUME_MATERIAL:
    case MAT_PIPE_CAPTURE:
      return MATERIAL_TEXTURE_RESERVED_SLOT_LAST_NO_EVAL;
    case MAT_PIPE_FILTER:
    case MAT_PIPE_DEFERRED_NPR:
    case MAT_PIPE_WORLD_SURFACE_SKY:
      break;
  }
  return -1;
}

static SlotAllocator add_pipeline_create_info(gpu::shader::ShaderCreateInfo &info,
                                              eMaterialPipeline pipeline_type,
                                              eMaterialGeometry geometry_type,
                                              const bool use_shader_to_rgba,
                                              const bool has_depth_offset,
                                              const bool use_lightprobe_data,
                                              const bool use_lighting_nodes,
                                              const bool use_ao_node,
                                              const bool use_raycast,
                                              const bool use_additional_data,
                                              const bool npr_tiles)
{
  using namespace blender::gpu::shader;
  using gpu::shader::Type;

  const bool is_hybrid = pipeline_type == MAT_PIPE_DEFERRED &&
                         (use_shader_to_rgba || use_lighting_nodes);

  /* NPR snippets also consume these tags in legacy GLSL helpers. */
  if (geometry_type == MAT_GEOM_WORLD) {
    info.define("MAT_GEOM_WORLD");
  }
  if (geometry_type == MAT_GEOM_WORLD_SURFACE) {
    info.define("MAT_GBUFFER_WORLD_SURFACE");
  }
  if (pipeline_type == MAT_PIPE_WORLD_SURFACE_SKY) {
    info.define("MAT_GBUFFER_WORLD_SKY");
  }
  if (pipeline_type == MAT_PIPE_SHADOW) {
    info.define("MAT_SHADOW");
  }
  if (pipeline_type == MAT_PIPE_CAPTURE) {
    info.define("MAT_CAPTURE");
  }
  if (ELEM(pipeline_type, MAT_PIPE_BAKE_COLOR, MAT_PIPE_PT_SURFACE)) {
    info.define("MAT_BAKE_COLOR");
  }
  if (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) {
    info.define("MAT_VOLUME");
  }
  if (ELEM(pipeline_type,
           MAT_PIPE_PREPASS_FORWARD_VELOCITY,
           MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
           MAT_PIPE_PREPASS_FORWARD,
           MAT_PIPE_PREPASS_DEFERRED,
           MAT_PIPE_PREPASS_PLANAR,
           MAT_PIPE_PREPASS_OVERLAP,
           MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH))
  {
    info.define("MAT_DEPTH");
  }

  info.compilation_constant(Type::bool_t, "is_mesh", geometry_type == MAT_GEOM_MESH);
  info.compilation_constant(Type::bool_t, "is_curves", geometry_type == MAT_GEOM_CURVES);
  info.compilation_constant(Type::bool_t, "is_pointcloud", geometry_type == MAT_GEOM_POINTCLOUD);
  info.compilation_constant(Type::bool_t, "is_gsplat", geometry_type == MAT_GEOM_GSPLAT);
  info.compilation_constant(Type::bool_t, "is_world", geometry_type == MAT_GEOM_WORLD);

  info.compilation_constant(Type::bool_t, "is_volume_object", geometry_type == MAT_GEOM_VOLUME);

  info.compilation_constant(
      Type::bool_t, "is_volume_pipe", pipeline_type == MAT_PIPE_VOLUME_MATERIAL);
  info.compilation_constant(Type::bool_t, "is_shadow_pipe", pipeline_type == MAT_PIPE_SHADOW);
  info.compilation_constant(Type::bool_t, "is_capture_pipe", pipeline_type == MAT_PIPE_CAPTURE);
  if (pipeline_type == MAT_PIPE_SHADOW) {
    info.compilation_constant(Type::bool_t, "use_multi_viewport", GPU_multi_viewport_support());
  }
  info.compilation_constant(
      Type::bool_t, "is_occupancy_pipe", pipeline_type == MAT_PIPE_VOLUME_OCCUPANCY);
  info.compilation_constant(
      Type::bool_t, "use_clip_plane", pipeline_type == MAT_PIPE_PREPASS_PLANAR);
  info.compilation_constant(Type::bool_t, "use_ambient_occlusion", use_ao_node);
  info.compilation_constant(Type::bool_t,
                            "use_forward_lighting",
                            ELEM(pipeline_type, MAT_PIPE_FORWARD, MAT_PIPE_BAKE_COLOR) ||
                                ((pipeline_type == MAT_PIPE_DEFERRED) && use_shader_to_rgba));
  info.compilation_constant(Type::bool_t, "use_raycast", use_raycast);
  info.compilation_constant(Type::bool_t, "use_lightprobe_data", use_lightprobe_data);
  info.compilation_constant(Type::bool_t, "use_additional_data", use_additional_data);

  StringRefNull pipeline_info_name;
  /* Pipeline Info. */
  switch (geometry_type) {
    case MAT_GEOM_WORLD:
      info.compilation_constant(Type::bool_t, "use_velocity", false);
      switch (pipeline_type) {
        case MAT_PIPE_VOLUME_MATERIAL:
          pipeline_info_name = "eevee_surf_volume_infos_";
          info.name_ += "_world_volume";
          info.compilation_constant(Type::bool_t, "is_homogenous", false); /* TODO? */
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_volume.bsl.hh");
          info.fragment_function("eevee_surf_volume");
          break;
        case MAT_PIPE_FILTER:
          pipeline_info_name = "eevee_filter_material_infos_";
          info.fragment_source("eevee_filter_material.bsl.hh");
          info.fragment_function("eevee_filter_material");
          info.name_ += "_world_filter";
          break;
        default:
          pipeline_info_name = "eevee_surf_world_infos_";
          info.name_ += "_world";
          info.define("closure_to_rgba", "closure_to_rgba_world");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_world.bsl.hh");
          info.fragment_function("eevee_surf_world");
          break;
      }
      break;
    default:
      switch (pipeline_type) {
        case MAT_PIPE_OUTLINE_FREESTYLE:
          pipeline_info_name = "eevee_outline_freestyle_infos_";
          info.name_ += "_outline_freestyle";
          info.define("closure_to_rgba", "closure_to_rgba_depth");
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.fragment_source("eevee_outline_freestyle.bsl.hh");
          info.fragment_function("eevee_outline_freestyle");
          break;
        case MAT_PIPE_PREPASS_FORWARD_VELOCITY:
        case MAT_PIPE_PREPASS_DEFERRED_VELOCITY:
          pipeline_info_name = (has_depth_offset ? "eevee_surf_depth_offsetTtrue_infos_" :
                                                   "eevee_surf_depthTtrue_infos_");
          info.name_ += "_depth_velocity";
          info.compilation_constant(Type::bool_t, "use_velocity", true);
          info.define("closure_to_rgba", "closure_to_rgba_depth");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_depth.bsl.hh");
          info.fragment_function(
              (has_depth_offset ? "eevee_surf_depth_offsetTtrue" : "eevee_surf_depthTtrue"));
          break;
        case MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH:
          pipeline_info_name = (has_depth_offset ? "eevee_surf_depth_offsetTfalse_infos_" :
                                                   "eevee_surf_depthTfalse_infos_");
          info.name_ += "_outline_shell_self_depth";
          info.compilation_constant(gpu::shader::Type::bool_t, "use_velocity", false);
          info.define("closure_to_rgba", "closure_to_rgba_depth");
          info.fragment_source("eevee_surf_depth.bsl.hh");
          info.fragment_function(
              (has_depth_offset ? "eevee_surf_depth_offsetTfalse" : "eevee_surf_depthTfalse"));
          break;
        case MAT_PIPE_PREPASS_OVERLAP:
          pipeline_info_name = (has_depth_offset ? "eevee_surf_depth_offsetTfalse_infos_" :
                                                   "eevee_surf_depthTfalse_infos_");
          info.name_ += "_outline_occlusion_depth";
          info.define("MAT_OUTLINE_OCCLUSION");
          info.compilation_constant(gpu::shader::Type::bool_t, "use_velocity", false);
          info.define("closure_to_rgba", "closure_to_rgba_depth");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_depth.bsl.hh");
          info.fragment_function(
              (has_depth_offset ? "eevee_surf_depth_offsetTfalse" : "eevee_surf_depthTfalse"));
          break;
        case MAT_PIPE_PREPASS_FORWARD:
        case MAT_PIPE_PREPASS_DEFERRED:
          pipeline_info_name = (has_depth_offset ? "eevee_surf_depth_offsetTfalse_infos_" :
                                                   "eevee_surf_depthTfalse_infos_");
          info.name_ += "_depth";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.define("closure_to_rgba", "closure_to_rgba_depth");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_depth.bsl.hh");
          info.fragment_function(
              (has_depth_offset ? "eevee_surf_depth_offsetTfalse" : "eevee_surf_depthTfalse"));
          break;
        case MAT_PIPE_PREPASS_PLANAR:
          pipeline_info_name = (has_depth_offset ? "eevee_surf_depth_offsetTfalse_infos_" :
                                                   "eevee_surf_depthTfalse_infos_");
          info.name_ += "_depth_clip";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.define("closure_to_rgba", "closure_to_rgba_depth");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_depth.bsl.hh");
          info.fragment_function(
              (has_depth_offset ? "eevee_surf_depth_offsetTfalse" : "eevee_surf_depthTfalse"));
          break;
        case MAT_PIPE_SHADOW:
          pipeline_info_name = "eevee_surf_shadow_infos_";
          info.name_ += "_shadow";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.define("DRW_VIEW_LEN", STRINGIFY(SHADOW_VIEW_MAX));
          info.define("closure_to_rgba", "closure_to_rgba_shadow");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_shadow.bsl.hh");
          info.fragment_function("eevee_surf_shadow");
          break;
        case MAT_PIPE_VOLUME_OCCUPANCY:
          pipeline_info_name = "eevee_surf_occupancy_infos_";
          info.name_ += "_occupancy";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_occupancy.bsl.hh");
          info.fragment_function("eevee_surf_occupancy");
          break;
        case MAT_PIPE_VOLUME_MATERIAL:
          pipeline_info_name = "eevee_surf_volume_infos_";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.compilation_constant(Type::bool_t, "is_homogenous", false); /* TODO? */
          info.name_ += "_volume";
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_volume.bsl.hh");
          info.fragment_function("eevee_surf_volume");
          break;
        case MAT_PIPE_CAPTURE:
          pipeline_info_name = "eevee_surf_capture_infos_";
          info.name_ += "_capture";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.define("closure_to_rgba", "closure_to_rgba_capture");
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_capture.bsl.hh");
          info.fragment_function("eevee_surf_capture");
          break;
        case MAT_PIPE_BAKE_COLOR:
          pipeline_info_name = "eevee_surf_bake_color_infos_";
          info.name_ += "_bake_color";
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", use_lighting_nodes);
          info.fragment_source("eevee_surf_bake_color.bsl.hh");
          info.fragment_function("eevee_surf_bake_color");
          break;
        case MAT_PIPE_ORTHO_DECAL:
        case MAT_PIPE_MESH_DECAL: {
          const bool ortho = pipeline_type == MAT_PIPE_ORTHO_DECAL;
          pipeline_info_name = ortho ? "eevee_surf_ortho_decal_infos_" :
                                       "eevee_surf_mesh_decal_infos_";
          info.name_ += ortho ? "_ortho_decal" : "_mesh_decal";
          info.define("MAT_MESH_DECAL");
          if (ortho) {
            info.define("MAT_ORTHO_DECAL");
          }
          else {
            info.additional_info("eevee_MeshDecalInstances");
          }
          if (GPU_fragment_shader_interlock_support()) {
            info.fragment_interlock_fn_ = "eevee_composite_mesh_decal";
          }
          else {
            info.define("MAT_MESH_DECAL_SERIAL");
          }
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.fragment_source("eevee_surf_decal.bsl.hh");
          info.fragment_function(ortho ? "eevee_surf_ortho_decal" : "eevee_surf_mesh_decal");
          break;
        }
        case MAT_PIPE_DECAL:
          pipeline_info_name = "eevee_surf_decal_infos_";
          info.name_ += "_decal";
          info.define("MAT_DECAL");
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
          info.fragment_source("eevee_surf_decal.bsl.hh");
          info.fragment_function("eevee_surf_decal");
          break;
        case MAT_PIPE_PT_SURFACE:
          pipeline_info_name = "eevee_surf_pt_surface_infos_";
          info.name_ += "_pt_surface";
          info.compilation_constant(gpu::shader::Type::bool_t, "use_velocity", false);
          info.fragment_source("eevee_surf_hit_eval.bsl.hh");
          info.fragment_function("eevee_surf_pt_surface");
          break;
        case MAT_PIPE_DEFERRED:
          info.define("MAT_DEFERRED");
          if (is_hybrid) {
            pipeline_info_name = has_depth_offset ? "eevee_surf_hybrid_depth_offset_infos_" :
                                                    "eevee_surf_hybrid_infos_";
            if (use_shader_to_rgba) {
              info.define("closure_to_rgba", "closure_to_rgba_hybrid");
            }
            info.name_ += "_deferred_hybrid";
            info.compilation_constant(Type::bool_t, "use_velocity", false);
            info.compilation_constant(Type::bool_t, "use_lighting_nodes", use_lighting_nodes);
            /* Until every vertex shader are ported, we need to bridge the gap here by defining the
             * pipeline. */
            info.fragment_source("eevee_surf_hybrid.bsl.hh");
            info.fragment_function(has_depth_offset ? "eevee_surf_hybrid_depth_offset" :
                                                      "eevee_surf_hybrid");
          }
          else {
            info.name_ += "_deferred";
            info.compilation_constant(Type::bool_t, "use_velocity", false);
            info.compilation_constant(Type::bool_t, "use_lighting_nodes", false);
            /* Until every vertex shader are ported, we need to bridge the gap here by defining the
             * pipeline. */
            info.fragment_source("eevee_surf_deferred.bsl.hh");
            /* Probe resources are selected by use_lightprobe_data in KernelGlobals. */
            pipeline_info_name = has_depth_offset ? "eevee_surf_deferred_depth_offset_infos_" :
                                                    "eevee_surf_deferred_infos_";
            info.fragment_function(has_depth_offset ? "eevee_surf_deferred_depth_offset" :
                                                      "eevee_surf_deferred");
          }
          break;
        case MAT_PIPE_DEFERRED_NPR:
          pipeline_info_name = has_depth_offset ? "eevee_surf_npr_depth_offset_infos_" :
                                                  "eevee_surf_npr_infos_";
          info.fragment_source("eevee_surf_npr.bsl.hh");
          info.fragment_function(has_depth_offset ? "eevee_surf_npr_depth_offset" :
                                                    "eevee_surf_npr");
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          if (has_depth_offset) {
            info.depth_write(gpu::shader::DepthWrite::ANY);
          }
          info.name_ += "_deferred_npr";
          break;
        case MAT_PIPE_FORWARD:
          pipeline_info_name = has_depth_offset ? "eevee_surf_forward_depth_offset_infos_" :
                                                  "eevee_surf_forward_infos_";
          info.define("MAT_FORWARD");
          info.define("closure_to_rgba", "closure_to_rgba_forward");
          info.compilation_constant(Type::bool_t, "use_velocity", false);
          info.compilation_constant(
              gpu::shader::Type::bool_t, "use_lighting_nodes", use_lighting_nodes);
          info.name_ += "_forward";
          /* Until every vertex shader are ported, we need to bridge the gap here by defining the
           * pipeline. */
          info.fragment_source("eevee_surf_forward.bsl.hh");
          info.fragment_function(has_depth_offset ? "eevee_surf_forward_depth_offset" :
                                                    "eevee_surf_forward");
          break;
        default:
          BLI_assert_unreachable();
          break;
      }
      break;
  }

  /* Geometry Info. */
  StringRefNull geometry_info_name;
  switch (geometry_type) {
    case MAT_GEOM_WORLD:
    case MAT_GEOM_WORLD_SURFACE:
      geometry_info_name = npr_tiles ? "eevee_geom_npr_tiles_infos_" : "eevee_geom_world_infos_";
      info.name_ += "_world";
      /* Until every vertex shader are ported, we need to bridge the gap here by defining the
       * pipeline. */
      info.vertex_source("eevee_geom_world.bsl.hh");
      info.vertex_function(npr_tiles ? "eevee_geom_npr_tiles" : "eevee_geom_world");
      break;
    case MAT_GEOM_CURVES:
      geometry_info_name = "eevee_geom_curves_infos_";
      info.name_ += "_curves";
      /* Until every vertex shader are ported, we need to bridge the gap here by defining the
       * pipeline. */
      info.vertex_source("eevee_geom_curves.bsl.hh");
      info.vertex_function("eevee_geom_curves");
      break;
    case MAT_GEOM_GSPLAT:
      geometry_info_name = "eevee_geom_gsplat_infos_";
      info.name_ += "_gsplat";
      /* Until every vertex shader are ported, we need to bridge the gap here by defining the
       * pipeline. */
      info.vertex_source("eevee_geom_gsplat.bsl.hh");
      info.vertex_function("eevee_geom_gsplat");
      break;
    case MAT_GEOM_MESH:
      if (pipeline_type == MAT_PIPE_DECAL) {
        geometry_info_name = "eevee_geom_decal_infos_";
        info.vertex_source("eevee_geom_decal.bsl.hh");
        info.vertex_function("eevee_geom_decal");
      }
      else if (pipeline_type == MAT_PIPE_ORTHO_DECAL) {
        geometry_info_name = "eevee_geom_ortho_decal_infos_";
        info.define("MAT_GEOM_MESH");
        info.vertex_source("eevee_geom_ortho_decal.bsl.hh");
        info.vertex_function("eevee_geom_ortho_decal");
      }
      else if (pipeline_type == MAT_PIPE_PT_SURFACE) {
        geometry_info_name = "eevee_geom_pt_surface_infos_";
        info.name_ += "_hit_mesh";
        info.vertex_source("eevee_geom_hit_eval.bsl.hh");
        info.vertex_function("eevee_geom_pt_surface");
      }
      else if (pipeline_type == MAT_PIPE_BAKE_COLOR) {
        geometry_info_name = "eevee_geom_bake_mesh_infos_";
        info.name_ += "_bake_mesh";
        info.define("MAT_GEOM_MESH");
        info.vertex_source("eevee_geom_bake_mesh.bsl.hh");
        info.vertex_function("eevee_geom_bake_mesh");
      }
      else {
        geometry_info_name = "eevee_geom_mesh_infos_";
        info.name_ += "_mesh";
        info.define("MAT_GEOM_MESH");
        /* Until every vertex shader are ported, we need to bridge the gap here by defining the
         * pipeline. */
        info.vertex_source("eevee_geom_mesh.bsl.hh");
        info.vertex_function("eevee_geom_mesh");
      }
      break;
    case MAT_GEOM_MESH_TESS:
      geometry_info_name = "eevee_geom_mesh_tess_infos_";
      info.name_ += "_mesh_tess";
      info.define("MAT_GEOM_MESH");
      info.vertex_source("eevee_geom_mesh_tess.bsl.hh");
      info.vertex_function("eevee_geom_mesh_tess");
      break;
    case MAT_GEOM_POINTCLOUD:
      geometry_info_name = "eevee_geom_pointcloud_infos_";
      info.name_ += "_pointcloud";
      /* Until every vertex shader are ported, we need to bridge the gap here by defining the
       * pipeline. */
      info.vertex_source("eevee_geom_pointcloud.bsl.hh");
      info.vertex_function("eevee_geom_pointcloud");
      break;
    case MAT_GEOM_VOLUME:
      geometry_info_name = "eevee_geom_volume_infos_";
      info.name_ += "_volume";
      /* Until every vertex shader are ported, we need to bridge the gap here by defining the
       * pipeline. */
      info.vertex_source("eevee_geom_volume.bsl.hh");
      info.vertex_function("eevee_geom_volume");
      break;
  }

  SlotAllocator available_slots;
  info.compilation_constant(gpu::shader::Type::bool_t,
                            "use_aov_output",
                            ELEM(pipeline_type,
                                 MAT_PIPE_DEFERRED,
                                 MAT_PIPE_DEFERRED_NPR,
                                 MAT_PIPE_FORWARD));

  if (!pipeline_info_name.is_empty()) {
    add_create_info_and_reserve(info, available_slots, pipeline_info_name);
  }
  if (!geometry_info_name.is_empty()) {
    add_create_info_and_reserve(info, available_slots, geometry_info_name);
  }
  if (pipeline_type == MAT_PIPE_PT_SURFACE && geometry_type == MAT_GEOM_MESH) {
    add_create_info_and_reserve(info, available_slots, "eevee_geom_hit_mesh");
  }
  available_slots.reserve_slots(info);

  if (ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD) &&
      !ELEM(geometry_type, MAT_GEOM_WORLD, MAT_GEOM_VOLUME))
  {
    /* While only needed for the AO node, we always bind the hiz globally for these pipelines.
     * To ensure no user textures will reuse the slot binding, we add the info unconditionally. */
    available_slots.reserve_sampler_slot(HIZ_TEX_SLOT);
  }
  if (is_hybrid) {
    /* WORKAROUND(fclem): These resources are bound once per hybrid sub-pass rather than per
     * material, so their slots must not be reused by material textures, even for materials that
     * don't use them. */
    available_slots.reserve_sampler_slot(HIZ_PREVIOUS_LAYER_TEX_SLOT);
    available_slots.reserve_sampler_slot(RADIANCE_PREVIOUS_LAYER_TEX_SLOT);
  }

  return available_slots;
}

gpu::TextureFormat ShaderModule::npr_image_format(int format)
{
  using nodes::npr::ImageFormat;
  switch (ImageFormat(format)) {
    case ImageFormat::Value:
      return gpu::TextureFormat::SFLOAT_16;
    case ImageFormat::Vector2D:
      return gpu::TextureFormat::SFLOAT_16_16;
    case ImageFormat::Vector3D:
    case ImageFormat::Color:
      return RenderBuffers::color_format;
  }
  BLI_assert_unreachable();
  return RenderBuffers::color_format;
}

struct NPRShaderOptions {
  enum class Geometry { Surface, SurfaceAndCapture, CaptureOnly };
  Geometry geometry = Geometry::Surface;
  gpu::TextureFormat output_format = RenderBuffers::color_format;
  int extra_inputs = 0;
  Span<int> region_queries;
  bool raw_data = false;
};

void ShaderModule::material_create_info_amend(GPUMaterial *gpumat,
                                              GPUCodegenOutput *codegen_,
                                              const NPRShaderOptions &npr,
                                              bool allow_hardware_shadows)
{
  using namespace blender::gpu::shader;

  uint64_t shader_uuid = GPU_material_uuid_get(gpumat);
  const bool use_lighting_nodes = GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHTING);
  eMaterialPipeline pipeline_type;
  eMaterialGeometry geometry_type;
  eMaterialDisplacement displacement_type;
  eMaterialThickness thickness_type;
  eMaterialProbe probe_capture;
  bool transparent_shadows;
  bool use_outline;
  bool uuid_depth_offset_affect_lighting;
  bool outline_shell;
  material_type_from_shader_uuid(shader_uuid,
                                 pipeline_type,
                                 geometry_type,
                                 displacement_type,
                                 thickness_type,
                                 probe_capture,
                                 transparent_shadows,
                                 use_outline,
                                 uuid_depth_offset_affect_lighting,
                                 outline_shell);
  UNUSED_VARS(uuid_depth_offset_affect_lighting);

  const bool capture_shell = pipeline_type == MAT_PIPE_HARDWARE_SHELL_GEOMETRY;
  if (capture_shell) {
    pipeline_type = MAT_PIPE_PREPASS_DEFERRED;
  }
  /* Match the extra-key offset in shader_uuid_from_material_type(). */
  const bool stencil_writer_surface = pipeline_type == MAT_PIPE_PREPASS_DEFERRED &&
                                      geometry_type_has_surface(geometry_type) &&
                                      ((shader_uuid >> MAT_UUID_STENCIL_BIT) & 1u) != 0;

  GPUCodegenOutput &codegen = *codegen_;
  const bool world_surface = geometry_type == MAT_GEOM_WORLD_SURFACE;
  const bool gbuffer_sky = pipeline_type == MAT_PIPE_WORLD_SURFACE_SKY;
  const bool gbuffer_color = !codegen.gbuffer[GPU_GBUFFER_COLOR].empty();
  const bool gbuffer_depth = !codegen.gbuffer[GPU_GBUFFER_DEPTH].empty();
  const bool gbuffer_normal = !codegen.gbuffer[GPU_GBUFFER_NORMAL].empty();
  const bool gbuffer_coverage = !codegen.gbuffer[GPU_GBUFFER_COVERAGE].empty();
  const bool external_add = !codegen.gbuffer[GPU_GBUFFER_EXTERNAL_ADD].empty();
  const bool external_mix = !codegen.gbuffer[GPU_GBUFFER_EXTERNAL_MIX].empty();
  const bool evaluate_external = (external_add || external_mix) &&
                                 (pipeline_type == MAT_PIPE_DEFERRED_NPR || gbuffer_sky);
  const bool evaluate_unlit = gbuffer_color && (pipeline_type == MAT_PIPE_DEFERRED || gbuffer_sky);
  const bool evaluate_gbuffer_color = evaluate_unlit || evaluate_external;
  const bool evaluate_gbuffer_auxiliary = evaluate_unlit && !gbuffer_sky;
  const bool emit_surface_dependencies = !gbuffer_color || evaluate_gbuffer_auxiliary;
  const auto external_channel = external_add ? GPU_GBUFFER_EXTERNAL_ADD : GPU_GBUFFER_EXTERNAL_MIX;
  const GPUGraphOutput &color_graph = codegen.gbuffer[evaluate_external ? external_channel :
                                                                         GPU_GBUFFER_COLOR];
  ShaderCreateInfo &info = *reinterpret_cast<ShaderCreateInfo *>(codegen.create_info);
  info.compilation_constant(gpu::shader::Type::bool_t, "write_hardware_shell_vertices", capture_shell);
  auto &codegen_info = *reinterpret_cast<GPUCodegenCreateInfo *>(codegen.create_info);
  const bool is_hit_eval_mesh = (pipeline_type == MAT_PIPE_PT_SURFACE) &&
                                geometry_type == MAT_GEOM_MESH;
  /* Ray hits and projected mesh decals both reconstruct corner attributes in the fragment. */
  const bool fetch_triangle = is_hit_eval_mesh || pipeline_type == MAT_PIPE_ORTHO_DECAL;
  Map<std::string, int> hit_eval_attr_slots;
  Map<std::string, std::string> hit_eval_attr_symbols;
  bool use_shader_to_rgba = emit_surface_dependencies &&
                            material_graph_serialized_contains(codegen.surface,
                                                               "node_shader_to_rgba(");
  if (evaluate_gbuffer_color) {
    use_shader_to_rgba |= material_graph_serialized_contains(color_graph, "node_shader_to_rgba(");
  }
  if (GPU_material_surface_diffusion_has(gpumat)) {
    /* The diffusion input is serialized as a scoped function, not in the root surface graph.
     * Its Shader to RGB still needs hybrid lighting rather than the deferred dummy evaluator. */
    for (const GPUGraphOutput &graph : codegen.material_functions) {
      use_shader_to_rgba |= material_graph_serialized_contains(graph, "node_shader_to_rgba(");
    }
  }

  /* Material generated sources can use arbitrary per-material names, while the GPU dependency
   * resolver only knows startup-registered files. Inline the referenced generated blocks here and
   * keep only real library files in the dependency list. */
  const MaterialGeneratedSourceCache source_cache(gpumat);
  for (const GPUMaterialGeneratedSource *generated_source : source_cache.sources()) {
    info.generated_sources.append(
        {generated_source->filename, generated_source->dependencies, generated_source->content});
  }

  /* The existing ObjectAttribute SSBO is shared by ordinary attributes and referenced objects. */
  const bool uses_uniform_attributes = GPU_material_uniform_attributes(gpumat) != nullptr;
  const bool uses_referenced_object_data = GPU_material_uses_referenced_object_data(gpumat);
  if (uses_uniform_attributes || uses_referenced_object_data ||
      GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHT_ATTRIBUTE))
  {
    info.additional_info("draw_Attributes");
    info.additional_info("draw_Infos");
  }

  /* WORKAROUND: Remove the old object attribute UBO when ordinary attributes are used. */
  if (uses_uniform_attributes || GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHT_ATTRIBUTE)) {

    /* Search and remove the old object attribute UBO which would creating bind point collision. */
    for (auto &resource_info : info.batch_resources_) {
      if (resource_info.bind_type == ShaderCreateInfo::Resource::BindType::UNIFORM_BUFFER &&
          resource_info.uniformbuf.name == GPU_ATTRIBUTE_UBO_BLOCK_NAME "[512]")
      {
        info.batch_resources_.remove_first_occurrence_and_reorder(resource_info);
        break;
      }
    }
    /* Remove references to the UBO. */
    info.define("UNI_ATTR(a)", "float4(0.0)");
  }

  /* WORKAROUND: Remove nodetree decl from the codegen. It is already defined in BSL. */
  {
    for (auto &resource_info : info.batch_resources_) {
      if (resource_info.bind_type == ShaderCreateInfo::Resource::BindType::UNIFORM_BUFFER &&
          resource_info.uniformbuf.name == GPU_UBO_BLOCK_NAME)
      {
        info.batch_resources_.remove_first_occurrence_and_reorder(resource_info);
        break;
      }
    }
  }

  bool use_ao_node = (GPU_material_flag_get(gpumat, GPU_MATFLAG_AO) &&
                      ELEM(pipeline_type, MAT_PIPE_FORWARD, MAT_PIPE_DEFERRED) &&
                      geometry_type_has_surface(geometry_type));

  bool use_transparency = false;
  const blender::Material *blender_mat = GPU_material_get_material(gpumat);
  const bool shell_blended = outline_shell && blender_mat->outline_shell_transparency_method ==
                                                  MA_OUTLINE_SHELL_BLENDED;
  if (outline_shell) {
    info.define("MAT_OUTLINE_SHELL");
    if (GPU_material_flag_get(gpumat, GPU_MATFLAG_AOV)) {
      info.define("MAT_OUTLINE_SHELL_AOV");
    }
    if (shell_blended) {
      info.define("MAT_OUTLINE_SHELL_BLENDED");
    }
  }
  const bool shell_self_occlusion = outline_shell && pipeline_type != MAT_PIPE_SHADOW &&
                                    (blender_mat->outline_shell_flag &
                                     MA_OUTLINE_SHELL_SELF_OCCLUSION);
  if (shell_self_occlusion) {
    info.define("MAT_OUTLINE_SHELL_SELF_OCCLUSION");
  }
  if (!gbuffer_color && !capture_shell && pipeline_type != MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH &&
      (outline_shell ? GPU_material_outline_shell_has_alpha(gpumat) :
                       (GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) ||
                        geometry_type == MAT_GEOM_GSPLAT)))
  {
    if (pipeline_type != MAT_PIPE_SHADOW || transparent_shadows) {
      use_transparency = true;
    }
    /* Transparent material do not have any velocity specific pipeline. */
    if (pipeline_type == MAT_PIPE_PREPASS_FORWARD_VELOCITY && !outline_shell) {
      pipeline_type = MAT_PIPE_PREPASS_FORWARD;
    }
  }
  info.compilation_constant(gpu::shader::Type::bool_t, "use_transparency", use_transparency);
  info.compilation_constant(
      gpu::shader::Type::bool_t, "is_stencil_writer_surface", stencil_writer_surface);

  const bool has_legacy_depth_offset = !gbuffer_depth && !world_surface &&
                                       GPU_material_has_depth_offset_output(gpumat) &&
                                       material_pipeline_supports_depth_offset(pipeline_type,
                                                                               geometry_type);
  const bool has_depth_offset = has_legacy_depth_offset ||
                                (!gbuffer_sky && (gbuffer_depth || gbuffer_coverage));
  const bool depth_offset_supported = has_legacy_depth_offset &&
                                      codegen.depth_offset.has_value() &&
                                      !material_depth_offset_graph_has_unsupported_dependencies(
                                          source_cache, *codegen.depth_offset);
  const bool hardware_raycast_requested = GPU_material_flag_get(gpumat,
                                                               GPU_MATFLAG_HARDWARE_RAYCAST);
  const bool supports_surface_raycast = ELEM(
      pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD, MAT_PIPE_BAKE_COLOR);
  const bool is_camera_depth_pass = ELEM(pipeline_type,
                                         MAT_PIPE_PREPASS_DEFERRED,
                                         MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
                                         MAT_PIPE_PREPASS_FORWARD,
                                         MAT_PIPE_PREPASS_FORWARD_VELOCITY,
                                         MAT_PIPE_PREPASS_OVERLAP,
                                         MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH);
  bool use_hardware_raycast = false;
  bool use_hardware_raycast_attributes = false;
  if (hardware_raycast_requested && probe_capture == MAT_PROBE_NONE &&
      (supports_surface_raycast || is_camera_depth_pass))
  {
    const GPUGraphOutput &surface_graph = codegen.outline_shell_surface.has_value() ?
                                             *codegen.outline_shell_surface :
                                             codegen.surface;
    const GPUGraphOutput &shading_graph = pipeline_type == MAT_PIPE_DEFERRED_NPR ? codegen.npr :
                                                                                  surface_graph;
    const auto check_raycast = [&](const GPUGraphOutput &output) {
      use_hardware_raycast |= material_graph_serialized_contains(output, "node_raycast_hardware(");
      use_hardware_raycast_attributes |= material_graph_serialized_contains(
          output, "node_raycast_attribute_");
    };
    /* Depth and surface shading must agree on coverage and depth offsets. An opaque material
     * whose query only affects color does not need ray query resources in the depth pass. */
    const bool evaluates_surface = supports_surface_raycast || use_transparency;
    if (evaluates_surface) {
      check_raycast(shading_graph);
    }
    if (supports_surface_raycast && codegen.outline_shell_aov.has_value()) {
      check_raycast(*codegen.outline_shell_aov);
    }
    if (pipeline_type == MAT_PIPE_BAKE_COLOR) {
      check_raycast(codegen.npr);
    }
    if (evaluate_gbuffer_color) {
      check_raycast(color_graph);
    }
    if (supports_surface_raycast) {
      check_raycast(codegen.thickness);
    }
    if (depth_offset_supported) {
      check_raycast(*codegen.depth_offset);
    }
    if (evaluates_surface || depth_offset_supported) {
      for (const GPUGraphOutput &function : codegen.material_functions) {
        check_raycast(function);
      }
    }
  }
  info.compilation_constant(gpu::shader::Type::bool_t, "use_hardware_raycast", use_hardware_raycast);
  if (use_hardware_raycast && use_hardware_raycast_attributes) {
    info.define("MAT_HARDWARE_RAYCAST_ATTRIBUTES");
  }
  if (use_hardware_raycast && geometry_type == MAT_GEOM_MESH &&
      pipeline_type != MAT_PIPE_BAKE_COLOR)
  {
    info.define("MAT_HARDWARE_RAYCAST_SOURCE_TRIANGLE");
  }
  if (hardware_raycast_requested && probe_capture != MAT_PROBE_NONE) {
    GPU_material_flag_set(gpumat, GPU_MATFLAG_RAYCAST);
  }
  const bool use_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST) &&
                           supports_surface_raycast;
  const bool use_hiz_data = (gbuffer_depth || gbuffer_coverage ||
                             GPU_material_uses_hiz_data(gpumat) || use_raycast ||
                             material_codegen_uses_hiz_data(source_cache, codegen)) &&
                            ELEM(pipeline_type,
                                 MAT_PIPE_DEFERRED,
                                 MAT_PIPE_DEFERRED_NPR,
                                 MAT_PIPE_FORWARD,
                                 MAT_PIPE_BAKE_COLOR);

  if (probe_capture != MAT_PROBE_NONE) {
    info.define("MAT_PROBE_CAPTURE");
    switch (probe_capture) {
      case MAT_PROBE_REFLECTION:
        info.define("MAT_SPHERE_PROBE_CAPTURE");
        break;
      case MAT_PROBE_PLANAR:
        info.define("MAT_PLANAR_PROBE_CAPTURE");
        break;
      case MAT_PROBE_NONE:
        break;
    }
  }

  const bool depth_offset_affect_lighting = gbuffer_depth ||
                                            material_depth_offset_affects_lighting(blender_mat);
  const bool query_thickness = blender_mat && (blender_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW) &&
                               ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD) &&
                               GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE |
                                                     GPU_MATFLAG_REFRACT | GPU_MATFLAG_TRANSLUCENT);
  const bool query_depth = use_transparency && codegen.surface_coverage_uses_lighting && ELEM(pipeline_type,
      MAT_PIPE_PREPASS_DEFERRED, MAT_PIPE_PREPASS_DEFERRED_VELOCITY, MAT_PIPE_PREPASS_PLANAR);
  const bool material_shadow_query =
      allow_hardware_shadows &&
      geometry_type == MAT_GEOM_MESH && GPU_backend_get_type() == GPU_BACKEND_VULKAN &&
      GPU_viewport_hardware_raytracing_support() &&
      ELEM(probe_capture, MAT_PROBE_NONE, MAT_PROBE_PLANAR, MAT_PROBE_REFLECTION) && !gbuffer_depth &&
      !gbuffer_coverage &&
      (query_depth ||
       ELEM(pipeline_type, MAT_PIPE_FORWARD, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR)) &&
      (GPU_material_flag_get(gpumat,
                             GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_LIGHTING |
                                 GPU_MATFLAG_NPR_FOREACH_LIGHT | GPU_MATFLAG_GLSL_LIGHT_ACCESS) ||
       GPU_material_principled_npr_v2_has(gpumat) || query_thickness);
  info.compilation_constant(gpu::shader::Type::bool_t, "use_material_shadow_query", material_shadow_query);
  if (material_shadow_query && pipeline_type == MAT_PIPE_PREPASS_PLANAR &&
      !GPU_material_is_outline_shell(gpumat) &&
      surface_sources_allow_shadow_elision(source_cache, codegen, depth_offset_supported)) {
    info.define("MAT_PLANAR_EARLY_SHADOW_CLIP");
  }
  const bool depth_offset_uses_light_access =
      depth_offset_supported &&
      material_graph_uses_glsl_light_access(source_cache, *codegen.depth_offset);
  const auto check_shadow_dependencies = [&](const GPUGraphOutput &graph) {
    if (material_graph_uses_shadow_map(source_cache, graph)) {
      GPU_material_flag_set(gpumat, GPU_MATFLAG_RAW_SHADOW_MAP);
    }
    if (source_cache.graph_dependency_source_has_flags(
            graph, MaterialGeneratedSourceCache::CONTENT_LIGHT_CAST_SHADOW_RAW))
    {
      GPU_material_shader_info_shadow_classification_set(gpumat);
      GPU_material_shader_info_cast_shadow_set(gpumat);
    }
  };
  check_shadow_dependencies(codegen.surface);
  check_shadow_dependencies(codegen.npr);
  check_shadow_dependencies(codegen.thickness);
  if (evaluate_gbuffer_color) {
    check_shadow_dependencies(color_graph);
  }
  if (depth_offset_supported) {
    check_shadow_dependencies(*codegen.depth_offset);
  }
  for (const GPUGraphOutput &graph : codegen.material_functions) {
    check_shadow_dependencies(graph);
  }
  if (pipeline_type == MAT_PIPE_FORWARD && probe_capture == MAT_PROBE_NONE && blender_mat &&
      geometry_type == MAT_GEOM_MESH)
  {
    const bool independent = forward_surface_graph_is_shadow_independent(
        source_cache, gpumat, codegen, depth_offset_supported);
    if (independent && GPU_material_flag_get(gpumat, GPU_MATFLAG_EMISSION |
                                                       GPU_MATFLAG_TRANSPARENT |
                                                       GPU_MATFLAG_HOLDOUT) &&
        to_gbuffer_bin_count(shader_closure_bits_from_flag(gpumat)) == 0)
    {
      /* Omitting the Forward SRT also omits its receiver SSBO. Registration and lookup
       * therefore agree for this shader, while its ordinary sorted draw stays in place. */
      GPU_material_flag_set(gpumat, GPU_MATFLAG_FORWARD_SHADOW_INDEPENDENT);
    }
    else if (allow_hardware_shadows && GPU_backend_get_type() == GPU_BACKEND_VULKAN &&
             GPU_viewport_hardware_raytracing_support())
    {
      info.compilation_constant(gpu::shader::Type::bool_t, "use_hardware_forward_shadow", true);
      info.define("MAT_FORWARD_RECEIVER_REPLAY");
      /* AOV and procedural queries may have side effects. Never repeat them during collection. */
      if (independent && use_transparency && !use_shader_to_rgba && !outline_shell &&
          !depth_offset_supported && !material_shadow_query &&
          !GPU_material_flag_get(gpumat, GPU_MATFLAG_AOV | GPU_MATFLAG_NPR |
                                            GPU_MATFLAG_HARDWARE_RAYCAST | GPU_MATFLAG_RAYCAST |
                                            GPU_MATFLAG_SCENE_COLOR | GPU_MATFLAG_SCREENSPACE_INFO |
                                            GPU_MATFLAG_RENDER_TEXTURE | GPU_MATFLAG_AO))
      {
        info.define("MAT_FORWARD_CLOSURE_RECEIVER");
      }
      if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_GLSL_LIGHT_ACCESS)) {
        info.define("MAT_SHADER_INFO_FORWARD_HARDWARE_SHADOW");
        if (!GPU_material_has_depth_offset_output(gpumat) && !use_shader_to_rgba &&
            material_graph_serialized_contains(codegen.surface, "node_shader_info_hardware_shadow("))
        {
          info.define("MAT_FORWARD_HWRT_SHADOW_REUSE");
        }
      }
    }
  }
  const bool supports_surface_light_access = geometry_type_has_surface(geometry_type) &&
                                             ELEM(pipeline_type,
                                                  MAT_PIPE_DEFERRED,
                                                  MAT_PIPE_DEFERRED_NPR,
                                                  MAT_PIPE_FORWARD,
                                                  MAT_PIPE_BAKE_COLOR);
  const bool surface_graph_uses_glsl_light_access =
      supports_surface_light_access && pipeline_type != MAT_PIPE_DEFERRED_NPR &&
      (material_graph_uses_glsl_light_access(source_cache, codegen.surface) ||
       (evaluate_gbuffer_color &&
        material_graph_uses_glsl_light_access(source_cache, color_graph)) ||
       GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS));
  const bool npr_graph_uses_glsl_light_access =
      supports_surface_light_access &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_BAKE_COLOR) &&
      (material_graph_uses_glsl_light_access(source_cache, codegen.npr) ||
       (evaluate_external && material_graph_uses_glsl_light_access(source_cache, color_graph)));
  const bool surface_pass_uses_glsl_light_access = surface_graph_uses_glsl_light_access ||
                                                   npr_graph_uses_glsl_light_access;
  bool material_pass_uses_glsl_light_access = surface_pass_uses_glsl_light_access;
  /* Extracted surface callbacks may be emitted in depth and shadow variants even when they
   * aren't evaluated there. Keep their light helpers on the fallback path in those variants.
   * The independently evaluated Depth Offset graph opts into direct lights separately. */
  if (supports_surface_light_access) {
    material_pass_uses_glsl_light_access |=
        material_graph_uses_glsl_light_access(source_cache, codegen.filter) ||
        material_graph_uses_glsl_light_access(source_cache, codegen.thickness) ||
        material_graph_uses_glsl_light_access(source_cache, codegen.volume);
    for (const GPUGraphOutput &graph : codegen.material_functions) {
      material_pass_uses_glsl_light_access |= material_graph_uses_glsl_light_access(source_cache,
                                                                                    graph);
    }
    if (material_pass_uses_glsl_light_access) {
      const auto uses_shadow_helper = [&](const GPUGraphOutput &graph) {
        return material_graph_uses_light_shadow(source_cache, graph) ||
               source_cache.graph_dependency_source_has_flags(
                   graph, MaterialGeneratedSourceCache::CONTENT_LIGHT_CAST_SHADOW_RAW);
      };
      bool uses_glsl_shadow = uses_shadow_helper(pipeline_type == MAT_PIPE_DEFERRED_NPR ?
                                                     codegen.npr :
                                                     codegen.surface) ||
                              uses_shadow_helper(codegen.thickness) ||
                              uses_shadow_helper(codegen.filter) ||
                              uses_shadow_helper(codegen.volume) ||
                              (evaluate_gbuffer_color && uses_shadow_helper(color_graph));
      for (const GPUGraphOutput &graph : codegen.material_functions) {
        uses_glsl_shadow |= uses_shadow_helper(graph);
      }
      if (uses_glsl_shadow) {
        GPU_material_flag_set(gpumat, GPU_MATFLAG_GLSL_SHADOW_ACCESS);
      }
    }
  }
  const bool uses_glsl_light_access = material_pass_uses_glsl_light_access ||
                                      depth_offset_uses_light_access;
  const bool surface_pass_uses_shader_info =
      GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD);
  const bool use_shader_info_shadow_classification =
      GPU_material_has_shader_info_shadow_classification(gpumat) &&
      (query_depth || ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD));
  const bool separate_depth_offset_lighting =
      has_legacy_depth_offset && !depth_offset_affect_lighting &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD);
  const bool material_graph_uses_lightprobe_data =
      GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
      GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT) ||
      GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHTPROBE_ACCESS);
  const bool use_lightprobe_data =
      pipeline_type == MAT_PIPE_BAKE_COLOR ||
      (material_graph_uses_lightprobe_data &&
       ELEM(pipeline_type,
            MAT_PIPE_DEFERRED,
            MAT_PIPE_DEFERRED_NPR,
            MAT_PIPE_FORWARD,
            MAT_PIPE_PT_SURFACE));
  const GPUGraphOutput &planar_graph = pipeline_type == MAT_PIPE_DEFERRED_NPR ? codegen.npr :
                                                                                codegen.surface;
  bool planar_graph_reads_capture = material_graph_serialized_contains(planar_graph,
                                                                       "node_planar_probe(");
  if (evaluate_gbuffer_color) {
    planar_graph_reads_capture |= material_graph_serialized_contains(color_graph,
                                                                     "node_planar_probe(");
  }
  for (const GPUGraphOutput &graph : codegen.material_functions) {
    planar_graph_reads_capture |= material_graph_serialized_contains(graph, "node_planar_probe(");
  }
  const bool use_planar_probe_data =
      GPU_material_planar_probe_used(gpumat) && planar_graph_reads_capture &&
      probe_capture == MAT_PROBE_NONE && !ELEM(geometry_type, MAT_GEOM_WORLD, MAT_GEOM_VOLUME) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD, MAT_PIPE_DEFERRED_NPR);
  /* GPU execution supplies an early hint; inactive graphs must not acquire resources. */
  GPU_material_planar_probe_used_set(gpumat, use_planar_probe_data);
  const bool pipeline_create_info_has_lightprobe_data = ELEM(
      pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD);

  const bool use_front_light_shader_in_surface_pass = use_shader_to_rgba ||
                                                      surface_graph_uses_glsl_light_access ||
                                                      surface_pass_uses_shader_info;

  /* Forward and hybrid BSL entry points expose LightEvalIterator, which already contains the
   * light and shadow resource tables. */
  const bool has_bsl_light_eval_resources = pipeline_type == MAT_PIPE_FORWARD ||
                                            (pipeline_type == MAT_PIPE_DEFERRED &&
                                             use_front_light_shader_in_surface_pass);
  const bool use_npr_foreach_shadow = pipeline_type == MAT_PIPE_DEFERRED_NPR &&
                                      GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT);
  const bool has_bsl_previous_layer_resources =
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD) &&
      GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_TO_RGBA) &&
      GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT);
  if (has_bsl_previous_layer_resources) {
    info.additional_info("eevee_PreviousLayerHiZ");
    info.additional_info("eevee_PreviousLayerRadiance");
  }
  const bool use_additional_data = GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACT) ||
                                   GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE) ||
                                   GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSLUCENT) ||
                                   separate_depth_offset_lighting;

  const bool has_bsl_hiz_resource = ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD) &&
                                    !ELEM(geometry_type, MAT_GEOM_WORLD, MAT_GEOM_VOLUME);
  if (has_bsl_hiz_resource) {
    /* While only needed for the AO node, bind HiZ before allocating user resource slots. */
    info.additional_info("eevee_HiZ");
  }

  /* Vertex inputs may be transferred into other resource types below. */
  auto vertex_inputs = info.vertex_inputs_;
  info.vertex_inputs_.clear();

  /* G-buffer Depth and Coverage write depth in the prepass. Only the subsequent shading
   * passes can sample the resulting HiZ texture to check visibility. */
  info.compilation_constant(
      gpu::shader::Type::bool_t, "use_hiz_data", use_hiz_data || has_legacy_depth_offset);
  info.compilation_constant(
      gpu::shader::Type::bool_t,
      "use_screenspace_info",
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD) &&
          GPU_material_flag_get(gpumat, GPU_MATFLAG_SCREENSPACE_INFO));
  using gpuType = gpu::shader::Type;
  info.compilation_constant(
      gpuType::bool_t, "use_refraction", GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACT));
  info.compilation_constant(
      gpuType::bool_t, "use_translucent", GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSLUCENT));
  info.compilation_constant(
      gpuType::bool_t, "use_reflection", GPU_material_flag_get(gpumat, GPU_MATFLAG_GLOSSY));
  info.compilation_constant(
      gpuType::bool_t, "use_clearcoat", GPU_material_flag_get(gpumat, GPU_MATFLAG_COAT));
  info.compilation_constant(
      gpuType::bool_t, "use_sss", GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE));

  /* The graph key starts above the three material options in the UUID's extra key. */
  const int decal_mask = GPU_material_flag_get(gpumat, GPU_MATFLAG_DECAL_RECEIVER) ?
                             int((shader_uuid >> MAT_UUID_DECAL_MASK_SHIFT) & MAT_UUID_DECAL_MASK) :
                             0;
  const bool is_hybrid_deferred = (pipeline_type == MAT_PIPE_DEFERRED) &&
                                  (use_shader_to_rgba || use_lighting_nodes);
  const bool allow_gbuffer_decals = !is_hybrid_deferred && !gbuffer_color && !gbuffer_depth &&
                                    !gbuffer_normal &&
                                    !GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE) &&
                                    !GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACT) &&
                                    !GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSLUCENT) &&
                                    !GPU_material_principled_npr_v2_has(gpumat);
  const int effective_decal_mask =
      (pipeline_type == MAT_PIPE_DEFERRED) ?
          ((allow_gbuffer_decals ? (decal_mask & DECAL_GBUFFER_ALL) : 0) |
           (decal_mask & DECAL_FINAL_COLOR)) :
          0;
  info.compilation_constant(
      gpuType::bool_t, "use_diffuse", GPU_material_flag_get(gpumat, GPU_MATFLAG_DIFFUSE));
  const eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);

  int32_t closure_bin_count = to_gbuffer_bin_count(closure_bits);
  info.compilation_constant(gpu::shader::Type::int_t, "closure_bin_count", closure_bin_count);
  info.compilation_constant(
      gpu::shader::Type::int_t, "closure_bin_len", max(1, closure_bin_count));

  if (ELEM(pipeline_type,
           MAT_PIPE_DEFERRED,
           MAT_PIPE_DEFERRED_NPR,
           MAT_PIPE_DECAL,
           MAT_PIPE_MESH_DECAL,
           MAT_PIPE_ORTHO_DECAL))
  {
    if (pipeline_type != MAT_PIPE_DEFERRED) {
      /* Readers must handle the receiver's layout independently of their own closures. */
      info.compilation_constant(gpu::shader::Type::bool_t, "gbuffer_has_reflection", true);
      info.compilation_constant(gpu::shader::Type::bool_t, "gbuffer_has_refraction", true);
      info.compilation_constant(gpu::shader::Type::bool_t, "gbuffer_has_subsurface", true);
      info.compilation_constant(gpu::shader::Type::bool_t, "gbuffer_has_translucent", true);
      info.compilation_constant(gpu::shader::Type::bool_t, "gbuffer_reflection_colorless", false);
      info.compilation_constant(gpu::shader::Type::bool_t, "gbuffer_refraction_colorless", false);
      info.compilation_constant(gpu::shader::Type::int_t, "gbuffer_layer_max", 3);
    }
    else {
      info.compilation_constant(gpu::shader::Type::bool_t,
                                "gbuffer_has_reflection",
                                GPU_material_flag_get(gpumat, GPU_MATFLAG_GLOSSY));
      info.compilation_constant(gpu::shader::Type::bool_t,
                                "gbuffer_has_refraction",
                                GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACT));
      info.compilation_constant(gpu::shader::Type::bool_t,
                                "gbuffer_has_subsurface",
                                GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE));
      info.compilation_constant(gpu::shader::Type::bool_t,
                                "gbuffer_has_translucent",
                                GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSLUCENT));
      info.compilation_constant(
          gpu::shader::Type::bool_t,
          "gbuffer_reflection_colorless",
          GPU_material_flag_get(gpumat, GPU_MATFLAG_REFLECTION_MAYBE_COLORED) == false);
      info.compilation_constant(
          gpu::shader::Type::bool_t,
          "gbuffer_refraction_colorless",
          GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACTION_MAYBE_COLORED) == false);
      info.compilation_constant(
          gpu::shader::Type::int_t, "gbuffer_layer_max", max(1, closure_bin_count));
    }

    bool use_simple_layout = false;
    /* A camera hair closure can use the second data layer of the diffuse bin. */
    if (closure_bin_count == 2 && pipeline_type == MAT_PIPE_DEFERRED &&
        geometry_type != MAT_GEOM_CURVES)
    {
      /* In a lot of cases, we can predict that we do not need the extra GBuffer layers. This
       * simplifies the shader code and improves compilation time (see #145347). */
      const bool colorless_reflection = !GPU_material_flag_get(
          gpumat, GPU_MATFLAG_REFLECTION_MAYBE_COLORED);
      const bool colorless_refraction = !GPU_material_flag_get(
          gpumat, GPU_MATFLAG_REFRACTION_MAYBE_COLORED);
      int closure_layer_count = 0;
      if (closure_bits & CLOSURE_DIFFUSE) {
        closure_layer_count += 1;
      }
      if (closure_bits & CLOSURE_SSS) {
        closure_layer_count += 2;
      }
      if (closure_bits & CLOSURE_REFLECTION) {
        closure_layer_count += colorless_reflection ? 1 : 2;
      }
      if (closure_bits & CLOSURE_REFRACTION) {
        closure_layer_count += colorless_refraction ? 1 : 2;
      }
      if (closure_bits & CLOSURE_TRANSLUCENT) {
        closure_layer_count += 1;
      }
      if (closure_bits & CLOSURE_CLEARCOAT) {
        closure_layer_count += colorless_reflection ? 1 : 2;
      }

      if (closure_layer_count <= 2) {
        use_simple_layout = true;
      }
    }

    info.compilation_constant(
        gpu::shader::Type::bool_t, "gbuffer_simple_layout", use_simple_layout);
  }

  int transmit_eval_count = 0;
  const bool use_light_shader_texture_eval = ELEM(pipeline_type,
                                                  MAT_PIPE_FORWARD,
                                                  MAT_PIPE_BAKE_COLOR) ||
                                             use_front_light_shader_in_surface_pass ||
                                             use_lighting_nodes;
  if (use_light_shader_texture_eval) {
    transmit_eval_count = (closure_bits &
                           (CLOSURE_REFRACTION | CLOSURE_TRANSLUCENT | CLOSURE_SSS)) ?
                              1 :
                              0;

    info.compilation_constant(
        gpu::shader::Type::bool_t, "use_light_shader_texture_eval", use_light_shader_texture_eval);
    info.compilation_constant(gpu::shader::Type::bool_t,
                              "use_npr_light_policy",
                              GPU_material_principled_npr_v2_has(gpumat));
    info.compilation_constant(
        gpu::shader::Type::int_t, "light_closure_eval_count_reflect", closure_bin_count);
    info.compilation_constant(
        gpu::shader::Type::int_t, "light_closure_eval_count_transmit", transmit_eval_count);
  }

  if (use_light_shader_texture_eval || use_npr_foreach_shadow) {
    info.compilation_constant(gpu::shader::Type::bool_t, "shadow_random", true);
  }
  info.compilation_constant(gpu::shader::Type::bool_t, "use_node_moment_atlas",
                            GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADOW_MOMENTS));
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADOW_FILTER_METHODS)) {
    info.define("MAT_NODE_SHADOW_FILTER_METHODS");
  }

  /* Always need to be defined. */
  info.compilation_constant(
      gpu::shader::Type::int_t, "light_closure_count_reflect", max(1, closure_bin_count));
  info.compilation_constant(
      gpu::shader::Type::int_t, "light_closure_count_transmit", max(1, transmit_eval_count));

  /* Enabling barycentric coordinate only works for triangle primitives. */
  bool use_barycentric = !fetch_triangle && GPU_material_flag_get(gpumat, GPU_MATFLAG_BARYCENTRIC) &&
                         ELEM(geometry_type, MAT_GEOM_MESH, MAT_GEOM_MESH_TESS);
  info.compilation_constant(gpu::shader::Type::bool_t, "use_barycentric", use_barycentric);

  if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
    info.additional_info("eevee_LightprobeRenderData");
  }
  if (ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_BAKE_COLOR) &&
      (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
       GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT) ||
       GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS)))
  {
    /* Let BSL own these declarations before legacy pass infos can claim them. */
    info.additional_info("eevee_ShadowRenderData");
  }

  SlotAllocator slots = add_pipeline_create_info(info,
                                                 pipeline_type,
                                                 geometry_type,
                                                 use_front_light_shader_in_surface_pass,
                                                 has_depth_offset,
                                                 use_lightprobe_data,
                                                 use_lighting_nodes,
                                                 use_ao_node,
                                                 use_raycast,
                                                 use_additional_data,
                                                 GPU_material_npr_capture_stage(gpumat) != 0);
  if (pipeline_type == MAT_PIPE_DEFERRED) {
    info.compilation_constant(gpuType::int_t, "decal_response_mask", effective_decal_mask);
  }
  if (shell_self_occlusion) {
    add_create_info_and_reserve(info, slots, "eevee_OutlineShellOcclusionData");
  }
  if (material_shadow_query) {
    info.define("MAT_MATERIAL_HW_SHADOW");
    add_create_info_and_reserve(info, slots, "eevee_MaterialShadowQuery");
  }
  if (material_codegen_uses_render_info(codegen)) {
    add_create_info_and_reserve(info, slots, "eevee_sampling_data");
  }
  material_tag_stencil_reads(gpumat, pipeline_type, geometry_type, probe_capture);
  if (GPU_material_stencil_value_readable(gpumat)) {
    info.define("MAT_STENCIL_VALUE");
  }
  if (GPU_material_stencil_surface_readable(gpumat)) {
    info.define("MAT_STENCIL_SURFACE");
  }
  if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
    reserve_deferred_npr_pass_samplers(slots);
    if (npr.geometry != NPRShaderOptions::Geometry::Surface) {
      info.define("MAT_NPR_LOCAL_OWNER");
      info.fragment_out(3, gpu::shader::Type::uint_t, "npr_local_owner");
      info.push_constant(gpu::shader::Type::int_t, "npr_tree_id");
      if (npr.geometry == NPRShaderOptions::Geometry::CaptureOnly) {
        info.define("MAT_NPR_CAPTURE_ONLY");
      }
    }
    const char *direct_radiance_info = probe_capture == MAT_PROBE_NONE ?
                                          "eevee_surf_npr_direct_radiance" :
                                          "eevee_surf_npr_probe_direct_radiance";
    add_create_info_and_reserve(info, slots, direct_radiance_info);
  }
  else {
    slots.reserve_sampler_range(MATERIAL_TEXTURE_RESERVED_SLOT_FIRST,
                                material_texture_reserved_slot_last(pipeline_type, geometry_type));
  }
  slots.reserve_sampler(SHADOW_MOMENT_SAT_TEX_SLOT);
  if (ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD)) {
    slots.reserve_sampler(LIGHT_SHADER_TEX_SLOT);
  }
  else if (pipeline_type == MAT_PIPE_BAKE_COLOR) {
    slots.reserve_sampler(LIGHT_SHADER_TEX_SLOT);
  }
  if (use_shader_info_shadow_classification || GPU_material_principled_npr_v2_has(gpumat)) {
    slots.reserve_sampler(SHADOW_CASTER_ATLAS_TEX_SLOT);
  }
  if (GPU_material_principled_npr_v2_has(gpumat)) {
    slots.reserve_sampler(NPR_SHADOW_OBJECT_ID_TEX_SLOT);
    slots.reserve_sampler(NPR_SHADOW_NORMAL_TEX_SLOT);
  }
  if (has_depth_offset) {
    info.define("MAT_DEPTH_OFFSET");
    if (!depth_offset_affect_lighting && ELEM(pipeline_type, MAT_PIPE_PREPASS_DEFERRED,
                                              MAT_PIPE_PREPASS_DEFERRED_VELOCITY, MAT_PIPE_PREPASS_PLANAR)) {
      info.define("MAT_HWRT_RECEIVER_SURFACE_DEPTH");
    }
    if (separate_depth_offset_lighting) {
      info.define("MAT_DEPTH_OFFSET_NO_LIGHTING");
    }
    if (pipeline_type != MAT_PIPE_SHADOW ||
        ShadowModule::shadow_technique == ShadowTechnique::TILE_COPY)
    {
      info.early_fragment_test(false);
      info.depth_write(DepthWrite::ANY);
    }
  }

  if (gbuffer_color || (evaluate_external && gbuffer_sky)) {
    info.define("MAT_GBUFFER_COLOR");
  }
  if (evaluate_external && !gbuffer_sky) {
    info.define("MAT_GBUFFER_EXTERNAL");
    if (external_add) {
      info.define("MAT_GBUFFER_EXTERNAL_ADD");
    }
    if (!GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR)) {
      info.define("MAT_GBUFFER_EXTERNAL_ONLY");
    }
  }
  if (gbuffer_depth) {
    info.define("MAT_GBUFFER_DEPTH");
  }
  if (gbuffer_normal && !gbuffer_sky) {
    info.define("MAT_GBUFFER_NORMAL");
  }
  if (gbuffer_coverage) {
    info.define("MAT_GBUFFER_COVERAGE");
  }
  if (world_surface || gbuffer_color || gbuffer_depth || gbuffer_normal || gbuffer_coverage) {
    if (!gbuffer_sky) {
      info.define("MAT_GBUFFER_OUTPUT");
    }
  }
  if (world_surface && ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR)) {
    add_create_info_and_reserve(info, slots, "GBufferWorldSurface");
  }

  if (use_hiz_data) {
    info.define("MAT_HIZ_DATA");
  }
  /* NPR's entry-point create info already provides the legacy HiZ sampler. */
  if (use_hiz_data && !has_bsl_hiz_resource && pipeline_type != MAT_PIPE_DEFERRED_NPR) {
    add_create_info_and_reserve(info, slots, "eevee_hiz_data");
  }
  if (use_raycast) {
    add_create_info_and_reserve(info, slots, "eevee_raycast");
  }

  /* BSL owns the render-pass and cryptomatte resources. The culling helper is also called by
   * legacy NPR shaders, whose resource usage cannot be inferred by the BSL compiler. */
  info.additional_info("MaterialSurfaceCull");
  const bool has_outline_output = GPU_material_has_outline_output(gpumat);
  /* Outline is a screen-space main-view effect. Do not emit it into probe captures, or planar
   * and reflection probes will bake the outline overlay into their radiance textures. */
  const bool use_outline_support = use_outline && (probe_capture == MAT_PROBE_NONE);
  const bool clears_outline_output = pipeline_type == MAT_PIPE_FORWARD ||
                                     (pipeline_type == MAT_PIPE_DEFERRED &&
                                      blender_mat != nullptr &&
                                      (blender_mat->blend_flag & MA_BL_SS_REFRACTION) != 0);
  if (use_outline_support && (has_outline_output || clears_outline_output) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD))
  {
    /* Refraction receiver masks preserve any underlying outline style, just like Forward. */
    info.additional_info(clears_outline_output ? "eevee_surf_forward_outline_out" :
                                                 "eevee_outline_out");
    info.define("MAT_OUTLINE_OUTPUT");
    if (clears_outline_output) {
      info.define("MAT_OUTLINE_CLEAR");
    }
    if (has_outline_output) {
      info.define("MAT_OUTLINE_SUPPORT");
    }
  }

  if (use_shader_to_rgba) {
    info.define("MAT_SHADER_TO_RGBA");
  }
  if (geometry_type == MAT_GEOM_WORLD && GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR)) {
    info.define("NPR_SHADER");
  }
  if (pipeline_type == MAT_PIPE_BAKE_COLOR && GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR)) {
    info.define("NPR_SHADER");
  }

  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_RENDER_TEXTURE)) {
    add_create_info_and_reserve(info, slots, "eevee_render_texture_data");
  }

  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_REFRACTION) &&
      pipeline_type == MAT_PIPE_DEFERRED_NPR)
  {
    info.define("MAT_NPR_REFRACTION");
    add_create_info_and_reserve(info, slots, "eevee_surf_npr_refraction_data");
    if (probe_capture == MAT_PROBE_NONE) {
      info.define("MAT_NPR_REFRACTION_VOLUME");
      add_create_info_and_reserve(info, slots, "eevee_surf_npr_refraction_volume_data");
    }
  }

  if (ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD) &&
      (use_shader_to_rgba || GPU_material_flag_get(gpumat, GPU_MATFLAG_SCREENSPACE_INFO)) &&
      !has_bsl_previous_layer_resources)
  {
    add_create_info_and_reserve(info, slots, "eevee_hiz_prev_data");
    add_create_info_and_reserve(info, slots, "eevee_previous_layer_radiance");
  }

  const bool has_shader_info_light_resources =
      (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
       GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT)) &&
      ((material_shadow_query && query_depth) || ELEM(pipeline_type,
           MAT_PIPE_DEFERRED,
           MAT_PIPE_DEFERRED_NPR,
           MAT_PIPE_FORWARD,
           MAT_PIPE_BAKE_COLOR));
  if (has_shader_info_light_resources) {
    if (!has_bsl_light_eval_resources && !(material_shadow_query && query_depth)) {
      /* Bind legacy globals; CREATE_INFO_* names are BSL resource-table bridges only. */
      add_create_info_and_reserve(info, slots, "eevee_light_data");
    }
    if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO)) {
      info.define("CREATE_INFO_eevee_LightRenderData");
    }
    if (!has_bsl_light_eval_resources) {
      /* BSL shadow helpers need their declarations before their function bodies. */
      add_create_info_and_reserve(info, slots, "eevee_ShadowRenderData");
    }
  }
  /* Classification is requested by Shader Info Self/Cast outputs and by native nodes such as
   * Principled NPR Cast Only. It must not require GPU_MATFLAG_SHADER_INFO. */
  if (GPU_material_has_node_soft_shadow(gpumat) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD))
  {
    info.define("MAT_NODE_SOFT_SHADOW");
  }
  if (use_shader_info_shadow_classification) {
    info.define("SHADOW_CASTER_CLASSIFY");
    if (!has_bsl_light_eval_resources && !has_shader_info_light_resources) {
      add_create_info_and_reserve(info, slots, "eevee_shadow_caster_data");
    }
  }
  if (pipeline_type == MAT_PIPE_BAKE_COLOR) {
    info.define("LIGHT_ITER_FORCE_NO_CULLING");
  }
  if (uses_glsl_light_access) {
    info.define("MAT_GLSL_LIGHT_ACCESS");
    if (depth_offset_uses_light_access && pipeline_type != MAT_PIPE_BAKE_COLOR) {
      info.define("LIGHT_ITER_FORCE_NO_CULLING");
    }

    if (!has_shader_info_light_resources && !has_bsl_light_eval_resources) {
      /* NPR and bake still declare lights in their legacy entry-point infos. Native passes
       * need the BSL table: an unused legacy declaration has no expansion point there. */
      add_create_info_and_reserve(info,
                                  slots,
                                  ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_BAKE_COLOR) ?
                                      "eevee_light_data" :
                                      "eevee_LightRenderData");
    }
    if (material_pass_uses_glsl_light_access) {
      info.define("MAT_GLSL_LIGHT_SHADOW_ACCESS");
      if (!has_shader_info_light_resources && !has_bsl_light_eval_resources) {
        add_create_info_and_reserve(info, slots, "eevee_ShadowRenderData");
      }
    }
    if (surface_pass_uses_glsl_light_access) {
      info.define("MAT_GLSL_LIGHT_SHADER_EVAL");
      info.define("LIGHT_SHADER_TEXTURE_EVAL");
      GPU_material_glsl_light_shader_eval_set(gpumat);
    }
  }
  if (use_planar_probe_data) {
    info.define("MAT_PLANAR_PROBE_ACCESS");
    /* Native plane resources are conditional on Forward lighting. The sampling node also
     * needs them in an otherwise unlit Deferred material. */
    add_create_info_and_reserve(info, slots, "eevee_LightprobePlaneRenderData");
    slots.reserve_sampler(PLANAR_PROBE_RADIANCE_TEX_SLOT);
    slots.reserve_sampler(PLANAR_PROBE_DEPTH_TEX_SLOT);
  }
  if (use_lightprobe_data && !pipeline_create_info_has_lightprobe_data) {
    add_create_info_and_reserve(info, slots, "eevee_LightprobeRenderData");
    if (pipeline_type == MAT_PIPE_BAKE_COLOR) {
      add_create_info_and_reserve(info, slots, "eevee_LightprobePlaneRenderData");
    }
  }

  if (GPU_material_has_node_shadow_cache(gpumat) &&
      ELEM(geometry_type, MAT_GEOM_MESH, MAT_GEOM_MESH_TESS) &&
      !GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) && !gbuffer_depth &&
      !gbuffer_coverage && !GPU_material_has_depth_offset_output(gpumat) &&
      probe_capture == MAT_PROBE_NONE)
  {
    if (ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR)) {
      info.define("MAT_NODE_SHADOW_CACHE");
      slots.reserve_slots(info);
      info.sampler(slots.get_next_sampler(), ImageType::Float2DArray, "node_shadow_cache_tx");
    }
    if (ELEM(pipeline_type, MAT_PIPE_PREPASS_DEFERRED, MAT_PIPE_PREPASS_DEFERRED_VELOCITY)) {
      info.define("MAT_NODE_SHADOW_CACHE_RECEIVER");
    }
  }

  const eGPUMaterialNPRFeature npr_features = GPU_material_npr_features_get(gpumat);
  if (npr_features & GPU_MAT_NPR_SPLIT_LIGHT) {
    info.define("MAT_NPR_SPLIT_LIGHT");
  }
  if (GPU_material_npr_capture_stage(gpumat)) {
    add_create_info_and_reserve(info, slots, "eevee_filter_npr_capture");
    if (npr_features & GPU_MAT_NPR_DEFERRED_LIGHT) {
      add_create_info_and_reserve(info, slots, "eevee_filter_npr_lighting");
    }
  }
  else if (pipeline_type == MAT_PIPE_FILTER) {
    add_create_info_and_reserve(info, slots, "eevee_filter_graph_inputs");
  }
  for (const int i : npr.region_queries.index_range()) {
    char name[32];
    SNPRINTF(name, "npr_region_%d_tx", i);
    info.sampler(slots.get_next_sampler(), ImageType::Int2D,
                 codegen_info.name_buffer.append_sampler_name(name));
  }
  for (const int i : IndexRange(npr.extra_inputs)) {
    char name[32];
    SNPRINTF(name, "npr_input_%d_tx", i);
    info.sampler(slots.get_next_sampler(), ImageType::Float2DArray,
                 codegen_info.name_buffer.append_sampler_name(name));
  }
  if (ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR) &&
      ELEM(probe_capture, MAT_PROBE_NONE, MAT_PROBE_PLANAR, MAT_PROBE_REFLECTION) && geometry_type == MAT_GEOM_MESH &&
      GPU_viewport_hardware_raytracing_support() &&
      (!GPU_material_has_shader_info_shadow_classification(gpumat) ||
       GPU_backend_get_type() == GPU_BACKEND_VULKAN) &&
      !gbuffer_depth && !gbuffer_coverage && !GPU_material_has_depth_offset_output(gpumat))
  {
    const char *shadow_request = "node_shader_info_hardware_shadow(";
    const GPUGraphOutput &graph = pipeline_type == MAT_PIPE_DEFERRED ? codegen.surface : codegen.npr;
    const bool npr_shadows = (npr_features & (GPU_MAT_NPR_SHADOW_STABLE |
                                             GPU_MAT_NPR_SHADOW_TEMPORAL |
                                             GPU_MAT_NPR_SHADOW_SOFT)) != 0;
    bool uses_hardware_shadow = npr_shadows ||
                                GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_SHADOW_ACCESS) ||
                                material_graph_serialized_contains(graph, shadow_request) ||
                                (evaluate_gbuffer_color &&
                                 material_graph_serialized_contains(color_graph, shadow_request));
    for (const GPUGraphOutput &graph : codegen.material_functions) {
      uses_hardware_shadow |= material_graph_serialized_contains(graph, shadow_request);
    }
    if (uses_hardware_shadow) {
      info.define("MAT_SHADER_INFO_HARDWARE_SHADOW");
      slots.reserve_slots(info);
      info.sampler(slots.get_next_sampler(), ImageType::Float2DArray,
                   "shader_info_hardware_visibility_tx");
      if (GPU_material_has_shader_info_cast_shadow(gpumat) &&
          GPU_backend_get_type() == GPU_BACKEND_VULKAN)
      {
        info.define("MAT_SHADER_INFO_HARDWARE_CAST_OVERLAP");
        info.sampler(slots.get_next_sampler(), ImageType::Float2DArray,
                     "shader_info_hardware_overlap_tx");
      }
      info.push_constant(gpu::shader::Type::int_t, "shader_info_hardware_shadow_layers");
    }
  }

  if (GPU_material_stencil_value_readable(gpumat)) {
    /* Use the same allocator as material textures, after all engine resources are known. A high
     * fixed binding can exceed the OpenGL texture-binding API limit even with few samplers. */
    slots.reserve_slots(info);
    info.sampler(slots.get_next_sampler(), ImageType::Uint2D, "stencil_value_tx");
  }
  if (GPU_material_stencil_surface_readable(gpumat)) {
    slots.reserve_slots(info);
    info.sampler(slots.get_next_sampler(), ImageType::Uint2D, "stencil_surface_value_tx");
    info.sampler(slots.get_next_sampler(), ImageType::Float2D, "stencil_surface_depth_tx");
    info.push_constant(gpu::shader::Type::int2_t, "stencil_surface_extent");
  }

  for (auto &resource : info.batch_resources_) {
    if (resource.bind_type == ShaderCreateInfo::Resource::BindType::SAMPLER) {
      resource.slot = slots.get_next_sampler();
    }
  }

  if ((GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
       GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT)) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_BAKE_COLOR))
  {
    info.define("MAT_NPR_LIGHTING");
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_BAKE_COLOR))
  {
    info.define("MAT_NPR_SHADER_INFO");
    info.define("LIGHT_SHADER_TEXTURE_EVAL");
  }

  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_DIFFUSE)) {
    info.define("MAT_DIFFUSE");
  }
  if (GPU_material_principled_npr_v2_has(gpumat)) {
    info.define("MAT_PRINCIPLED_NPR_V2");
  }
  if (GPU_material_surface_diffusion_has(gpumat) && pipeline_type == MAT_PIPE_DEFERRED &&
      probe_capture == MAT_PROBE_NONE)
  {
    /* Diffusion requires the main-view screen-space pass. Probe and forward pipelines preserve
     * the input material without writing a payload their GBuffer does not allocate. */
    info.define("MAT_NPR_SURFACE_DIFFUSION");
  }
  /* Local Color also evaluates direct highlights without emitting an NPR closure. */
  if (npr_features & GPU_MAT_NPR_FINITE_HIGHLIGHT) {
    info.define("MAT_NPR_FINITE_HIGHLIGHT");
  }
  if (npr_features & GPU_MAT_NPR_REFERENCE_HIGHLIGHT) {
    info.define("MAT_NPR_REFERENCE_HIGHLIGHT");
  }
  if (npr_features & GPU_MAT_NPR_SHARED_ENERGY) {
    info.define("MAT_NPR_SHARED_ENERGY");
  }
  if (npr_features & GPU_MAT_NPR_RIM_DEPTH) {
    info.define("MAT_NPR_DEPTH_RIM");
  }
  if (npr_features & GPU_MAT_NPR_MAP_PER_LIGHT) {
    info.define("MAT_NPR_MAP_PER_LIGHT");
  }
  if (npr_features & GPU_MAT_NPR_MAP_COMBINED) {
    info.define("MAT_NPR_MAP_COMBINED");
  }
  if (npr_features & GPU_MAT_NPR_MAP_TOTAL) {
    info.define("MAT_NPR_MAP_TOTAL");
  }
  if (npr_features & GPU_MAT_NPR_DRIVEN_RAMP) {
    info.define("MAT_NPR_DRIVEN_RAMP");
  }
  const eGPUMaterialNPRFeature npr_shadow = npr_features & (GPU_MAT_NPR_SHADOW_STABLE |
                                                            GPU_MAT_NPR_SHADOW_TEMPORAL |
                                                            GPU_MAT_NPR_SHADOW_SOFT);
  if (npr_shadow == GPU_MAT_NPR_FEATURE_NONE) {
    info.define("MAT_NPR_SHADOW_NONE");
  }
  else if (npr_shadow == GPU_MAT_NPR_SHADOW_STABLE) {
    info.define("MAT_NPR_SHADOW_ONLY_STABLE");
  }
  else if (npr_shadow == GPU_MAT_NPR_SHADOW_TEMPORAL) {
    info.define("MAT_NPR_SHADOW_ONLY_TEMPORAL");
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE)) {
    info.define("MAT_SUBSURFACE");
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACT)) {
    info.define("MAT_REFRACTION");
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSLUCENT)) {
    info.define("MAT_TRANSLUCENT");
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_GLOSSY)) {
    info.define("MAT_REFLECTION");
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_COAT)) {
    info.define("MAT_CLEARCOAT");
  }

  /* Allow to use Reverse-Z on OpenGL. Does nothing in other backend. */
  info.builtins(BuiltinBits::CLIP_CONTROL);

  std::stringstream global_vars;
  /* Interpolation of the material attributes of tessellated meshes. */
  std::stringstream tess_attr_interp;
  bool tess_attr_overflow = false;
  switch (geometry_type) {
    case MAT_GEOM_MESH_TESS: {
      /* Attributes are read from the mesh batch bound as storage buffers and interpolated into
       * global variables named after the vertex inputs, used by #attrib_load. */
      auto &codegen_info = *reinterpret_cast<GPUCodegenCreateInfo *>(codegen.create_info);
      int slot = MAT_TESS_ATTR_BUF_SLOT_FIRST;
      for (auto &input : vertex_inputs) {
        global_vars << input.type << " " << input.name << ";\n";
        if (slot > MAT_TESS_ATTR_BUF_SLOT_LAST) {
          tess_attr_overflow = true;
          continue;
        }
        char name[32];
        SNPRINTF(name, "vbo_%s[]", input.name.c_str());
        info.storage_buf(slot,
                         Qualifier::read,
                         "uint",
                         codegen_info.name_buffer.append_sampler_name(name),
                         Frequency::GEOMETRY);
        SNPRINTF(name, "gpu_attr_%d", slot);
        info.push_constant(gpu::shader::Type::int2_t,
                           codegen_info.name_buffer.append_sampler_name(name));
        SNPRINTF(name, "gpu_attr_%d_meta", slot);
        info.push_constant(gpu::shader::Type::int_t,
                           codegen_info.name_buffer.append_sampler_name(name));
        const std::string fetch = fmt::format(
            "gpu_attr_fetch_float4(vbo_{0}, gpu_attr_{1}, gpu_attr_{1}_meta, ",
            input.name.c_str(),
            slot);
        /* float(float4) is not a valid constructor. Swizzle, then construct. */
        const char *swizzle = "";
        switch (input.type) {
          case gpu::shader::Type::float_t:
          case gpu::shader::Type::int_t:
          case gpu::shader::Type::uint_t:
          case gpu::shader::Type::bool_t:
            swizzle = ".x";
            break;
          case gpu::shader::Type::float2_t:
          case gpu::shader::Type::int2_t:
          case gpu::shader::Type::uint2_t:
            swizzle = ".xy";
            break;
          case gpu::shader::Type::float3_t:
          case gpu::shader::Type::int3_t:
          case gpu::shader::Type::uint3_t:
            swizzle = ".xyz";
            break;
          default:
            break;
        }
        tess_attr_interp << "  " << input.name << " = " << input.type << "(" << fetch
                         << "vertices.x)" << swizzle << ") * weights.x + " << input.type << "("
                         << fetch << "vertices.y)" << swizzle << ") * weights.y + " << input.type
                         << "(" << fetch << "vertices.z)" << swizzle << ") * weights.z;\n";
        if (input.name == "orco") {
          /* An undeformed mesh has no ORCO VBO. Match the generic vertex attribute's W=1
           * sentinel so attr_load_orco uses MeshVertex::orco_default instead of constant .5. */
          tess_attr_interp << "  if (gpu_attr_" << slot << "_meta == 0) {\n"
                           << "    orco = float4(0.0f, 0.0f, 0.0f, 1.0f);\n"
                           << "  }\n";
        }
        slot++;
      }
      vertex_inputs.clear();
      break;
    }
    case MAT_GEOM_MESH:
      if (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) {
        /* If mesh has a volume output, it can receive volume grid attributes from smoke
         * simulation modifier. But the vertex shader might still need access to the vertex
         * attribute for displacement. */
        /* TODO(fclem): Eventually, we could add support for loading both. For now, remove the
         * vertex inputs after conversion (avoid name collision). */
        for (auto &input : vertex_inputs) {
          info.sampler(slots.get_next_sampler(), ImageType::Float3D, input.name, Frequency::BATCH);
        }
        vertex_inputs.clear();
        /* Volume materials require these for loading the grid attributes from smoke sims. */
        info.additional_info("draw_volume_infos");
      }
      else if (pipeline_type == MAT_PIPE_DECAL) {
        vertex_inputs.clear();
      }
      else if (fetch_triangle) {
        /* Reserve after all node dependencies have added their resources. */
        slots.reserve_slots(info);
        for (const auto &input : vertex_inputs) {
          if (input.name == "orco") {
            /* Match Nuru's generated-coordinate fallback. */
            continue;
          }
          const int slot = slots.get_next_storage();
          if (slot == -1) {
            break;
          }
          const std::string symbol = input.name == "a" ? "eevee_default_uv_attr" : input.name;
          char name[32];
          SNPRINTF(name, "%s[]", symbol.c_str());
          info.storage_buf(slot, Qualifier::read, "uint",
                           codegen_info.name_buffer.append_sampler_name(name), Frequency::GEOMETRY);
          SNPRINTF(name, "gpu_attr_%d", slot);
          info.push_constant(gpu::shader::Type::int2_t,
                             codegen_info.name_buffer.append_sampler_name(name));
          SNPRINTF(name, "gpu_attr_%d_meta", slot);
          info.push_constant(gpu::shader::Type::int_t,
                             codegen_info.name_buffer.append_sampler_name(name));
          hit_eval_attr_slots.add_new(std::string(input.name), slot);
          hit_eval_attr_symbols.add_new(std::string(input.name), symbol);
        }
        vertex_inputs.clear();
      }
      break;
    case MAT_GEOM_POINTCLOUD:
      /* Fall through to the curves case. */
      ATTR_FALLTHROUGH;
    case MAT_GEOM_GSPLAT:
      /* Fall through to the curves case. */
      ATTR_FALLTHROUGH;
    case MAT_GEOM_CURVES:
      /** Hair attributes come from sampler buffer. Transfer attributes to sampler. */
      for (auto &input : vertex_inputs) {
        if (input.name == "orco") {
          /** NOTE: Orco is generated from strand position for now. */
          global_vars << input.type << " " << input.name << ";\n";
        }
        else {
          info.sampler(
              slots.get_next_sampler(), ImageType::FloatBuffer, input.name, Frequency::BATCH);
        }
      }
      vertex_inputs.clear();
      break;
    case MAT_GEOM_WORLD:
    case MAT_GEOM_WORLD_SURFACE:
      if (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) {
        /* Even if world do not have grid attributes, we use dummy texture binds to pass correct
         * defaults. So we have to replace all attributes as samplers. */
        for (auto &input : vertex_inputs) {
          info.sampler(slots.get_next_sampler(), ImageType::Float3D, input.name, Frequency::BATCH);
        }
        vertex_inputs.clear();
      }
      /**
       * Only orco layer is supported by world and it is procedurally generated. These are here to
       * make the attribs_load function calls valid.
       */
      for (auto &input : vertex_inputs) {
        global_vars << input.type << " " << input.name << ";\n";
      }
      vertex_inputs.clear();
      break;
    case MAT_GEOM_VOLUME:
      /** Volume grid attributes come from 3D textures. Transfer attributes to samplers. */
      for (auto &input : vertex_inputs) {
        info.sampler(slots.get_next_sampler(), ImageType::Float3D, input.name, Frequency::BATCH);
      }
      vertex_inputs.clear();
      break;
  }

  for (auto &vert_in : vertex_inputs) {
    slots.set_vertex_input(vert_in.index);
    info.vertex_in(vert_in.index, vert_in.type, vert_in.name);
  }

  const bool support_volume_attributes = ELEM(geometry_type, MAT_GEOM_MESH, MAT_GEOM_VOLUME);
  const bool do_vertex_attrib_load =
      !ELEM(geometry_type, MAT_GEOM_WORLD, MAT_GEOM_WORLD_SURFACE, MAT_GEOM_VOLUME) &&
      (pipeline_type != MAT_PIPE_VOLUME_MATERIAL || !support_volume_attributes) &&
      !fetch_triangle && pipeline_type != MAT_PIPE_DECAL;

  if (!do_vertex_attrib_load && !info.vertex_out_interfaces_.is_empty()) {
    /* Codegen outputs only one interface. */
    const StageInterfaceInfo &iface = *info.vertex_out_interfaces_.first().iface;
    /* Globals the attrib_load() can write to when it is in the fragment shader. */
    global_vars << "struct " << iface.name << " {\n";
    for (const auto &inout : iface.inouts) {
      global_vars << "  " << inout.type << " " << inout.name << ";\n";
    }
    global_vars << "};\n";
    global_vars << iface.name << " " << iface.instance_name << ";\n";

    info.vertex_out_interfaces_.clear();
  }

  const char *domain_type_frag = "";
  const char *domain_type_vert = "";
  switch (geometry_type) {
    case MAT_GEOM_MESH:
    case MAT_GEOM_MESH_TESS:
      domain_type_frag = (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) ? "VolumePoint" :
                                                                       "MeshVertex";
      domain_type_vert = "MeshVertex";
      break;
    case MAT_GEOM_GSPLAT:
      /* Fall through to point-clouds, reuse their attribute domain. */
      ATTR_FALLTHROUGH;
    case MAT_GEOM_POINTCLOUD:
      domain_type_frag = (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) ? "VolumePoint" :
                                                                       "PointCloudPoint";
      domain_type_vert = "PointCloudPoint";
      break;
    case MAT_GEOM_CURVES:
      domain_type_frag = (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) ? "VolumePoint" :
                                                                       "CurvesPoint";
      domain_type_vert = "CurvesPoint";
      break;
    case MAT_GEOM_WORLD:
    case MAT_GEOM_WORLD_SURFACE:
      domain_type_frag = (pipeline_type == MAT_PIPE_VOLUME_MATERIAL) ? "VolumePoint" :
                                                                       "WorldPoint";
      domain_type_vert = "WorldPoint";
      break;
    case MAT_GEOM_VOLUME:
      domain_type_frag = domain_type_vert = "VolumePoint";
      break;
  }

  std::stringstream attr_load;
  attr_load << "{\n";
  if (pipeline_type == MAT_PIPE_DECAL) {
    domain_type_frag = "DecalPoint";
    for (const GPUMaterialAttribute &attr : GPU_material_attributes(gpumat)) {
      attr_load << "  var_attrs.v" << attr.id << " = ";
      if (attr.type == CD_ORCO) {
        attr_load << "domain.uvw";
      }
      else if (attr.type == CD_TANGENT) {
        attr_load << "domain.tangent";
      }
      else if (attr.is_hair_length || attr.is_hair_intercept) {
        attr_load << "0.0";
      }
      else if (attr.type == CD_AUTO_FROM_NAME && attr.name[0] == '\0' && !attr.is_default_color) {
        attr_load << "float4(domain.uvw.xy, 0.0, 1.0)";
      }
      else {
        attr_load << "float4(0.0)";
      }
      attr_load << ";\n";
    }
  }
  else if (fetch_triangle) {
    domain_type_frag = "HitMeshVertex";
    if (is_hit_eval_mesh) {
      domain_type_vert = domain_type_frag;
    }
    for (const GPUMaterialAttribute &attr : GPU_material_attributes(gpumat)) {
      const int *slot = hit_eval_attr_slots.lookup_ptr(std::string(attr.input_name));
      if (attr.type == CD_ORCO && slot == nullptr) {
        attr_load << "  var_attrs.v" << attr.id << " = domain.mesh.orco_default;\n";
        continue;
      }
      if (slot == nullptr) {
        continue;
      }
      const char *loader = attr.type == CD_TANGENT ? "hit_attr_load_tangent" :
                           attr.is_hair_length || attr.is_hair_intercept ? "hit_attr_load_float" :
                                                                         "hit_attr_load_float4";
      attr_load << "  var_attrs.v" << attr.id << " = " << loader << "(domain, "
                << hit_eval_attr_symbols.lookup(std::string(attr.input_name)) << ", gpu_attr_"
                << *slot << ", gpu_attr_" << *slot << "_meta, " << attr.id << ");\n";
    }
  }
  else if (GPU_material_npr_capture_stage(gpumat)) {
    int index = 0;
    for (const GPUMaterialAttribute &attr : GPU_material_attributes(gpumat)) {
      attr_load << "  var_attrs.v" << attr.id << " = filter_surface_attribute(" << index++ << ")"
                << (attr.type == CD_ORCO ? ".xyz" : "") << ";\n";
    }
  }
  else {
    attr_load << (!codegen.attr_load.empty() ? codegen.attr_load : "");
  }
  attr_load << "}\n\n";

  const bool use_vertex_displacement = pipeline_type != MAT_PIPE_ORTHO_DECAL &&
                                       !world_surface && !codegen.displacement.empty() &&
                                       (displacement_type != MAT_DISPLACEMENT_BUMP) &&
                                       !ELEM(geometry_type, MAT_GEOM_WORLD, MAT_GEOM_VOLUME);
  const bool use_tessellation_graph = (geometry_type == MAT_GEOM_MESH_TESS) &&
                                      codegen.tessellation.has_value() &&
                                      !codegen.tessellation->empty();
  if (geometry_type == MAT_GEOM_MESH_TESS) {
    /* Shade tessellated meshes using the normal of the displaced surface instead of bump. */
    ShaderTessellationSettings tessellation_settings;
    if (use_vertex_displacement &&
        material_tessellation_settings_get(GPU_material_get_material(gpumat),
                                           tessellation_settings) &&
        tessellation_settings.normal_mode == SHD_TESSELLATION_NORMAL_GEOMETRY)
    {
      info.define("TESS_NORMAL_GEOMETRY");
    }
    if (tess_attr_overflow) {
      std::cerr << "Error: EEVEE: Tessellated material " << GPU_material_get_name(gpumat)
                << " uses too many attributes." << std::endl;
      /* Fail the shader compilation explicitly, rather than reading unbound buffers. */
      info.vertex_source_generated += "\n#error Tessellated material attribute limit exceeded\n";
    }
  }
  if (use_vertex_displacement && geometry_type == MAT_GEOM_MESH) {
    /* Shade displaced meshes with the normal of the displaced surface, not the displacement
     * height field approximation (which is only meaningful along the surface normal). */
    info.define("MAT_DISPLACEMENT_GEOM_NORMAL");
  }

  std::stringstream vert_gen, frag_gen;

  if (do_vertex_attrib_load) {
    vert_gen << global_vars.str() << "void attrib_load(" << domain_type_vert << " domain)"
             << attr_load.str();
  }
  else {
    vert_gen << "void attrib_load(" << domain_type_vert << " domain) {}\n"; /* Placeholder. */
  }
  if (do_vertex_attrib_load) {
    frag_gen << "void attrib_load(" << domain_type_frag << " domain) {}\n"; /* Placeholder. */
  }
  else {
    const char *load_function = world_surface ? "attrib_load_world_surface" : "attrib_load";
    frag_gen << global_vars.str() << "void " << load_function << "(" << domain_type_frag
             << " domain)" << attr_load.str();
  }

  /* Bit of a workaround. Make sure that the nodetree UBO is part of the eevee_node_tree
   * interface and not the interface with the shader name. */
  for (auto &res : info.batch_resources_) {
    res.info_name = "eevee_node_tree";
  }
  for (auto &res : info.pass_resources_) {
    res.info_name = "eevee_node_tree";
  }
  for (auto &res : info.geometry_resources_) {
    res.info_name = "eevee_node_tree";
  }

  std::string generated_resource_header = info.typedef_source_generated;
  /* Insert resource declaration after types declaration. */
  generated_resource_header += "#ifdef CREATE_INFO_RES_PASS_eevee_node_tree\n";
  generated_resource_header += "CREATE_INFO_RES_PASS_eevee_node_tree\n";
  generated_resource_header += "#endif\n";
  generated_resource_header += "#ifdef CREATE_INFO_RES_BATCH_eevee_node_tree\n";
  generated_resource_header += "CREATE_INFO_RES_BATCH_eevee_node_tree\n";
  generated_resource_header += "#endif\n";
  generated_resource_header += "#ifdef CREATE_INFO_RES_GEOMETRY_eevee_node_tree\n";
  generated_resource_header += "CREATE_INFO_RES_GEOMETRY_eevee_node_tree\n";
  generated_resource_header += "#endif\n";
  generated_resource_header += "\n";

  info.generated_sources.append({"eevee_nodetree_type.bsl.hh", {}, generated_resource_header});
  info.generated_sources.append({"gpu_shader_material_interface.bsl.hh", {}, ""});

  {
    Set<StringRefNull> generated_dependencies;
    Vector<uint8_t> emitted_generated_sources(source_cache.size(), 0);
    std::stringstream generated_source_block;

    generated_dependencies.add("eevee_geom_types_lib.bsl.hh");
    generated_dependencies.add("eevee_nodetree_lib.bsl.hh");
    generated_dependencies.add("eevee_bevel_lib.bsl.hh");
    if (uses_referenced_object_data || uses_glsl_light_access) {
      generated_dependencies.add("draw_referenced_object_lib.glsl");
    }
    if (use_vertex_displacement) {
      material_graph_dependencies_append(source_cache,
                                         codegen.displacement.dependencies,
                                         generated_dependencies,
                                         emitted_generated_sources,
                                         generated_source_block);
    }
    if (use_tessellation_graph) {
      material_graph_dependencies_append(source_cache,
                                         codegen.tessellation->dependencies,
                                         generated_dependencies,
                                         emitted_generated_sources,
                                         generated_source_block);
    }

    if (use_vertex_displacement || use_tessellation_graph) {
      for (const auto &graph : codegen.material_functions) {
        material_graph_dependencies_append(source_cache,
                                           graph.dependencies,
                                           generated_dependencies,
                                           emitted_generated_sources,
                                           generated_source_block);
      }
    }
    vert_gen << generated_source_block.str();
    if (use_vertex_displacement || use_tessellation_graph) {
      for (const auto &graph : codegen.material_functions) {
        vert_gen << graph.serialized;
      }
    }
    vert_gen << "#line 1 \"" __FILE__ "\"\n";
    vert_gen << "#line " STRINGIFY(__LINE__) "\n";
    vert_gen << "float3 nodetree_displacement(KernelGlobals kg, _ref(ShadingData, sd))\n";
    vert_gen << "{\n";
    vert_gen << ((use_vertex_displacement) ? codegen.displacement.serialized :
                                             "return float3(0);\n");
    vert_gen << "}\n\n";

    if (geometry_type == MAT_GEOM_MESH_TESS) {
      /* Packed settings of the Tessellation Control node. Defaults to no subdivision. */
      vert_gen << "float4 nodetree_tessellation(KernelGlobals kg, _ref(ShadingData, sd))\n";
      vert_gen << "{\n";
      vert_gen << (use_tessellation_graph ? codegen.tessellation->serialized :
                                            "return float4(17.0f, 0.0f, 0.0f, 0.0f);\n");
      vert_gen << "}\n\n";
      vert_gen << "void tess_attr_interp(uint3 vertices, float3 weights)\n";
      vert_gen << "{\n";
      vert_gen << tess_attr_interp.str();
      vert_gen << "}\n\n";
    }

    info.generated_sources.append(
        {"eevee_nodetree_vert_lib.bsl.hh",
         material_dependencies_finalize(generated_dependencies),
         vert_gen.str()});
  }

  if (pipeline_type != MAT_PIPE_VOLUME_OCCUPANCY) {
    Set<StringRefNull> dependencies_set;
    if (fetch_triangle) {
      dependencies_set.add("eevee_hit_attr_lib.glsl");
    }
    if (is_hit_eval_mesh) {
      dependencies_set.add("eevee_surf_hit_eval_frag.glsl");
    }
    Vector<uint8_t> emitted_generated_sources(source_cache.size(), 0);
    std::stringstream generated_source_block;
    dependencies_set.add("eevee_nodetree_type.bsl.hh");
    const bool pipeline_uses_light_eval =
        (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT)) &&
        ELEM(pipeline_type,
             MAT_PIPE_DEFERRED,
             MAT_PIPE_DEFERRED_NPR,
             MAT_PIPE_FORWARD,
             MAT_PIPE_BAKE_COLOR);
    if (material_shadow_query) {
      dependencies_set.add("eevee_material_shadow.bsl.hh");
    }
    if (pipeline_uses_light_eval || material_pass_uses_glsl_light_access) {
      dependencies_set.add("eevee_light_eval.bsl.hh");
      dependencies_set.add("eevee_light_iter.bsl.hh");
      dependencies_set.add("eevee_light_lib.bsl.hh");
    }
    if (uses_glsl_light_access) {
      dependencies_set.add("eevee_light_iter.bsl.hh");
      dependencies_set.add("eevee_light_lib.bsl.hh");
      dependencies_set.add("eevee_shadow_tracing.bsl.hh");
    }
    if (material_pass_uses_glsl_light_access) {
      dependencies_set.add("eevee_shadow_tracing.bsl.hh");
    }
    if (use_planar_probe_data) {
      dependencies_set.add("eevee_lightprobe_plane.bsl.hh");
      dependencies_set.add("eevee_reverse_z_lib.bsl.hh");
    }
    if (use_lightprobe_data || pipeline_type == MAT_PIPE_DEFERRED_NPR) {
      dependencies_set.add("eevee_lightprobe.bsl.hh");
    }
    dependencies_set.add("eevee_geom_types_lib.bsl.hh");
    dependencies_set.add("eevee_nodetree_lib.bsl.hh");
    dependencies_set.add("eevee_bevel_lib.bsl.hh");
    if (uses_referenced_object_data || uses_glsl_light_access) {
      dependencies_set.add("draw_referenced_object_lib.glsl");
    }
    if (has_outline_output) {
      dependencies_set.add("eevee_outline_lib.glsl");
    }
    /* BSL owns the stage interfaces; retain the existing NPR/filter/bake evaluator libraries. */
    if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
      dependencies_set.add("eevee_surf_deferred_npr_frag.glsl");
    }
    if (pipeline_type == MAT_PIPE_BAKE_COLOR) {
      dependencies_set.add("eevee_surf_bake_color_frag.glsl");
    }
    if (pipeline_type == MAT_PIPE_FILTER) {
      if (GPU_material_npr_capture_stage(gpumat) && (npr_features & GPU_MAT_NPR_DEFERRED_LIGHT)) {
        dependencies_set.add("eevee_deferred_combine_lib.glsl");
      }
      dependencies_set.add("eevee_filter_material_frag.glsl");
    }
    if (world_surface) {
      dependencies_set.add("eevee_attributes_world_lib.bsl.hh");
    }

    for (const auto &graph : codegen.material_functions) {
      material_graph_dependencies_append(source_cache,
                                         graph.dependencies,
                                         dependencies_set,
                                         emitted_generated_sources,
                                         generated_source_block);
    }
    if (!codegen.displacement.empty()) {
      material_graph_dependencies_append(source_cache,
                                         codegen.displacement.dependencies,
                                         dependencies_set,
                                         emitted_generated_sources,
                                         generated_source_block);
    }
    if (emit_surface_dependencies) {
      material_graph_dependencies_append(source_cache,
                                         codegen.surface.dependencies,
                                         dependencies_set,
                                         emitted_generated_sources,
                                         generated_source_block);
    }
    material_graph_dependencies_append(source_cache,
                                       codegen.npr.dependencies,
                                       dependencies_set,
                                       emitted_generated_sources,
                                       generated_source_block);
    if (!codegen.filter_outputs.is_empty()) {
      for (const GPUGraphOutput &filter_output : codegen.filter_outputs) {
        material_graph_dependencies_append(source_cache,
                                           filter_output.dependencies,
                                           dependencies_set,
                                           emitted_generated_sources,
                                           generated_source_block);
      }
    }
    else {
      material_graph_dependencies_append(source_cache,
                                         codegen.filter.dependencies,
                                         dependencies_set,
                                         emitted_generated_sources,
                                         generated_source_block);
    }
    material_graph_dependencies_append(source_cache,
                                       codegen.thickness.dependencies,
                                       dependencies_set,
                                       emitted_generated_sources,
                                       generated_source_block);
    if (depth_offset_supported) {
      material_graph_dependencies_append(source_cache,
                                         codegen.depth_offset->dependencies,
                                         dependencies_set,
                                         emitted_generated_sources,
                                         generated_source_block);
    }
    const bool gbuffer_graph_used[GPU_GBUFFER_OUTPUT_COUNT] = {
        evaluate_unlit, gbuffer_depth, gbuffer_normal && !gbuffer_sky, gbuffer_coverage,
        evaluate_external && external_add, evaluate_external && external_mix};
    for (int i = 0; i < GPU_GBUFFER_OUTPUT_COUNT; ++i) {
      if (gbuffer_graph_used[i]) {
        material_graph_dependencies_append(source_cache,
                                           codegen.gbuffer[i].dependencies,
                                           dependencies_set,
                                           emitted_generated_sources,
                                           generated_source_block);
      }
    }
    material_graph_dependencies_append(source_cache,
                                       codegen.volume.dependencies,
                                       dependencies_set,
                                       emitted_generated_sources,
                                       generated_source_block);

    frag_gen << generated_source_block.str();
    for (const auto &graph : codegen.material_functions) {
      frag_gen << graph.serialized;
    }

    const char *gbuffer_functions[GPU_GBUFFER_OUTPUT_COUNT] = {
        "float4 nodetree_gbuffer_color",
        "float nodetree_gbuffer_depth",
        "float3 nodetree_gbuffer_normal",
        "float nodetree_gbuffer_coverage",
        "float4 nodetree_gbuffer_color",
        "float4 nodetree_gbuffer_color",
    };
    for (int i = 0; i < GPU_GBUFFER_OUTPUT_COUNT; ++i) {
      if (gbuffer_graph_used[i]) {
        frag_gen << gbuffer_functions[i] << "(KernelGlobals kg, _ref(ShadingData, sd))\n{\n";
        frag_gen << codegen.gbuffer[i].serialized << "}\n\n";
      }
    }

    if (!codegen.displacement.empty() && !outline_shell) {
      /* Bump displacement. Needed to recompute normals after displacement.
       * With #TESS_NORMAL_GEOMETRY, computes the normal of the displaced surface instead. */
      info.define("MAT_DISPLACEMENT_BUMP");

      frag_gen << "#line 1 \"" __FILE__ "\"\n";
      frag_gen << "#line " STRINGIFY(__LINE__) "\n";
      frag_gen << "float3 nodetree_displacement(KernelGlobals kg, _ref(ShadingData, sd))\n";
      frag_gen << "{\n";
      frag_gen << codegen.displacement.serialized;
      frag_gen << "}\n\n";
    }

    /* Improve error logging. */
    frag_gen << "#line 1 \"" __FILE__ "\"\n";
    frag_gen << "#line " STRINGIFY(__LINE__) "\n";

    frag_gen << "Closure nodetree_surface(KernelGlobals kg, _ref(ShadingData, sd), float "
                "closure_rand)\n";
    frag_gen << "{\n";
    frag_gen << "  closure_weights_reset(kg, sd, closure_rand);\n";
    const GPUGraphOutput &surface_graph = codegen.outline_shell_surface.has_value() ?
                                              *codegen.outline_shell_surface :
                                              codegen.surface;
    if (gbuffer_color) {
      if (evaluate_gbuffer_auxiliary) {
        frag_gen << "  float3 color = nodetree_gbuffer_color(kg, sd).rgb;\n";
        if (codegen.gbuffer_auxiliary.has_value() && !codegen.gbuffer_auxiliary->empty()) {
          frag_gen << "  closure_weights_reset(kg, sd, closure_rand);\n";
          frag_gen << codegen.gbuffer_auxiliary->serialized;
        }
        frag_gen << "  closure_weights_reset(kg, sd, closure_rand);\n"
                    "  sd.emission = color;\n";
      }
      frag_gen << "  return Closure(0);\n";
    }
    else {
      frag_gen << surface_graph.serialized_or_default("return Closure(0);\n");
    }
    frag_gen << "}\n\n";

    if (codegen.outline_shell_aov.has_value()) {
      frag_gen << "void nodetree_outline_shell_aov(KernelGlobals kg, _ref(ShadingData, sd), float closure_rand)\n{\n";
      frag_gen << "closure_weights_reset(kg, sd, closure_rand);\n";
      frag_gen << codegen.outline_shell_aov->serialized_or_default("");
      frag_gen << "}\n\n";
    }

    frag_gen << "float4 nodetree_npr(KernelGlobals kg, _ref(ShadingData, sd))\n";
    frag_gen << "{\n";
    if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
      for (const GPUMaterialAttribute &attr : GPU_material_attributes(gpumat)) {
        if (attr.surface_layer != 0) {
          frag_gen << "  imageStore(rp_color_img, int3(int2(gl_FragCoord.xy), "
                   << "imageSize(rp_color_img).z - " << attr.surface_layer << "), "
                   << (attr.type == CD_ORCO ? "float4(" : "") << "var_attrs.v" << attr.id
                   << (attr.type == CD_ORCO ? ", 1.0f)" : "") << ");\n";
        }
      }
    }
    frag_gen << codegen.npr.serialized_or_default("return float4(0.0f);\n");
    frag_gen << "}\n\n";

    Vector<GPUGraphOutput> filter_outputs;
    if (!codegen.filter_outputs.is_empty()) {
      filter_outputs = codegen.filter_outputs;
    }
    else {
      filter_outputs.append(codegen.filter);
    }
    for (const int i : filter_outputs.index_range()) {
      frag_gen << "float4 nodetree_filter_output_" << i
               << "(KernelGlobals kg, _ref(ShadingData, sd))\n";
      frag_gen << "{\n";
      frag_gen << filter_outputs[i].serialized_or_default("return float4(0.0f);\n");
      frag_gen << "}\n\n";
    }
    frag_gen << "float4 nodetree_filter(KernelGlobals kg, _ref(ShadingData, sd))\n";
    frag_gen << "{\n";
    frag_gen << "  return nodetree_filter_output_0(kg, sd);\n";
    frag_gen << "}\n\n";
    if (pipeline_type == MAT_PIPE_FILTER) {
      frag_gen << "float3 filter_input_region(int index, int2 p) {\n";
      for (const int i : npr.region_queries.index_range()) {
        frag_gen << "  if (index == " << npr.region_queries[i] << ") {\n"
                 << "    int2 q = texelFetch(npr_region_" << i << "_tx, p, 0).xy;\n"
                 << "    return q.x == 32767 ? float3(0.0f) : float3(float2(q), 2.0f);\n  }\n";
      }
      frag_gen << "  return float3(0.0f);\n}\n";
      /* Statically named samplers keep each producer's native grid on both GPU backends. */
      frag_gen << "float4 filter_local_fetch(float2 uv, int index) {\n";
      for (const int i : IndexRange(npr.extra_inputs)) {
        frag_gen << "  if (index / FILTER_GRAPH_OUTPUT_MAX == " << i + 1 << ") {\n"
                 << "    return textureLod(npr_input_" << i
                 << "_tx, float3(uv, float(index % FILTER_GRAPH_OUTPUT_MAX)), 0.0f);\n  }\n";
      }
      frag_gen << "  return textureLod(filter_graph_input_tx, float3(uv, float(index)), 0.0f);\n}\n";
    }
    frag_gen << "void nodetree_filter_outputs(KernelGlobals kg, _ref(ShadingData, sd))\n";
    frag_gen << "{\n";
    frag_gen << "#if defined(MAT_FILTER)\n";
    if (GPU_material_npr_capture_stage(gpumat)) {
      frag_gen << "  if (filter_local_passthrough()) { return; }\n";
      frag_gen << "  filter_surface_init(sd);\n";
    }
    for (const int i : filter_outputs.index_range()) {
      if (GPU_material_npr_capture_stage(gpumat)) {
        frag_gen << "  float4 filter_result_" << i << " = nodetree_filter_output_" << i
                 << "(kg, sd);\n";
        frag_gen << "  float4 filter_store_" << i << " = float4(filter_result_" << i
                 << ".rgb, saturate(filter_result_" << i << ".a));\n";
        if (!npr.raw_data) {
          frag_gen << "  filter_store_" << i << ".rgb *= filter_store_" << i << ".a;\n";
        }
        frag_gen << "  imageStore(filter_graph_output_img, int3(int2(gl_FragCoord.xy), " << i
                 << "), filter_store_" << i << ");\n";
        if (i == 0) {
          frag_gen << "  out_color = filter_store_0;\n";
        }
      }
      else {
        frag_gen << "  if (filter_output_index == " << i << ") {\n"
                 << "    out_color = nodetree_filter_output_" << i << "(kg, sd);\n"
                 << "    if (!filter_output_data) { out_color.a = saturate(out_color.a); }\n"
                 << "    return;\n"
                 << "  }\n";
      }
    }
    if (filter_outputs.is_empty()) {
      frag_gen << "  out_color = float4(0.0f, 1.0f, 1.0f, 1.0f);\n";
    }
    frag_gen << "#endif\n";
    frag_gen << "}\n\n";

    frag_gen << "float " << (query_thickness && material_shadow_query ? "unamended_thickness" :
                                                                     "nodetree_thickness")
             << "(KernelGlobals kg, _ref(ShadingData, sd))\n";
    frag_gen << "{\n";
    if (codegen.thickness.empty()) {
      /* Check presence of closure needing thickness to not add mandatory dependency on obinfos. */
      if (!GPU_material_flag_get(
              gpumat, GPU_MATFLAG_SUBSURFACE | GPU_MATFLAG_REFRACT | GPU_MATFLAG_TRANSLUCENT))
      {
        frag_gen << "return 0.0;\n";
      }
      else {
        /* TODO(fclem): Should use `to_scale` but the gpu_shader_math_matrix_lib.glsl isn't
         * included everywhere yet. */
        frag_gen << "ObjectMatrices obj = _object_matrices_get(kg, sd);\n";
        frag_gen << "float3 ob_scale;\n";
        frag_gen << "ob_scale.x = length(obj.model[0].xyz);\n";
        frag_gen << "ob_scale.y = length(obj.model[1].xyz);\n";
        frag_gen << "ob_scale.z = length(obj.model[2].xyz);\n";
        frag_gen << "ObjectInfos infos = _object_infos_get(kg, sd);\n";
        frag_gen << "float3 ls_dimensions = safe_rcp(abs(infos.orco_mul.xyz));\n";
        frag_gen << "float3 ws_dimensions = ob_scale * ls_dimensions;\n";
        /* Choose the minimum axis so that cuboids are better represented. */
        frag_gen << "return reduce_min(ws_dimensions);\n";
      }
    }
    else {
      frag_gen << codegen.thickness.serialized;
    }
    frag_gen << "}\n\n";
    if (query_thickness && material_shadow_query) {
      frag_gen << "float nodetree_thickness(KernelGlobals kg, _ref(ShadingData, sd)) {\n"
                  "return material_shadow_thickness(kg, sd, unamended_thickness(kg, sd));\n}\n";
    }

    if (has_depth_offset) {
      frag_gen << "float nodetree_depth_offset(KernelGlobals kg, _ref(ShadingData, sd))\n";
      frag_gen << "{\n";
      if (depth_offset_supported) {
        frag_gen << codegen.depth_offset->serialized_or_default("return 0.0f;\n");
      }
      else {
        frag_gen << "return 0.0f;\n";
      }
      frag_gen << "}\n\n";
    }

    frag_gen << "Closure nodetree_volume(KernelGlobals kg, _ref(ShadingData, sd))\n";
    frag_gen << "{\n";
    frag_gen << "  closure_weights_reset(kg, sd, 0.0);\n";
    frag_gen << codegen.volume.serialized_or_default("return Closure(0);\n");
    frag_gen << "}\n\n";

    info.generated_sources.append(
        {"eevee_nodetree_frag_lib.bsl.hh",
         material_dependencies_finalize(dependencies_set),
         frag_gen.str()});
  }

  const char *material_name = (info.name_.c_str() + 2);
  /* Make shaders that have as too many attributes fail compilation and have correct error
   * report instead of raising an error. */
  if (slots.vertex_id_overflow()) {
    std::cerr << "Error: EEVEE: Material " << material_name << " uses too many attributes."
              << std::endl;
    /* Avoid assert in ShaderCreateInfo::finalize. */
    info.vertex_inputs_.clear();
  }
  /* Make shaders that have as too many samplers fail compilation and have correct error
   * report instead of raising an error. */
  if (slots.sampler_overflow()) {
    /* We ran out of binding slots. */
    std::cerr << fmt::format("Error: EEVEE: Material {} uses too many samplers. ({}/{})",
                             material_name,
                             slots.requested_sampler_count(),
                             GPU_max_textures())
              << std::endl;
    /* Avoid assert in ShaderCreateInfo::finalize. */
    info.batch_resources_.clear();
  }

  if (slots.storage_overflow()) {
    std::cerr << "Error: EEVEE: Hardware hit material " << material_name
              << " uses too many attribute storage buffers." << std::endl;
    /* Fail shader compilation explicitly, rather than replay uninitialized attributes. */
    info.fragment_source_generated += "\n#error HWRT material attribute storage limit exceeded\n";
  }

  material_create_info_pipelines_amend(geometry_type,
                                       pipeline_type,
                                       probe_capture,
                                       blender_mat,
                                       outline_shell,
                                       stencil_writer_surface,
                                       use_transparency,
                                       info);
  if (npr.output_format != RenderBuffers::color_format) {
    /* The filter image is inherited from the BSL resource table. Specialize only this pass. */
    info.finalize();
    for (auto &resource : info.pass_resources_) {
      if (resource.bind_type == ShaderCreateInfo::Resource::BindType::IMAGE &&
          resource.image.name == "filter_graph_output_img")
      {
        resource.image.format = npr.output_format;
        break;
      }
    }
  }
  if (pipeline_type == MAT_PIPE_PREPASS_DEFERRED_VELOCITY && material_shadow_query && query_depth) {
    info.finalize();
    for (auto *resources : {&info.pass_resources_, &info.batch_resources_, &info.geometry_resources_}) {
      for (auto &resource : *resources) {
        if (resource.bind_type == ShaderCreateInfo::Resource::BindType::STORAGE_BUFFER &&
            resource.info_name == "eevee_GeometryVelocity")
        {
          resource.slot = resource.slot == VELOCITY_INDIRECTION_BUF_SLOT ?
                              MATERIAL_SHADOW_VELOCITY_INDEX_SLOT :
                              MATERIAL_SHADOW_VELOCITY_FIRST_SLOT + resource.slot;
        }
      }
    }
  }
}

struct LightShaderPipelineInfo {
  eLightShaderPipeline pipeline_type;
  const char *create_info_name;
  const char *name_suffix;
  const char *error_label;
  uint64_t shader_uuid;
};

static const LightShaderPipelineInfo &light_shader_pipeline_info_get(
    const eLightShaderPipeline pipeline_type)
{
  static constexpr LightShaderPipelineInfo infos[] = {
      {eLightShaderPipeline::Surface,
       "eevee_light_shader",
       "_light_shader",
       "Light shader",
       0xEEAA0001u},
      {eLightShaderPipeline::Front,
       "eevee_light_shader_front",
       "_light_shader_front",
       "Front-layer light shader",
       0xEEAA0005u},
      {eLightShaderPipeline::Bake,
       "eevee_light_shader_bake",
       "_light_shader_bake",
       "Bake light shader",
       0xEEAA0006u},
      {eLightShaderPipeline::Volume,
       "eevee_light_shader_volume",
       "_light_shader_volume",
       "Volume light shader",
       0xEEAA0002u},
      {eLightShaderPipeline::Surfel,
       "eevee_light_shader_surfel",
       "_light_shader_surfel",
       "Surfel light shader",
       0xEEAA0003u},
      {eLightShaderPipeline::Uniform,
       "eevee_light_shader_uniform",
       "_light_shader_uniform",
       "Uniform light shader",
       0xEEAA0004u},
  };
  const int index = int(pipeline_type);
  BLI_assert(index >= 0 && index < ARRAY_SIZE(infos));
  if (index < 0 || index >= ARRAY_SIZE(infos)) {
    return infos[0];
  }
  BLI_assert(infos[index].pipeline_type == pipeline_type);
  return infos[index];
}

static void light_create_info_amend(GPUMaterial *gpumat,
                                    GPUCodegenOutput *codegen_,
                                    const LightShaderPipelineInfo &pipeline_info)
{
  using namespace blender::gpu::shader;

  GPUCodegenOutput &codegen = *codegen_;
  ShaderCreateInfo &info = *reinterpret_cast<ShaderCreateInfo *>(codegen.create_info);

  SlotAllocator slots;
  add_create_info_and_reserve(info, slots, pipeline_info.create_info_name);
  add_create_info_and_reserve(info, slots, "eevee_Uniform");
  const MaterialGeneratedSourceCache source_cache(gpumat);
  const bool uses_glsl_light_access =
      codegen.light_shader.has_value() &&
      material_graph_uses_glsl_light_access(source_cache, *codegen.light_shader);
  const bool uses_glsl_light_shadow =
      uses_glsl_light_access &&
      material_graph_uses_light_shadow(source_cache, *codegen.light_shader);
  if (uses_glsl_light_shadow ||
      (codegen.light_shader && material_graph_uses_shadow_map(source_cache, *codegen.light_shader)))
  {
    GPU_material_flag_set(gpumat, GPU_MATFLAG_RAW_SHADOW_MAP);
  }
  if (uses_glsl_light_access) {
    info.define("MAT_GLSL_LIGHT_ACCESS");
  }
  if (uses_glsl_light_shadow) {
    info.define("MAT_GLSL_LIGHT_SHADOW_ACCESS");
    add_create_info_and_reserve(info, slots, "eevee_shadow_data");
  }
  info.name_ += pipeline_info.name_suffix;

  /* Light graphs evaluate without mesh interfaces or surface closure storage. */
  for (const char *name : {"is_mesh",
                           "is_curves",
                           "is_pointcloud",
                           "is_gsplat",
                           "use_ambient_occlusion",
                           "use_hiz_data",
                           "use_velocity",
                           "use_transparency",
                           "use_clip_plane",
                           "use_diffuse",
                           "use_translucent",
                           "use_reflection",
                           "use_refraction",
                           "use_clearcoat",
                           "use_sss",
                           "use_aov_output",
                           "use_raycast",
                           "use_additional_data",
                           "is_volume_pipe",
                           "is_shadow_pipe",
                           "is_capture_pipe",
                           "is_occupancy_pipe",
                           "use_forward_lighting",
                           "use_lightprobe_data",
                           "use_screenspace_info",
                           "use_multi_viewport",
                           "use_barycentric"})
  {
    info.compilation_constant(gpu::shader::Type::bool_t, name, false);
  }
  info.compilation_constant(gpu::shader::Type::bool_t, "is_world", true);
  info.compilation_constant(
      gpu::shader::Type::bool_t, "use_lighting_nodes", uses_glsl_light_access);
  info.compilation_constant(gpu::shader::Type::int_t, "closure_bin_count", 0);
  info.compilation_constant(gpu::shader::Type::int_t, "closure_bin_len", 1);
  /* Light evaluation types still require non-empty arrays in light-access graphs. */
  info.compilation_constant(gpu::shader::Type::int_t, "light_closure_count_reflect", 1);
  info.compilation_constant(gpu::shader::Type::int_t, "light_closure_count_transmit", 1);
  add_create_info_and_reserve(info, slots, "KernelGlobals");

  slots.reserve_sampler_range(MATERIAL_TEXTURE_RESERVED_SLOT_FIRST,
                              MATERIAL_TEXTURE_RESERVED_SLOT_LAST_NO_EVAL);
  slots.reserve_sampler(LIGHT_SHADER_TEX_SLOT);

  for (auto &resource : info.batch_resources_) {
    if (resource.bind_type == ShaderCreateInfo::Resource::BindType::SAMPLER) {
      resource.slot = slots.get_next_sampler();
    }
  }

  for (auto &res : info.batch_resources_) {
    res.info_name = "eevee_node_tree";
  }
  for (auto &res : info.pass_resources_) {
    res.info_name = "eevee_node_tree";
  }
  for (auto &res : info.geometry_resources_) {
    res.info_name = "eevee_node_tree";
  }

  std::string generated_resource_header = info.typedef_source_generated;
  generated_resource_header += "#ifdef CREATE_INFO_RES_PASS_eevee_node_tree\n";
  generated_resource_header += "CREATE_INFO_RES_PASS_eevee_node_tree\n";
  generated_resource_header += "#endif\n";
  generated_resource_header += "#ifdef CREATE_INFO_RES_BATCH_eevee_node_tree\n";
  generated_resource_header += "CREATE_INFO_RES_BATCH_eevee_node_tree\n";
  generated_resource_header += "#endif\n";
  generated_resource_header += "#ifdef CREATE_INFO_RES_GEOMETRY_eevee_node_tree\n";
  generated_resource_header += "CREATE_INFO_RES_GEOMETRY_eevee_node_tree\n";
  generated_resource_header += "#endif\n";
  generated_resource_header += "\n";
  info.generated_sources.append({"eevee_nodetree_type.bsl.hh", {}, generated_resource_header});

  Set<StringRefNull> dependencies_set;
  Vector<uint8_t> emitted_generated_sources(source_cache.size(), 0);
  std::stringstream generated_source_block;
  dependencies_set.add("eevee_geom_types_lib.bsl.hh");
  dependencies_set.add("eevee_attributes_world_lib.bsl.hh");
  dependencies_set.add("eevee_light_lib.glsl");
  dependencies_set.add("eevee_nodetree_lib.bsl.hh");
  dependencies_set.add("eevee_bevel_lib.bsl.hh");
  if (GPU_material_uses_referenced_object_data(gpumat) || uses_glsl_light_access) {
    dependencies_set.add("draw_referenced_object_lib.glsl");
  }
  if (uses_glsl_light_shadow) {
    dependencies_set.add("eevee_shadow_tracing.bsl.hh");
  }
  if (codegen.light_shader.has_value()) {
    material_graph_dependencies_append(source_cache,
                                       codegen.light_shader->dependencies,
                                       dependencies_set,
                                       emitted_generated_sources,
                                       generated_source_block);
  }

  std::stringstream comp_gen;
  comp_gen << "void attrib_load(WorldPoint domain) {}\n\n";
  comp_gen << generated_source_block.str();
  comp_gen << "float4 nodetree_light_shader(KernelGlobals kg, _ref(ShadingData, sd))\n";
  comp_gen << "{\n";
  comp_gen << (codegen.light_shader.has_value() ?
                   codegen.light_shader->serialized_or_default("return float4(1.0f);\n") :
                   "return float4(1.0f);\n");
  comp_gen << "}\n\n";

  info.generated_sources.append({"eevee_nodetree_frag_lib.bsl.hh",
                                 material_dependencies_finalize(dependencies_set),
                                 comp_gen.str()});
  info.generated_sources.append({"gpu_shader_material_interface.bsl.hh", {}, ""});

  const char *material_name = (info.name_.c_str() + 2);
  if (slots.sampler_overflow()) {
    std::cerr << "Error: EEVEE: " << pipeline_info.error_label << " " << material_name
              << " uses too many samplers." << std::endl;
    info.batch_resources_.clear();
  }
}

struct CallbackThunk {
  ShaderModule *shader_module;
  blender::Material *default_mat;
  NPRShaderOptions npr = {};
  bool allow_hardware_shadows = true;
};

/* WATCH: This can be called from another thread! Needs to not touch the shader module in any
 * thread unsafe manner. */
static void codegen_callback(void *void_thunk, GPUMaterial *mat, GPUCodegenOutput *codegen)
{
  CallbackThunk *thunk = static_cast<CallbackThunk *>(void_thunk);
  thunk->shader_module->material_create_info_amend(
      mat, codegen, thunk->npr, thunk->allow_hardware_shadows);
}

static void light_codegen_callback(void *void_thunk, GPUMaterial *mat, GPUCodegenOutput *codegen)
{
  const LightShaderPipelineInfo *pipeline_info = static_cast<const LightShaderPipelineInfo *>(
      void_thunk);
  light_create_info_amend(mat, codegen, *pipeline_info);
}

static GPUPass *pass_replacement_cb(void *void_thunk, GPUMaterial *mat)
{
  using namespace blender::gpu::shader;

  CallbackThunk *thunk = static_cast<CallbackThunk *>(void_thunk);

  const blender::Material *blender_mat = GPU_material_get_material(mat);

  uint64_t shader_uuid = GPU_material_uuid_get(mat);

  eMaterialPipeline pipeline_type;
  eMaterialGeometry geometry_type;
  eMaterialDisplacement displacement_type;
  eMaterialThickness thickness_type;
  eMaterialProbe probe_capture;
  bool transparent_shadows;
  bool use_outline;
  bool depth_offset_affect_lighting;
  bool outline_shell;
  material_type_from_shader_uuid(shader_uuid,
                                 pipeline_type,
                                 geometry_type,
                                 displacement_type,
                                 thickness_type,
                                 probe_capture,
                                 transparent_shadows,
                                 use_outline,
                                 depth_offset_affect_lighting,
                                 outline_shell);
  UNUSED_VARS(depth_offset_affect_lighting, outline_shell);

  bool is_shadow_pass = pipeline_type == eMaterialPipeline::MAT_PIPE_SHADOW;
  bool is_prepass = ELEM(pipeline_type,
                         eMaterialPipeline::MAT_PIPE_PREPASS_DEFERRED,
                         eMaterialPipeline::MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
                         eMaterialPipeline::MAT_PIPE_PREPASS_OVERLAP,
                         eMaterialPipeline::MAT_PIPE_PREPASS_FORWARD,
                         eMaterialPipeline::MAT_PIPE_PREPASS_FORWARD_VELOCITY,
                         eMaterialPipeline::MAT_PIPE_PREPASS_PLANAR);

  bool has_vertex_displacement = GPU_material_has_displacement_output(mat) &&
                                 displacement_type != eMaterialDisplacement::MAT_DISPLACEMENT_BUMP;
  bool has_transparency = outline_shell ? GPU_material_outline_shell_has_alpha(mat) :
                                          GPU_material_flag_get(mat, GPU_MATFLAG_TRANSPARENT) ||
                                              geometry_type == MAT_GEOM_GSPLAT;
  bool has_shadow_transparency = has_transparency && transparent_shadows;
  bool has_raytraced_transmission = blender_mat && (blender_mat->blend_flag & MA_BL_SS_REFRACTION);
  bool has_raycast = GPU_material_flag_get(mat, GPU_MATFLAG_RAYCAST);
  bool has_depth_offset = GPU_material_has_depth_offset_output(mat);
  const bool writes_gbuffer_prepass = GPU_material_has_gbuffer_output(mat, GPU_GBUFFER_DEPTH) ||
                                      GPU_material_has_gbuffer_output(mat, GPU_GBUFFER_NORMAL) ||
                                      GPU_material_has_gbuffer_output(mat, GPU_GBUFFER_COVERAGE);

  /* Tessellated geometry reads its settings from the material uniforms and must be identical
   * in every pass. */
  const bool is_tessellated = geometry_type == MAT_GEOM_MESH_TESS;
  bool can_use_default = !is_tessellated &&
                         ((is_shadow_pass &&
                           (!has_vertex_displacement && !has_shadow_transparency)) ||
                          (is_prepass && (!has_vertex_displacement && !has_transparency &&
                                          !has_raytraced_transmission && !has_raycast &&
                                          !has_depth_offset && !writes_gbuffer_prepass)));
  if (can_use_default) {
    ShaderModule::MaterialShaderRequest default_req;
    default_req.pipeline_type = pipeline_type;
    default_req.geometry_type = geometry_type;
    default_req.probe_capture = probe_capture;
    default_req.use_outline = use_outline;
    default_req.allow_hardware_shadows = thunk->allow_hardware_shadows;
    GPUMaterial *mat = thunk->shader_module->material_shader_get(
        thunk->default_mat, thunk->default_mat->nodetree, default_req);
    return GPU_material_get_pass(mat);
  }

  return nullptr;
}

static uint64_t material_evaluation_id()
{
  const Depsgraph *depsgraph = DRW_context_get()->depsgraph;
  return depsgraph ? DEG_get_update_count(depsgraph) : 0;
}

static void store_node_tree_errors(GPUMaterialFromNodeTreeResult &material_from_tree)
{
  Depsgraph *depsgraph = DRW_context_get()->depsgraph;
  if (!depsgraph) {
    return;
  }
  if (!DEG_is_active(depsgraph)) {
    return;
  }
  for (const GPUMaterialFromNodeTreeResult::Error &error : material_from_tree.errors) {
    const bNodeTree &tree = error.node->owner_tree();
    if (const bNodeTree *tree_orig = DEG_get_original(&tree)) {
      std::lock_guard lock(tree_orig->runtime->shader_node_errors_mutex);
      tree_orig->runtime->shader_node_errors.lookup_or_add_default(error.node->identifier)
          .add({nodes::NodeWarningType(error.type), error.message});
    }
  }
}

static bool pipeline_supports_material_hardware_shadows(const eMaterialPipeline pipeline_type)
{
  return ELEM(pipeline_type,
              MAT_PIPE_FORWARD,
              MAT_PIPE_DEFERRED,
              MAT_PIPE_DEFERRED_NPR,
              MAT_PIPE_PREPASS_DEFERRED,
              MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
              MAT_PIPE_PREPASS_PLANAR);
}

GPUMaterial *ShaderModule::material_shader_get(blender::Material *blender_mat,
                                               bNodeTree *nodetree,
                                               const MaterialShaderRequest &request)
{
  eMaterialPipeline pipeline_type = request.pipeline_type;
  const eMaterialGeometry geometry_type = request.geometry_type;
  const eMaterialProbe probe_capture = request.probe_capture;
  const bool deferred_compilation = request.deferred_compilation;
  blender::Material *default_mat = request.default_mat;
  const bool use_outline = request.use_outline;
  const bool outline_shell = request.outline_shell;
  const MaterialNodeTreeInfo *node_tree_info = request.node_tree_info;
  const bool stencil_writer_surface = request.stencil_writer_surface;
  const bool receive_decals = request.receive_decals;
  const uint32_t npr_capture_stage = request.npr_capture_stage;
  const int extra_inputs = request.extra_inputs;
  const bool allow_hardware_shadows = request.allow_hardware_shadows;
  const bool ray_surface = (pipeline_type == MAT_PIPE_PT_SURFACE);
  const bool supports_gbuffer = !outline_shell && probe_capture == MAT_PROBE_NONE &&
                                !stencil_writer_surface &&
                                material_pipeline_supports_gbuffer(pipeline_type, geometry_type);
  eMaterialDisplacement displacement_type = outline_shell ? MAT_DISPLACEMENT_VERTEX_WITH_BUMP :
                                                            to_displacement_type(
                                                                blender_mat->displacement_method);
  eMaterialThickness thickness_type = to_thickness_type(blender_mat->thickness_mode);
  const bool has_depth_offset_output = !outline_shell &&
                                       (node_tree_info ?
                                            node_tree_info->has_depth_offset :
                                            material_output_has_depth_offset(nodetree)) &&
                                       material_pipeline_supports_depth_offset(pipeline_type,
                                                                               geometry_type);
  bNodeTree *npr_tree = outline_shell ?
                            nullptr :
                            (node_tree_info ? node_tree_info->npr_tree : npr_tree_get(nodetree));
  const bool compile_npr_graph = pipeline_type == MAT_PIPE_DEFERRED_NPR ||
                                 (pipeline_type == MAT_PIPE_BAKE_COLOR && npr_tree != nullptr);
  const Span<const GPUMaterialAttribute *> capture = pipeline_type == MAT_PIPE_DEFERRED_NPR &&
                                                       node_tree_info ?
                                                   node_tree_info->local_attributes :
                                                   Span<const GPUMaterialAttribute *>{};
  uint64_t npr_tree_key = (compile_npr_graph && npr_tree != nullptr) ?
                                    shader_node_tree_key_get(npr_tree) :
                                    0;
  NPRShaderOptions npr;
  if (pipeline_type == MAT_PIPE_DEFERRED_NPR && node_tree_info && node_tree_info->capture_tree &&
      probe_capture == MAT_PROBE_NONE)
  {
    npr.geometry = npr_tree ? NPRShaderOptions::Geometry::SurfaceAndCapture :
                              NPRShaderOptions::Geometry::CaptureOnly;
    npr_tree_key = get_default_hash(npr_tree_key, int(npr.geometry));
  }
  for (const GPUMaterialAttribute *attr : capture) {
    npr_tree_key = get_default_hash(npr_tree_key, attr->type, StringRef(attr->name),
                                    attr->is_default_color);
  }
  const bool needs_npr_vertex_displacement = compile_npr_graph &&
                                             (displacement_type != MAT_DISPLACEMENT_BUMP);
  const bool needs_npr_depth_offset = compile_npr_graph && has_depth_offset_output;
  /* NPR passes normally only need the attached NPR tree, but true displacement lives on the
   * primary material output. Depth Offset is also a material output and must use the same custom
   * depth for DEPTH_EQUAL and screen-space position reads. */
  /* Tessellation settings also live on the primary material output and must match the
   * draw-call expansion in every pass. */
  const bool needs_npr_tessellation = compile_npr_graph && geometry_type == MAT_GEOM_MESH_TESS;
  /* The self-depth pipeline must execute material output nodes too: they carry displacement,
   * tessellation and Depth Offset. Its fragment entry point never calls nodetree_surface(), so
   * body Alpha and full surface shading are still excluded from the depth draw. */
  bool compile_surface_graph = outline_shell || (pipeline_type != MAT_PIPE_DEFERRED_NPR) ||
                               needs_npr_vertex_displacement || needs_npr_depth_offset ||
                               needs_npr_tessellation;
  if (!compile_surface_graph && supports_gbuffer) {
    const bNode *output = ntreeShaderGBufferOutputNode(nodetree);
    compile_surface_graph = output && ntreeShaderGBufferOutputHasInputs(*output);
  }
  /* The tessellation settings are uniforms, so the normal mode doesn't change the node graph
   * code. It changes the generated shader and must be part of the shader key. */
  ShaderTessellationSettings tessellation_settings;
  if (node_tree_info) {
    tessellation_settings = node_tree_info->tessellation;
  }
  const bool use_tessellation_geometry_normal =
      geometry_type == MAT_GEOM_MESH_TESS &&
      (node_tree_info ? node_tree_info->has_tessellation :
                        material_tessellation_settings_get(blender_mat, tessellation_settings)) &&
      tessellation_settings.normal_mode == SHD_TESSELLATION_NORMAL_GEOMETRY;

  /* Shell modes are independent of the body's transparency settings. Shell graphs do not
   * use an NPR tree key, so reserve their extra-key space for shell options. */
  if (npr_capture_stage) {
    const auto &step = node_tree_info->capture_plan->steps[npr_capture_stage];
    npr.output_format = npr_image_format(int(step.format));
    npr.region_queries = step.region_queries;
    npr.raw_data = step.format != nodes::npr::ImageFormat::Color;
    npr.extra_inputs = extra_inputs;
  }
  uint64_t graph_key = npr_capture_stage ?
                                 get_default_hash(shader_node_tree_key_get(nodetree), npr_capture_stage,
                                                  int(npr.output_format), npr.extra_inputs, npr.raw_data,
                                                  npr.region_queries.size()) :
                             outline_shell ?
                                 uint64_t(blender_mat->outline_shell_transparency_method) |
                                     (uint64_t(pipeline_type != MAT_PIPE_SHADOW &&
                                               bool(blender_mat->outline_shell_flag &
                                                    MA_OUTLINE_SHELL_SELF_OCCLUSION))
                                      << 2) :
                                 npr_tree_key;
  if (ray_surface) {
    BLI_assert(graph_key == 0);
    graph_key = 1;
  }
  int decal_mask = 0;
  /* The receiver's NPR tree runs in MAT_PIPE_DEFERRED_NPR after decal composition and
   * lighting. Only the surface pass needs the decal mask in its extra key. */
  if (receive_decals && blender_mat->surface_render_method == MA_SURFACE_METHOD_DEFERRED &&
      pipeline_type == MAT_PIPE_DEFERRED && geometry_type == MAT_GEOM_MESH &&
      !outline_shell && !stencil_writer_surface && probe_capture == MAT_PROBE_NONE && nodetree)
  {
    BLI_assert(graph_key == 0);
    decal_mask = DECAL_ALL & ~blender_mat->decal_exclude;
    graph_key = uint64_t(decal_mask);
  }
  const bool uses_hardware_shadow_query =
      node_tree_info ? node_tree_info->uses_hardware_shadow_query :
                       material_node_trees_use_hardware_shadow_query(nodetree, npr_tree);
  const bool forward_shadow_independent =
      node_tree_info ? node_tree_info->forward_shadow_independent :
                       material_node_tree_is_forward_shadow_independent(
                           nodetree, npr_tree, material_output_has_depth_offset(nodetree));
  const bool needs_forward_hardware_shadows =
      pipeline_type == MAT_PIPE_FORWARD && probe_capture == MAT_PROBE_NONE &&
      !forward_shadow_independent;
  const bool needs_thickness_hardware_shadows =
      blender_mat != nullptr && (blender_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW) != 0 &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_FORWARD);
  const bool compile_hardware_shadows =
      allow_hardware_shadows && geometry_type == MAT_GEOM_MESH &&
      GPU_backend_get_type() == GPU_BACKEND_VULKAN && GPU_viewport_hardware_raytracing_support() &&
      ELEM(probe_capture, MAT_PROBE_NONE, MAT_PROBE_PLANAR, MAT_PROBE_REFLECTION) &&
      pipeline_supports_material_hardware_shadows(pipeline_type) &&
      (needs_forward_hardware_shadows || needs_thickness_hardware_shadows ||
       uses_hardware_shadow_query);
  const bool has_outline_control =
      node_tree_info ? node_tree_info->uses_outline_control :
                       material_node_trees_use_outline_control(nodetree, npr_tree);
  const bool clears_outline_output =
      pipeline_type == MAT_PIPE_FORWARD ||
      (pipeline_type == MAT_PIPE_DEFERRED && blender_mat != nullptr &&
       (blender_mat->blend_flag & MA_BL_SS_REFRACTION) != 0);
  const bool compile_use_outline =
      !outline_shell && use_outline && (probe_capture == MAT_PROBE_NONE) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD) &&
      (has_outline_control || clears_outline_output);
  char blend_flags = blender_mat->blend_flag;
  /* Only shadow passes consume these options. Hardware visibility and draw state are
   * derived from the original material, independently of the surface program. */
  if (pipeline_type != MAT_PIPE_SHADOW) {
    blend_flags &= ~(MA_BL_TRANSPARENT_SHADOW | MA_BL_CULL_BACKFACE_SHADOW);
  }
  else if (outline_shell) {
    blend_flags |= MA_BL_TRANSPARENT_SHADOW;
  }
  uint64_t shader_uuid = shader_uuid_from_material_type(
      pipeline_type,
      geometry_type,
      displacement_type,
      thickness_type,
      probe_capture,
      blend_flags,
      compile_use_outline,
      outline_shell ? false : material_depth_offset_affects_lighting(blender_mat),
      (uint64_t(decal_mask) << (MAT_UUID_DECAL_MASK_SHIFT - MAT_UUID_EXTRA_SHIFT)) |
          (uint64_t(compile_hardware_shadows) << (MAT_UUID_HW_SHADOW_BIT - MAT_UUID_EXTRA_SHIFT)) |
          (uint64_t(use_tessellation_geometry_normal)
           << (MAT_UUID_TESS_NORMAL_BIT - MAT_UUID_EXTRA_SHIFT)) |
          (uint64_t(stencil_writer_surface) << (MAT_UUID_STENCIL_BIT - MAT_UUID_EXTRA_SHIFT)),
      outline_shell);
  /* GSplats require transparency independent of the material type; default material must
   * be replaced for e.g. transmittance to be present. */
  bool is_default_material = default_mat == nullptr && geometry_type != MAT_GEOM_GSPLAT;
  BLI_assert(blender_mat != default_mat);

  CallbackThunk thunk = {this, default_mat, npr, compile_hardware_shadows};

  const bNode *output_override = node_tree_info && !outline_shell && !npr_capture_stage &&
                                         compile_surface_graph ?
                                     node_tree_info->pt_output_override :
                                     nullptr;
  GPUMaterialFromNodeTreeResult material_from_tree = GPU_material_from_nodetree(
      blender_mat,
      nodetree,
      &blender_mat->gpumaterial,
      blender_mat->id.name,
      GPU_MAT_EEVEE,
      shader_uuid,
      compile_surface_graph,
      compile_npr_graph,
      false,
      false,
      deferred_compilation,
      codegen_callback,
      &thunk,
      (is_default_material || stencil_writer_surface) ? nullptr : pass_replacement_cb,
      outline_shell,
      supports_gbuffer,
      nullptr,
      decal_mask != 0,
      npr_capture_stage,
      capture,
      node_tree_info ? node_tree_info->capture_plan.get() : nullptr,
      ray_surface,
      graph_key,
      material_evaluation_id(),
      output_override);
  /* A cached GPUPass bypasses create-info amendment. Resource demand belongs to every material
   * instance/lookup, not just the first shader compilation. */
  material_tag_stencil_reads(material_from_tree.material, pipeline_type, geometry_type, probe_capture);
  store_node_tree_errors(material_from_tree);
  return material_from_tree.material;
}

GPUMaterial *ShaderModule::world_shader_get(blender::World *blender_world,
                                            bNodeTree *nodetree,
                                            eMaterialPipeline pipeline_type,
                                            bool deferred_compilation)
{
  bNodeTree *npr_tree = npr_tree_get(nodetree);
  const bool compile_npr_graph = pipeline_type == MAT_PIPE_DEFERRED && npr_tree != nullptr;
  const uint64_t npr_tree_key = compile_npr_graph ? shader_node_tree_key_get(npr_tree) : 0;
  uint64_t shader_uuid = shader_uuid_from_material_type(pipeline_type,
                                                        MAT_GEOM_WORLD,
                                                        MAT_DISPLACEMENT_BUMP,
                                                        MAT_THICKNESS_SPHERE,
                                                        MAT_PROBE_NONE,
                                                        0,
                                                        true,
                                                        compile_npr_graph,
                                                        0);

  CallbackThunk thunk = {this, nullptr};

  GPUMaterialFromNodeTreeResult material_from_tree = GPU_material_from_nodetree(
      nullptr,
      nodetree,
      &blender_world->gpumaterial,
      blender_world->id.name,
      GPU_MAT_EEVEE,
      shader_uuid,
      true,
      compile_npr_graph,
      false,
      compile_npr_graph,
      deferred_compilation,
      codegen_callback,
      &thunk,
      nullptr,
      false,
      false,
      nullptr,
      false,
      0,
      {},
      nullptr,
      false,
      npr_tree_key);
  store_node_tree_errors(material_from_tree);
  return material_from_tree.material;
}

GPUMaterial *ShaderModule::world_surface_shader_get(blender::World *world,
                                                    bNodeTree *world_tree,
                                                    blender::Material *surface_material,
                                                    eMaterialPipeline pipeline_type,
                                                    bool deferred_compilation)
{
  const bool sky = pipeline_type == MAT_PIPE_WORLD_SURFACE_SKY;
  const eMaterialGeometry geometry_type = sky ? MAT_GEOM_WORLD : MAT_GEOM_WORLD_SURFACE;
  bNodeTree *material_tree = surface_material ? surface_material->nodetree : nullptr;
  const bool compile_npr = pipeline_type == MAT_PIPE_DEFERRED_NPR;
  const uint64_t material_key = surface_material ? uint64_t(surface_material->id.session_uid) : 0;
  const uint64_t shader_uuid = shader_uuid_from_material_type(
      pipeline_type,
      geometry_type,
      MAT_DISPLACEMENT_BUMP,
      surface_material ? to_thickness_type(surface_material->thickness_mode) :
                         MAT_THICKNESS_SPHERE,
      MAT_PROBE_NONE,
      0,
      true,
      true,
      0);

  CallbackThunk thunk = {this, nullptr};
  GPUMaterialFromNodeTreeResult material_from_tree = GPU_material_from_nodetree(
      surface_material,
      material_tree ? material_tree : world_tree,
      &world->gpumaterial,
      world->id.name,
      GPU_MAT_EEVEE,
      shader_uuid,
      true,
      compile_npr,
      false,
      false,
      deferred_compilation,
      codegen_callback,
      &thunk,
      nullptr,
      false,
      true,
      world_tree,
      false,
      0,
      {},
      nullptr,
      false,
      material_key,
      material_evaluation_id());
  material_tag_stencil_reads(
      material_from_tree.material, pipeline_type, geometry_type, MAT_PROBE_NONE);
  store_node_tree_errors(material_from_tree);
  return material_from_tree.material;
}

GPUMaterial *ShaderModule::light_shader_get(blender::Light *blender_light,
                                            bNodeTree *nodetree,
                                            const eLightShaderPipeline pipeline_type,
                                            bool deferred_compilation)
{
  const LightShaderPipelineInfo &pipeline_info = light_shader_pipeline_info_get(pipeline_type);

  GPUMaterialFromNodeTreeResult material_from_tree = GPU_material_from_nodetree(
      nullptr,
      nodetree,
      &blender_light->gpumaterial,
      blender_light->id.name,
      GPU_MAT_EEVEE,
      pipeline_info.shader_uuid,
      false,
      false,
      true,
      false,
      deferred_compilation,
      light_codegen_callback,
      const_cast<LightShaderPipelineInfo *>(&pipeline_info));
  store_node_tree_errors(material_from_tree);
  return material_from_tree.material;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Pipeline states
 *
 * \{ */

static GPUFaceCullTest material_pipeline_cull_test(const blender::Material *blender_mat,
                                               const eMaterialPipeline pipeline_type,
                                               const bool outline_shell)
{
  if (blender_mat == nullptr) {
    return GPU_CULL_NONE;
  }
  if (pipeline_type == MAT_PIPE_SHADOW) {
    return (!outline_shell && (blender_mat->blend_flag & MA_BL_CULL_BACKFACE_SHADOW)) ?
               GPU_CULL_BACK :
               GPU_CULL_NONE;
  }
  const eMaterialCullMethod cull_method = outline_shell ?
                                              material_outline_shell_cull_method_get(*blender_mat) :
                                              material_surface_cull_method_get(*blender_mat);
  switch (cull_method) {
    case MA_SURFACE_CULL_BACK:
      return GPU_CULL_BACK;
    case MA_SURFACE_CULL_FRONT:
      return GPU_CULL_FRONT;
    case MA_SURFACE_CULL_NONE:
    default:
      return GPU_CULL_NONE;
  }
}

static GPUDepthTest material_pipeline_depth_test(const blender::Material *blender_mat,
                                                 const bool outline_shell,
                                                 const GPUDepthTest default_depth_test)
{
  if (blender_mat == nullptr) {
    return default_depth_test;
  }
  const eMaterialZTestMode ztest_mode = outline_shell ?
                                            material_outline_shell_ztest_mode_get(*blender_mat) :
                                            material_ztest_mode_get(*blender_mat);
  /* EEVEE renders main and probe passes with reverse-Z (`default_is_greater == true`). */
  switch (ztest_mode) {
    case MA_ZTEST_LESS:
      return GPU_DEPTH_GREATER;
    case MA_ZTEST_GREATER:
      return GPU_DEPTH_LESS;
    case MA_ZTEST_GREATER_EQUAL:
      return GPU_DEPTH_LESS_EQUAL;
    case MA_ZTEST_EQUAL:
      return GPU_DEPTH_EQUAL;
    case MA_ZTEST_NOT_EQUAL:
      return GPU_DEPTH_NOT_EQUAL;
    case MA_ZTEST_ALWAYS:
      return GPU_DEPTH_ALWAYS;
    case MA_ZTEST_NEVER:
      return GPU_DEPTH_NEVER;
    case MA_ZTEST_LESS_EQUAL:
    default:
      return default_depth_test;
  }
}

void ShaderModule::material_create_info_pipelines_amend(eMaterialGeometry geometry_type,
                                                        eMaterialPipeline pipeline_type,
                                                        eMaterialProbe probe_capture,
                                                        const blender::Material *blender_mat,
                                                        bool outline_shell,
                                                        bool stencil_writer_surface,
                                                        bool use_transparency,
                                                        gpu::shader::ShaderCreateInfo &r_info)
{
  /* Pipeline states to compile during shader compilation. */
  if (geometry_type == MAT_GEOM_WORLD) {
    switch (pipeline_type) {
      case MAT_PIPE_VOLUME_MATERIAL: {
        /* World Volume Pipeline */
        r_info.pipeline_state()
            .primitive(GPU_PRIM_TRIS)
            .state(GPU_WRITE_COLOR,
                   GPU_BLEND_NONE,
                   GPU_CULL_NONE,
                   GPU_DEPTH_NONE,
                   GPU_STENCIL_NONE,
                   GPU_STENCIL_OP_NONE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8);

        break;
      }
      case MAT_PIPE_FILTER: {
        /* Filter fullscreen pipeline. */
        r_info.pipeline_state()
            .primitive(GPU_PRIM_TRIS)
            .state(GPU_WRITE_COLOR,
                   GPU_BLEND_NONE,
                   GPU_CULL_NONE,
                   GPU_DEPTH_NONE,
                   GPU_STENCIL_NONE,
                   GPU_STENCIL_OP_NONE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16);

        break;
      }

      default: {
        /* World Pipeline */
        r_info.pipeline_state()
            .primitive(GPU_PRIM_TRIS)
            .state(GPU_WRITE_COLOR,
                   GPU_BLEND_NONE,
                   GPU_CULL_NONE,
                   GPU_DEPTH_ALWAYS,
                   GPU_STENCIL_NONE,
                   GPU_STENCIL_OP_NONE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16);

        /* Background Pipeline */
        r_info.pipeline_state()
            .primitive(GPU_PRIM_TRIS)
            .state(GPU_WRITE_COLOR,
                   GPU_BLEND_NONE,
                   GPU_CULL_NONE,
                   GPU_DEPTH_EQUAL,
                   GPU_STENCIL_NONE,
                   GPU_STENCIL_OP_NONE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16);

        break;
      }
    }

    return;
  }

  /* Determine primitive type base on the geometry type. */
  /* TODO: For curves we should use the correct one based on the scene settings. Currently it will
   * assume it is set to strip or cylinder. */
  constexpr GPUPrimType prim_type = GPU_PRIM_TRIS;
  const GPUFaceCullTest cull_test = material_pipeline_cull_test(
      blender_mat, pipeline_type, outline_shell);
  bool depth_write = true;
  if (blender_mat != nullptr) {
    depth_write = outline_shell ?
                      (blender_mat->outline_shell_depth_write != 0 &&
                       blender_mat->outline_shell_transparency_method !=
                           MA_OUTLINE_SHELL_BLENDED) :
                      material_depth_write_get(*blender_mat);
  }
  const bool use_user_stencil = !outline_shell && probe_capture == MAT_PROBE_NONE &&
                                blender_mat != nullptr &&
                                blender_mat->stencil_mode == MA_STENCIL_STANDARD;
  const MaterialStencilState stencil = use_user_stencil ?
                                           material_stencil_state_get(blender_mat) :
                                           MaterialStencilState{};

  switch (pipeline_type) {
    case MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH: {
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_DEPTH,
                 GPU_BLEND_NONE,
                 GPU_CULL_NONE,
                 GPU_DEPTH_GREATER_EQUAL,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH);
      break;
    }
    case MAT_PIPE_OUTLINE_FREESTYLE: {
      r_info.pipeline_state()
          .primitive(GPU_PRIM_LINES)
          .state(GPU_WRITE_COLOR,
                 GPU_BLEND_NONE,
                 GPU_CULL_NONE,
                 GPU_DEPTH_NONE,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16);
      break;
    }
    case MAT_PIPE_PREPASS_DEFERRED: {
      const GPUDepthTest depth_test = material_pipeline_depth_test(
          blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL);
      if (probe_capture == MAT_PROBE_REFLECTION) {
        /* Deferred probe pipeline. */
        r_info.pipeline_state()
            .primitive(prim_type)
            .state(depth_write ? GPU_WRITE_DEPTH : GPU_WRITE_NONE,
                   GPU_BLEND_NONE,
                   cull_test,
                   depth_test,
                   GPU_STENCIL_NONE,
                   GPU_STENCIL_OP_NONE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      }
      else if (stencil_writer_surface) {
        /* Material stencil mask writers can disable material depth writes while still needing the
         * deferred prepass shader to update only the stencil buffer. */
        const GPUStencilTest stencil_test = stencil.enabled ? stencil.test : GPU_STENCIL_ALWAYS;
        const GPUStencilOp stencil_op =
            (stencil.enabled && material_stencil_state_writes(stencil)) ?
                GPU_stencil_op_create(stencil.fail, stencil.zfail, stencil.pass) :
                GPU_STENCIL_OP_REPLACE;
        r_info.pipeline_state()
            .primitive(prim_type)
            .state(GPU_WRITE_STENCIL,
                   GPU_BLEND_NONE,
                   cull_test,
                   depth_test,
                   stencil_test,
                   stencil_op,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      }
      else {
        /* DeferredLayer pipeline. */
        const GPUWriteMask write_mask = (depth_write ? GPU_WRITE_DEPTH : GPU_WRITE_NONE) |
                                        GPU_WRITE_STENCIL;
        const GPUStencilTest stencil_test = stencil.enabled ? stencil.test : GPU_STENCIL_ALWAYS;
        const GPUStencilOp stencil_op =
            (stencil.enabled && material_stencil_state_writes(stencil)) ?
                GPU_stencil_op_create(stencil.fail, stencil.zfail, stencil.pass) :
                GPU_STENCIL_OP_REPLACE;
        r_info.pipeline_state()
            .primitive(prim_type)
            .state(write_mask,
                   GPU_BLEND_NONE,
                   cull_test,
                   depth_test,
                   stencil_test,
                   stencil_op,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      }

      break;
    }

    case MAT_PIPE_PREPASS_DEFERRED_VELOCITY: {
      const GPUDepthTest depth_test = material_pipeline_depth_test(
          blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL);
      const GPUStencilTest stencil_test = stencil.enabled ? stencil.test : GPU_STENCIL_ALWAYS;
      const GPUStencilOp stencil_op =
          (stencil.enabled && material_stencil_state_writes(stencil)) ?
              GPU_stencil_op_create(stencil.fail, stencil.zfail, stencil.pass) :
              GPU_STENCIL_OP_REPLACE;
      const GPUWriteMask write_mask =
          stencil_writer_surface ?
              GPU_WRITE_STENCIL :
              (GPU_WRITE_COLOR | (depth_write ? GPU_WRITE_DEPTH : GPU_WRITE_NONE) |
               GPU_WRITE_STENCIL);
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(write_mask,
                 GPU_BLEND_NONE,
                 cull_test,
                 depth_test,
                 stencil_test,
                 stencil_op,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      break;
    }
    case MAT_PIPE_DEFERRED: {
      if (probe_capture == MAT_PROBE_PLANAR) {
        /* Planar probe */
        r_info.pipeline_state()
            .primitive(prim_type)
            .state(GPU_WRITE_COLOR | GPU_WRITE_STENCIL,
                   GPU_BLEND_NONE,
                   cull_test,
                   GPU_DEPTH_EQUAL,
                   GPU_STENCIL_NONE,
                   GPU_STENCIL_OP_NONE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH)
            .color_format(gpu::TextureTargetFormat::UFLOAT_11_11_10)
            .color_format(gpu::TextureTargetFormat::UINT_32)
            .color_format(gpu::TextureTargetFormat::UNORM_16_16)
            .color_format(gpu::TextureTargetFormat::UNORM_10_10_10_2)
            .color_format(gpu::TextureTargetFormat::UNORM_10_10_10_2);
      }
      else {
        const GPUStencilTest stencil_test = (probe_capture == MAT_PROBE_NONE && stencil.enabled) ?
                                                stencil.test :
                                                GPU_STENCIL_ALWAYS;
        r_info.pipeline_state()
            .primitive(prim_type)
            .state(GPU_WRITE_COLOR | GPU_WRITE_STENCIL,
                   GPU_BLEND_NONE,
                   cull_test,
                   GPU_DEPTH_EQUAL,
                   stencil_test,
                   GPU_STENCIL_OP_REPLACE,
                   GPU_VERTEX_LAST)
            .viewports(1)
            .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
            .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16)
            .color_format(gpu::TextureTargetFormat::UINT_32)
            .color_format(gpu::TextureTargetFormat::UNORM_16_16)
            .color_format(gpu::TextureTargetFormat::UNORM_10_10_10_2)
            .color_format(gpu::TextureTargetFormat::UNORM_10_10_10_2);
      }

      break;
    }
    case MAT_PIPE_DEFERRED_NPR: {
      const GPUStencilTest stencil_test = (probe_capture == MAT_PROBE_NONE && stencil.enabled) ?
                                              stencil.test :
                                              GPU_STENCIL_NONE;
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_COLOR,
                 GPU_BLEND_NONE,
                 cull_test,
                 GPU_DEPTH_EQUAL,
                 stencil_test,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16);
      break;
    }

    case MAT_PIPE_DECAL:
    case MAT_PIPE_MESH_DECAL:
    case MAT_PIPE_ORTHO_DECAL:
    case MAT_PIPE_PT_SURFACE: {
      r_info.pipeline_state()
          .primitive(GPU_PRIM_TRIS)
          .state(ELEM(pipeline_type, MAT_PIPE_DECAL, MAT_PIPE_MESH_DECAL, MAT_PIPE_ORTHO_DECAL) ?
                     GPU_WRITE_COLOR :
                     GPU_WRITE_NONE,
                 GPU_BLEND_NONE,
                 GPU_CULL_NONE,
                 GPU_DEPTH_NONE,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1);
      break;
    }
    case MAT_PIPE_BAKE_COLOR: {
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_COLOR,
                 GPU_BLEND_NONE,
                 GPU_CULL_NONE,
                 GPU_DEPTH_NONE,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16_16_16);
      break;
    }

    case MAT_PIPE_PREPASS_FORWARD: {
      const GPUDepthTest depth_test = material_pipeline_depth_test(
          blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL);
      const bool use_forward_stencil = stencil.enabled &&
                                       blender_mat->surface_render_method ==
                                           MA_SURFACE_METHOD_FORWARD;
      const GPUWriteMask write_mask = (depth_write ? GPU_WRITE_DEPTH : GPU_WRITE_NONE) |
                                      (use_forward_stencil ? GPU_WRITE_STENCIL : GPU_WRITE_NONE);
      const GPUStencilTest stencil_test = stencil.enabled ? stencil.test : GPU_STENCIL_NONE;
      const GPUStencilOp stencil_op =
          use_forward_stencil ? GPU_stencil_op_create(stencil.fail, stencil.zfail, stencil.pass) :
                                GPU_STENCIL_OP_NONE;
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(write_mask,
                 GPU_BLEND_NONE,
                 cull_test,
                 depth_test,
                 stencil_test,
                 stencil_op,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      break;
    }
    case MAT_PIPE_PREPASS_OVERLAP: {
      const GPUDepthTest depth_test = material_pipeline_depth_test(
          blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL);
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_DEPTH,
                 GPU_BLEND_NONE,
                 cull_test,
                 depth_test,
                 stencil.enabled ? stencil.test : GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      break;
    }
    case MAT_PIPE_PREPASS_FORWARD_VELOCITY: {
      const GPUDepthTest depth_test = material_pipeline_depth_test(
          blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL);
      const bool use_forward_stencil = stencil.enabled &&
                                       blender_mat->surface_render_method ==
                                           MA_SURFACE_METHOD_FORWARD;
      const GPUWriteMask write_mask = GPU_WRITE_COLOR |
                                      (depth_write ? GPU_WRITE_DEPTH : GPU_WRITE_NONE) |
                                      (use_forward_stencil ? GPU_WRITE_STENCIL : GPU_WRITE_NONE);
      const GPUStencilTest stencil_test = stencil.enabled ? stencil.test : GPU_STENCIL_NONE;
      const GPUStencilOp stencil_op =
          use_forward_stencil ? GPU_stencil_op_create(stencil.fail, stencil.zfail, stencil.pass) :
                                GPU_STENCIL_OP_NONE;
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(write_mask,
                 GPU_BLEND_NONE,
                 cull_test,
                 depth_test,
                 stencil_test,
                 stencil_op,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16);
      break;
    }
    case MAT_PIPE_FORWARD: {
      const bool is_blended = outline_shell ?
                                  (blender_mat != nullptr &&
                                   blender_mat->outline_shell_transparency_method ==
                                       MA_OUTLINE_SHELL_BLENDED) :
                                  use_transparency;
      const GPUBlend blend = is_blended ? GPU_BLEND_TRANSPARENCY : GPU_BLEND_NONE;
      const GPUDepthTest depth_test =
          (is_blended || !depth_write) ?
              material_pipeline_depth_test(blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL) :
              GPU_DEPTH_EQUAL;
      const GPUStencilTest stencil_test = stencil.enabled ? stencil.test : GPU_STENCIL_NONE;
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_COLOR,
                 blend,
                 cull_test,
                 depth_test,
                 stencil_test,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16)
          .color_format(gpu::TextureTargetFormat::SFLOAT_16_16)
          .color_format(gpu::TextureTargetFormat::UNORM_8_8);
      break;
    }

    case MAT_PIPE_SHADOW: {
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_COLOR | GPU_WRITE_DEPTH,
                 GPU_BLEND_NONE,
                 cull_test,
                 GPU_DEPTH_LESS,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(16);
      break;
    }

    case MAT_PIPE_PREPASS_PLANAR: {
      const GPUDepthTest depth_test = material_pipeline_depth_test(
          blender_mat, outline_shell, GPU_DEPTH_GREATER_EQUAL);
      r_info.pipeline_state()
          .primitive(GPU_PRIM_TRIS)
          .state(depth_write ? GPU_WRITE_DEPTH : GPU_WRITE_NONE,
                 GPU_BLEND_NONE,
                 cull_test,
                 depth_test,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH)
          .color_format(gpu::TextureTargetFormat::UFLOAT_11_11_10)
          .color_format(gpu::TextureTargetFormat::UINT_32)
          .color_format(gpu::TextureTargetFormat::UNORM_16_16)
          .color_format(gpu::TextureTargetFormat::UNORM_10_10_10_2)
          .color_format(gpu::TextureTargetFormat::UNORM_10_10_10_2);
      break;
    }

    case MAT_PIPE_VOLUME_MATERIAL: {
      /* Volume Material Pipeline */
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_STENCIL,
                 GPU_BLEND_NONE,
                 GPU_CULL_NONE,
                 GPU_DEPTH_NONE,
                 GPU_STENCIL_NEQUAL,
                 GPU_STENCIL_OP_REPLACE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8);

      break;
    }
    case MAT_PIPE_VOLUME_OCCUPANCY: {
      /* Volume Occupancy Pipeline */
      r_info.pipeline_state()
          .primitive(prim_type)
          .state(GPU_WRITE_DEPTH,
                 GPU_BLEND_NONE,
                 GPU_CULL_NONE,
                 GPU_DEPTH_NONE,
                 GPU_STENCIL_NONE,
                 GPU_STENCIL_OP_NONE,
                 GPU_VERTEX_LAST)
          .viewports(1)
          .depth_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8)
          .stencil_format(gpu::TextureTargetFormat::SFLOAT_32_DEPTH_UINT_8);
      break;
    }

    default:
      break;
  }
}

/** \} */

}  // namespace blender::eevee
