/* SPDX-FileCopyrightText: 2006 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Manages materials, lights and textures.
 */

#include <algorithm>
#include <bit>
#include <cctype>
#include <climits>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "BKE_lib_id.hh"
#include "MEM_guardedalloc.h"

#include "DNA_anim_types.h"
#include "DNA_image_types.h"
#include "DNA_light_types.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_text_types.h"
#include "DNA_world_types.h"

#include "BLI_listbase.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "BLI_utildefines.hh"
#include "BLI_array.hh"
#include "BLI_map.hh"
#include "BLI_vector.hh"

#include <utility>

#include "BKE_main.hh"
#include "BKE_image.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_dot_export.hh"
#include "BKE_node_tree_update.hh"
#include "GPU_context.hh"
#include "RNA_access.hh"
#include "RNA_path.hh"

#include "NOD_shader.h"
#include "NOD_npr_capture.hh"
#include "NOD_shader_glsl_bundle.hh"
#include "CLG_log.h"
#include "NOD_shader_nodes_inline.hh"

#include "GPU_material.hh"
#include "GPU_material_profile.hh"
#include "GPU_pass.hh"
#include "GPU_shader.hh"
#include "GPU_texture.hh"
#include "GPU_uniform_buffer.hh"

#include "DRW_engine.hh"

#include "gpu_node_graph.hh"

#include "atomic_ops.h"

namespace blender {

static CLG_LogRef LOG_BUNDLE = {"gpu.material.bundle"};

thread_local GPUMaterialProfile *gpu_material_profile_active = nullptr;

static void gpu_material_ramp_texture_build(GPUMaterial *mat);
static void gpu_material_sky_texture_build(GPUMaterial *mat);

static std::unordered_map<const Material *, int> g_material_recompile_serials;
static std::mutex g_material_recompile_serials_mutex;

static const Material *gpu_material_recompile_serial_key(const Material *material)
{
  return material->id.orig_id ? reinterpret_cast<const Material *>(material->id.orig_id) : material;
}

static std::weak_ptr<bke::ShaderNodeCompileContext> existing_expression_context(
    const bNodeTree &tree)
{
  const bNodeTree &original = tree.id.orig_id ?
                                  *reinterpret_cast<const bNodeTree *>(tree.id.orig_id) :
                                  tree;
  std::lock_guard lock(original.runtime->shader_node_errors_mutex);
  return original.runtime->shader_compile_context;
}

struct UniformTreeRevision {
  uint64_t graph;
  uint64_t sockets;
};
struct UniformTreeRevisions {
  Map<uint32_t, UniformTreeRevision> trees;
  Map<uint32_t, uint64_t> texts;
};

struct MaterialUniformBinding {
  nodes::ShaderUniformSource source;
  size_t byte_offset = 0;
  int components = 0;
};

/* Structs */
#define MAX_COLOR_BAND 128
#define MAX_GPU_SKIES 8

struct GPUColorBandBuilder {
  float pixels[MAX_COLOR_BAND][CM_TABLE + 1][4];
  int current_layer;
};

struct GPUSkyBuilder {
  float pixels[MAX_GPU_SKIES][GPU_SKY_WIDTH * GPU_SKY_HEIGHT][4];
  int current_layer;
};

struct GPUMaterialClosureCallbackInputStorage {
  int closure_output_node_id;
  std::string item_key;
  GPUType type;
  int function_input_index;
};

struct GPUMaterialClosureCallbackFrameStorage {
  Vector<GPUMaterialClosureCallbackInputStorage> inputs;
  std::string error;
};

struct GPUMaterial {
  struct ExpressionOrigin {
    uint32_t tree_uid;
    int32_t node_id;
    std::string signature;
  };
  std::weak_ptr<bke::ShaderNodeCompileContext> expression_context;
  /* Used only while generating nodes, cleared before asynchronous compilation starts. */
  bNodeTree *expression_root = nullptr;
  std::vector<gpu::ShaderDiagnosticSource> expression_sources;
  Vector<ExpressionOrigin> expression_origins;
  Vector<bke::ShaderNodeCompileContext::Message> inline_diagnostics;
  /* Contains #gpu::Shader and source code for deferred compilation.
   * Can be shared between materials sharing same node-tree topology. */
  GPUPass *pass = nullptr;
  /* Optimized GPUPass, situationally compiled after initial pass for optimal realtime performance.
   * This shader variant bakes dynamic uniform data as constant. This variant will not use
   * the ubo, and instead bake constants directly into the shader source. */
  GPUPass *optimized_pass = nullptr;

  /* UBOs for this material parameters. */
  gpu::UniformBuf *ubo = nullptr;
  /* Some flags about the nodetree & the needed resources. */
  eGPUMaterialFlag flag = GPU_MATFLAG_UPDATED;
  bool is_time_dependent = false;
  bool uses_stencil_value = false;
  bool uses_planar_probe = false;
  std::string planar_probe_error;
  Vector<const bNode *> planar_probe_error_nodes;
  Vector<int> render_texture_ids;
  Vector<UString> raycast_attribute_names;
  bool reads_stencil_value = false;
  bool uses_stencil_surface = false;
  bool reads_stencil_surface = false;
  std::string stencil_value_error;
  std::string stencil_marker_error;
  /** Fatal schema errors are retained independently of shader/pass replacement. */
  std::string inline_node_error;
  /* The engine type this material is compiled for. */
  eGPUMaterialEngine engine;
  /* Identify shader variations (shadow, probe, world background...) */
  uint64_t uuid = 0;
  /* Full 64-bit graph identity (NPR tree, capture stage, outline shell options, decal mask). */
  uint64_t graph_key = 0;
  /* Number of generated function. */
  int generated_function_len = 0;

  /* Source material, might be null for worlds and lights. */
  Material *source_material = nullptr;
  /* Inlined nodes borrow pointers from evaluated groups. Editing an unused group node can
   * replace those nodes without invalidating the material or changing the root tree address. */
  uint64_t surface_evaluation_id = 0;
  const bNodeTree *surface_source_tree = nullptr;
  bNodeTree *surface_preprocessed_tree = nullptr;
  bool surface_has_ray_output = false;
  bool surface_uses_ray_output = false;
  int surface_output_override_id = 0;
  std::shared_ptr<const Vector<double>> animation_state;
  bool animation_state_valid = false;
  /* The owner keeps the socket map with the cached local tree. UBO offsets are per pass. */
  std::shared_ptr<nodes::ShaderUniformTracking> uniform_tracking;
  std::shared_ptr<UniformTreeRevisions> uniform_revisions;
  const bNodeTree *uniform_tracking_tree = nullptr;
  Vector<nodes::ShaderUniformSource> uniform_origins;
  Vector<nodes::ShaderUniformSource> uniform_unsafe_sources;
  Vector<MaterialUniformBinding> uniform_bindings;
  Vector<uint8_t> uniform_cpu_data;
  bool uniform_tracking_supported = false;
  bool uniform_update_pending = false;
  bool is_world = false;
  /* The node graph is rooted at an Outline Shell Output node instead of the
   * regular material output. */
  uint32_t npr_capture_stage = 0;
  bool is_outline_shell = false;
  bool outline_shell_has_alpha = false;
  /* 1D Texture array containing all color bands. */
  gpu::Texture *coba_tex = nullptr;
  /* Builder for coba_tex. */
  GPUColorBandBuilder *coba_builder = nullptr;
  /* 2D Texture array containing all sky textures. */
  gpu::Texture *sky_tex = nullptr;
  /* Builder for sky_tex. */
  GPUSkyBuilder *sky_builder = nullptr;
  /* Low level node graph(s). Also contains resources needed by the material. */
  GPUNodeGraph graph = {};
  bool uses_referenced_object_data = false;
  Vector<GPUReferencedObject> referenced_objects;
  Vector<GPULightShaderParameterRequest> light_shader_parameters;
  Vector<Object *> filter_object_infos;
  Vector<int> filter_sdf_inputs;
  Vector<Object *> filter_mask_objects;
  Vector<GPUMaterialGeneratedSource> generated_sources;
  Vector<std::string> closure_uv_source_stack;
  Vector<GPUType> closure_uv_source_type_stack;
  Vector<std::string> closure_uv_dx_source_stack;
  Vector<std::string> closure_uv_dy_source_stack;
  Vector<GPUMaterialClosureCallbackFrameStorage> closure_callback_input_frame_stack;

  bool has_surface_output = false;
  bool has_volume_output = false;
  bool has_displacement_output = false;
  bool has_depth_offset_output = false;
  std::array<bool, GPU_GBUFFER_OUTPUT_COUNT> gbuffer_outputs = {};
  bool has_tessellation_output = false;
  bool has_filter_output = false;
  bool has_light_shader_output = false;
  bool has_glsl_light_shader_eval = false;
  bool has_shader_info_shadow_classification = false;
  bool has_shader_info_cast_shadow = false;
  bool has_node_soft_shadow = false;
  int node_shadow_cache_quality = 0;
  bool has_principled_npr_v2 = false;
  bool has_surface_diffusion = false;
  eGPUMaterialNPRFeature npr_features = GPU_MAT_NPR_FEATURE_NONE;
  bool uses_hiz_data = false;

  std::string name;

  GPUMaterial(eGPUMaterialEngine engine) : engine(engine) {};

  void clear_surface_tree()
  {
    if (surface_preprocessed_tree != nullptr) {
      uniform_tracking.reset();
      BKE_id_free(nullptr, &surface_preprocessed_tree->id);
      surface_preprocessed_tree = nullptr;
      surface_source_tree = nullptr;
    }
  }

  ~GPUMaterial()
  {
    gpu_node_graph_free(&graph);
    clear_surface_tree();

    if (optimized_pass != nullptr) {
      GPU_pass_release(optimized_pass);
    }
    if (pass != nullptr) {
      GPU_pass_release(pass);
    }
    if (ubo != nullptr) {
      GPU_uniformbuf_free(ubo);
    }
    if (coba_builder != nullptr) {
      MEM_delete(coba_builder);
    }
    if (coba_tex != nullptr) {
      GPU_texture_free(coba_tex);
    }
    if (sky_tex != nullptr) {
      GPU_texture_free(sky_tex);
    }
  }
};

static bool gpu_material_can_cache_surface_tree(const bNodeTree &tree)
{
  for (const bNode *node : tree.all_nodes()) {
    /* Plain GLSL functions rebuild their source, samplers and diagnostics during execution.
     * Zones and callback sockets can carry execution context beyond a single node. */
    if (node->is_type("GeometryNodeRepeatOutput"_ustr) ||
        node->is_type("ShaderNodeForeachLightOutput"_ustr))
    {
      return false;
    }
    for (const bNodeSocket &socket : node->inputs) {
      /* Image closures supply a texture, not an executable callback. The consumer rebinds
       * the sampler for each GPU material from the localized image node. */
      if (socket.type == SOCK_CLOSURE && socket.link &&
          socket.link->fromnode->is_type("ShaderNodeImageToClosure"_ustr))
      {
        continue;
      }
      if (ELEM(socket.type, SOCK_CLOSURE, SOCK_BUNDLE)) {
        return false;
      }
    }
    for (const bNodeSocket &socket : node->outputs) {
      if (socket.type == SOCK_BUNDLE ||
          (socket.type == SOCK_CLOSURE && !node->is_type("ShaderNodeImageToClosure"_ustr)))
      {
        return false;
      }
    }
  }
  return true;
}

struct UniformChange {
  uint32_t tree_uid;
  const bNodeSocket *socket;
  int component;
  uint32_t bits;
};

static bool uniform_has_animation(const AnimData *adt)
{
  return adt && (adt->action || adt->tmpact || !adt->drivers.is_empty() ||
                 !adt->nla_tracks.is_empty() || !adt->overrides.is_empty());
}

/* The evaluated tree is replaced on edits. Compare original revisions, then read the
 * corresponding evaluated socket. Shared groups are visited only once per material. */
static bool uniform_collect_revisions(const bNodeTree &tree,
                                      UniformTreeRevisions &current,
                                      const UniformTreeRevisions *previous = nullptr,
                                      Vector<UniformChange> *changes = nullptr)
{
  const bNodeTree &original = tree.id.orig_id ?
                                  *reinterpret_cast<const bNodeTree *>(tree.id.orig_id) :
                                  tree;
  const uint32_t uid = original.id.session_uid;
  const auto &runtime = *original.runtime;
  if (!current.trees.add(
          uid, UniformTreeRevision{runtime.shader_graph_revision, runtime.shader_socket_revision}))
  {
    return true;
  }
  if (!uid || uniform_has_animation(tree.adt)) {
    return false;
  }
  if (previous) {
    const UniformTreeRevision *old = previous->trees.lookup_ptr(uid);
    if (!old || old->graph != runtime.shader_graph_revision ||
        old->sockets > runtime.shader_socket_revision)
    {
      return false;
    }
    if (old->sockets != runtime.shader_socket_revision) {
      original.ensure_topology_cache();
      tree.ensure_topology_cache();
      for (const bNodeSocket *socket : original.all_sockets()) {
        if (socket->runtime->property_revision <= old->sockets) {
          continue;
        }
        const bNode *evaluated = tree.node_by_id(socket->owner_node().identifier);
        const bNodeSocket *source = evaluated ?
                                        bke::node_find_socket(*evaluated,
                                                              eNodeSocketInOut(socket->in_out),
                                                              UString(socket->identifier)) :
                                        nullptr;
        if (!source || !source->default_value || source->type != socket->type ||
            !ELEM(source->type, SOCK_FLOAT, SOCK_RGBA))
        {
          return false;
        }
        const bool scalar = source->type == SOCK_FLOAT;
        const float *values = scalar ?
                                  &source->default_value_typed<bNodeSocketValueFloat>()->value :
                                  source->default_value_typed<bNodeSocketValueRGBA>()->value;
        for (int i = 0; i < (scalar ? 1 : 4); i++) {
          changes->append({uid, source, i, std::bit_cast<uint32_t>(values[i])});
        }
      }
    }
  }
  for (const bNode &node : tree.nodes) {
    if (!node.id) {
      continue;
    }
    if (node.is_group()) {
      if (!uniform_collect_revisions(
              *reinterpret_cast<const bNodeTree *>(node.id), current, previous, changes))
      {
        return false;
      }
    }
    else if (GS(node.id->name) == ID_TXT) {
      /* Editing a Text and a socket together need not change the socket layout. */
      const Text &text = *reinterpret_cast<const Text *>(node.id);
      const uint32_t text_uid = text.id.orig_id ? text.id.orig_id->session_uid :
                                                  text.id.session_uid;
      current.texts.lookup_or_add_cb(text_uid, [&]() {
        uint64_t hash = 0;
        for (const TextLine &line : text.lines) {
          hash = get_default_hash(hash, StringRef(line.line, line.len));
        }
        return hash;
      });
    }
  }
  return true;
}

static void gpu_material_force_glsl_closure_callback_inline_error(
    GPUMaterial *material, const StringRef helper_name)
{
  static constexpr StringRefNull failure_name = "glsl_closure_callback_inline_failure";
  static constexpr StringRefNull failure_filename =
      "glsl_closure_callback_inline_failure.glsl";
  const std::string source = "#error GLSL_closure_callback_" + std::string(helper_name) +
                             "_inline_failed\n";
  GPU_material_generated_source_add(material, failure_filename, {}, source);

  GPUNodeStack failure_output[2] = {};
  failure_output[0].type = GPU_CLOSURE;
  failure_output[0].hasoutput = true;
  failure_output[1].end = true;
  if (GPU_stack_link_custom(material,
                            nullptr,
                            failure_name,
                            failure_filename,
                            GPU_CUSTOM_NODE_DEPENDENCY_NONE,
                            nullptr,
                            failure_output))
  {
    GPU_material_output_surface(material, failure_output[0].link);
  }
}


/** Publish through the same revision/owner mechanism as asynchronous compiler diagnostics. */
static bool gpu_material_bundle_error_record(GPUMaterial *material, const bNode &node, StringRef message)
{
  CLOG_ERROR(&LOG_BUNDLE, "GLSL Bundle '%s': %.*s", material->name.c_str(), int(message.size()), message.data());
  if (!ELEM(node.type_legacy, SH_NODE_GLSL_FUNCTION, NODE_SEPARATE_BUNDLE)) { return false; }
  GPU_material_node_error_record(material,
                                 node,
                                 nodes::shader_glsl_bundle_error_signature(node),
                                 std::string(message));
  /* An expired revision must not fall back to the unversioned warning map. */
  return true;
}

/* Public API */

static bool uniform_tracking_animation_safe(const Material &material,
                                            Span<double> state,
                                            const nodes::ShaderUniformTracking &tracking);

/* Validate the expanded graph before closure/weight preprocessing. Arbitrary function outputs
 * conservatively depend on every input; no GLSL semantic analysis is required. */
static void gpu_material_validate_stencil_dependencies(GPUMaterial &mat, bNodeTree &tree)
{
  if (mat.engine != GPU_MAT_EEVEE || mat.source_material == nullptr) {
    return;
  }
  bool needs_validation = mat.source_material->stencil_mode != MA_STENCIL_STANDARD;
  for (const bNode &node : tree.nodes) {
    needs_validation |= ELEM(node.type_legacy, SH_NODE_STENCIL_VALUE, SH_NODE_PLANAR_PROBE);
  }
  if (!needs_validation) {
    return;
  }

  /* Prove opacity before propagating dependencies: an initially unknown branch must not leave
   * permanent coverage taint after a later iteration proves it opaque. Work on the authored
   * closure graph, before Mix factors are inverted into internal BSDF Weight inputs. */
  Set<const bNode *> opaque_closures;
  auto constant_input_is = [](const bNode &node, StringRef name, float value) {
    for (const bNodeSocket &input : node.inputs) {
      if (StringRef(input.name) == name) {
        return input.type == SOCK_FLOAT && !input.link && input.default_value &&
               input.default_value_typed<bNodeSocketValueFloat>()->value == value;
      }
    }
    return false;
  };
  bool opacity_changed = true;
  while (opacity_changed) {
    opacity_changed = false;
    for (const bNode &node : tree.nodes) {
      if (opaque_closures.contains(&node)) {
        continue;
      }
      bool opaque = ELEM(node.type_legacy,
                         SH_NODE_EMISSION,
                         SH_NODE_BSDF_DIFFUSE,
                         SH_NODE_BSDF_GLOSSY,
                         SH_NODE_BSDF_REFRACTION,
                         SH_NODE_BSDF_GLASS,
                         SH_NODE_BSDF_TOON,
                         SH_NODE_BSDF_TRANSLUCENT,
                         SH_NODE_BSDF_SHEEN,
                         SH_NODE_SUBSURFACE_SCATTERING,
                         SH_NODE_BSDF_HAIR,
                         SH_NODE_BSDF_HAIR_PRINCIPLED,
                         SH_NODE_BSDF_METALLIC);
      if (ELEM(node.type_legacy,
               SH_NODE_BSDF_PRINCIPLED,
               SH_NODE_PRINCIPLED_NPR,
               SH_NODE_CUSTOM_NPR_SURFACE))
      {
        opaque = constant_input_is(node, "Alpha", 1.0f);
      }
      else if (node.type_legacy == SH_NODE_EEVEE_SPECULAR) {
        opaque = constant_input_is(node, "Transparency", 0.0f);
      }
      else if (ELEM(node.type_legacy,
                    SH_NODE_MIX_SHADER,
                    SH_NODE_ADD_SHADER,
                    SH_NODE_NPR_SURFACE_DIFFUSION))
      {
        opaque = true;
        for (const bNodeSocket &input : node.inputs) {
          if (input.type == SOCK_SHADER) {
            opaque &= input.link && input.link->fromsock->type == SOCK_SHADER &&
                      opaque_closures.contains(input.link->fromnode);
          }
        }
      }
      for (const bNodeSocket &input : node.inputs) {
        /* Authored weights are not the internal, unconnected defaults initialized later. */
        if (StringRef(input.name) == "Weight" && input.link) {
          opaque = false;
        }
      }
      if (opaque) {
        opaque_closures.add_new(&node);
        opacity_changed = true;
      }
    }
  }

  enum { SNAPSHOT = 1, LATE_SURFACE = 2, PLANAR_CAPTURE = 4 };
  Map<const bNode *, int> source_dependencies;
  for (const bNode &node : tree.nodes) {
    std::string source;
    if (node.type_legacy == SH_NODE_GLSL_FUNCTION) {
      std::string error;
      if (!node_shader_glsl_function_source_get(node, source, error)) {
        source_dependencies.add(&node, LATE_SURFACE);
        continue;
      }
    }
    else if (node.type_legacy == SH_NODE_SCRIPT_EXPRESSION && node.storage != nullptr) {
      source = static_cast<const NodeShaderScriptExpression *>(node.storage)->expression;
    }
    int dependency = 0;
    for (const char *symbol : {"node_stencil_value", "stencil_value_tx"}) {
      if (source.find(symbol) != std::string::npos) {
        dependency |= SNAPSHOT;
      }
    }
    /* Keep early uniform light parameters usable; only evaluated lighting/screen resources
     * are late. This deliberately conservatively includes helpers present in callback sources. */
    for (const char *symbol : {"glsl_ambient_lighting",
                               "glsl_light_shadow",
                               "glsl_light_eval",
                               "glsl_light_probe_color",
                               "closure_to_rgba",
                               "node_scene_color",
                               "npr_refraction",
                               "ambient_occlusion_eval",
                               "node_ambient_occlusion",
                               "hiz_tx",
                               "gbuf_",
                               "radiance_"})
    {
      if (source.find(symbol) != std::string::npos) {
        dependency |= LATE_SURFACE;
      }
    }
    if (dependency != 0) {
      source_dependencies.add(&node, dependency);
    }
  }
  struct Dependency {
    int value = 0;
    int coverage = 0;
  };
  Map<const bNodeSocket *, Dependency> dependencies;
  Map<const bNodeSocket *, Vector<const bNode *>> planar_values;
  Map<const bNodeSocket *, Vector<const bNode *>> planar_coverages;
  auto merge_sources = [](Vector<const bNode *> &target, const Vector<const bNode *> &sources) {
    bool changed = false;
    for (const bNode *source : sources) {
      if (!target.contains(source)) {
        target.append(source);
        changed = true;
      }
    }
    return changed;
  };
  auto planar_sources = [](const Map<const bNodeSocket *, Vector<const bNode *>> &map,
                           const bNodeSocket &input) {
    return input.link ? map.lookup_default(input.link->fromsock, Vector<const bNode *>{}) :
                        Vector<const bNode *>{};
  };
  auto input_dependency = [&](const bNodeSocket &input) {
    return input.link ? dependencies.lookup_default(input.link->fromsock, Dependency{}) :
                        Dependency{};
  };

  bool changed = true;
  while (changed) {
    changed = false;
    for (const bNode &node : tree.nodes) {
      int value = source_dependencies.lookup_default(&node, 0);
      int coverage = 0;
      Vector<const bNode *> planar_value;
      Vector<const bNode *> planar_coverage;
      if (node.type_legacy == SH_NODE_PLANAR_PROBE) {
        value |= PLANAR_CAPTURE;
        planar_value.append(node.runtime->original ? node.runtime->original : &node);
      }
      for (const bNodeSocket &input : node.inputs) {
        const Dependency dep = input_dependency(input);
        value |= dep.value;
        merge_sources(planar_value, planar_sources(planar_values, input));
        if (input.type == SOCK_SHADER) {
          coverage |= dep.coverage;
          merge_sources(planar_coverage, planar_sources(planar_coverages, input));
        }
        if (ELEM(StringRef(input.name), "Alpha", "Weight", "Transparency") ||
            (node.type_legacy == SH_NODE_MIX_SHADER && input.type != SOCK_SHADER &&
             !opaque_closures.contains(&node)) ||
            node.type_legacy == SH_NODE_BSDF_TRANSPARENT)
        {
          coverage |= dep.value;
          merge_sources(planar_coverage, planar_sources(planar_values, input));
        }
      }
      if (node.type_legacy == SH_NODE_STENCIL_VALUE) {
        value |= SNAPSHOT;
      }
      if (ELEM(node.type_legacy,
               SH_NODE_SCENE_COLOR,
               SH_NODE_SCREENSPACE_INFO,
               SH_NODE_SHADER_INFO,
               SH_NODE_NPR_REFRACTION,
               SH_NODE_RAYCAST,
               SH_NODE_NPR_INPUT,
               SH_NODE_INPUT_AOV,
               SH_NODE_LIGHT_PROBE_COLOR,
               SH_NODE_AMBIENT_OCCLUSION))
      {
        value |= LATE_SURFACE;
      }
      const bool known_closure = ELEM(node.type_legacy,
                                      SH_NODE_BSDF_PRINCIPLED,
                                      SH_NODE_PRINCIPLED_NPR,
                                      SH_NODE_CUSTOM_NPR_SURFACE,
                                      SH_NODE_ADD_SHADER,
                                      SH_NODE_MIX_SHADER,
                                      SH_NODE_BSDF_TRANSPARENT,
                                      SH_NODE_EMISSION,
                                      SH_NODE_HOLDOUT,
                                      SH_NODE_BSDF_DIFFUSE,
                                      SH_NODE_BSDF_GLOSSY,
                                      SH_NODE_BSDF_REFRACTION,
                                      SH_NODE_BSDF_GLASS,
                                      SH_NODE_BSDF_TOON,
                                      SH_NODE_BSDF_TRANSLUCENT) ||
                                 ELEM(node.type_legacy,
                                      SH_NODE_BSDF_SHEEN,
                                      SH_NODE_EEVEE_SPECULAR,
                                      SH_NODE_SUBSURFACE_SCATTERING,
                                      SH_NODE_NPR_SURFACE_DIFFUSION,
                                      SH_NODE_BSDF_HAIR,
                                      SH_NODE_BSDF_HAIR_PRINCIPLED,
                                      SH_NODE_BSDF_METALLIC);
      for (const bNodeSocket &output : node.outputs) {
        Dependency &dep = dependencies.lookup_or_add_default(&output);
        int output_value = value;
        if (node.type_legacy == SH_NODE_SHADERTORGB) {
          output_value = StringRef(output.name) == "Alpha" ? coverage : value | LATE_SURFACE;
        }
        if (node.type_legacy == SH_NODE_PRINCIPLED_NPR && StringRef(output.name) == "Alpha") {
          output_value = coverage;
        }
        const int output_coverage = output.type == SOCK_SHADER ?
                                        (known_closure ? coverage : value) :
                                        0;
        changed |= (dep.value | output_value) != dep.value ||
                   (dep.coverage | output_coverage) != dep.coverage;
        dep.value |= output_value;
        dep.coverage |= output_coverage;
        const bool coverage_value = (node.type_legacy == SH_NODE_SHADERTORGB &&
                                     StringRef(output.name) == "Alpha") ||
                                    (node.type_legacy == SH_NODE_PRINCIPLED_NPR &&
                                     StringRef(output.name) == "Alpha");
        const Vector<const bNode *> &output_sources = coverage_value ? planar_coverage :
                                                                       planar_value;
        if (!output_sources.is_empty()) {
          changed |= merge_sources(planar_values.lookup_or_add_default(&output), output_sources);
        }
        if (output.type == SOCK_SHADER) {
          const Vector<const bNode *> &sources = known_closure ? planar_coverage : planar_value;
          if (!sources.is_empty()) {
            changed |= merge_sources(planar_coverages.lookup_or_add_default(&output), sources);
          }
        }
      }
    }
  }

  /* The inliner retains inactive outputs until preprocessing. Use the same active/engine
   * selection as execution, including the output flags it establishes for the outline shell. */
  const bNode *material_output = ntreeShaderOutputNode(&tree, SHD_OUTPUT_EEVEE);
  int early_dependency = 0;
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_OUTPUT_MATERIAL && &node != material_output) {
      continue;
    }
    if (node.type_legacy == SH_NODE_OUTPUT_OUTLINE_SHELL &&
        (!(node.flag & NODE_DO_OUTPUT) ||
         mat.source_material->stencil_mode == MA_STENCIL_MARKER_ONLY))
    {
      continue;
    }
    if (ELEM(node.type_legacy, SH_NODE_OUTPUT_MATERIAL, SH_NODE_OUTPUT_OUTLINE_SHELL)) {
      for (const bNodeSocket &input : node.inputs) {
        const Dependency dep = input_dependency(input);
        const StringRef name(input.name);
        if (name == "Surface") {
          early_dependency |= dep.coverage;
          merge_sources(mat.planar_probe_error_nodes, planar_sources(planar_coverages, input));
        }
        else if (ELEM(name,
                      "Displacement",
                      "Depth Offset",
                      "Tessellation",
                      "Alpha",
                      "Offset",
                      "Strength",
                      "Vertex Offset"))
        {
          early_dependency |= dep.value;
          merge_sources(mat.planar_probe_error_nodes, planar_sources(planar_values, input));
        }
      }
    }
  }
  if (early_dependency & PLANAR_CAPTURE) {
    mat.planar_probe_error =
        "Planar Probe cannot affect opacity, transparent shader mixing, displacement, "
        "tessellation or depth offset: its capture is only available for surface color evaluation";
    if (mat.source_material->stencil_mode != MA_STENCIL_STANDARD) {
      mat.stencil_marker_error = mat.planar_probe_error;
    }
  }
  if (early_dependency & SNAPSHOT) {
    mat.stencil_value_error =
        "Stencil Value cannot affect opacity, transparent shader mixing, displacement, "
        "tessellation or depth offset: those must be evaluated before the stencil snapshot";
    mat.stencil_marker_error = mat.stencil_value_error;
  }
  else if ((early_dependency & LATE_SURFACE) && mat.planar_probe_error.empty()) {
    mat.stencil_marker_error =
        "Early stencil marker coverage and geometry cannot depend on scene color, refraction, "
        "screen raycasts or lighting results";
  }
}

static void gpu_material_gbuffer_validate_inputs(bNodeTree &tree,
                                                 GPUMaterialFromNodeTreeResult &result)
{
  tree.ensure_topology_cache();
  bNode *output = const_cast<bNode *>(ntreeShaderGBufferOutputNode(&tree));
  if (output == nullptr) {
    return;
  }
  bool disconnected = false;
  for (bNodeSocket &input : output->inputs) {
    if (input.link == nullptr ||
        !ELEM(input.identifier_ustr(), "Depth"_ustr, "Normal"_ustr, "Coverage"_ustr))
    {
      continue;
    }

    /* Depth, coverage and default normals must be known before the scene depth, HiZ, lights,
     * shadows and G-buffer exist. Inspect the localized graph so groups and reroutes are resolved.
     */
    Vector<const bNode *> pending = {input.link->fromnode};
    Set<const bNode *> visited;
    bool early_safe = true;
    while (early_safe && !pending.is_empty()) {
      const bNode &node = *pending.pop_last();
      if (!visited.add(&node)) {
        continue;
      }
      early_safe = !ELEM(node.type_legacy,
                         SH_NODE_SHADERTORGB,
                         SH_NODE_SCENE_COLOR,
                         SH_NODE_SCREENSPACE_INFO,
                         SH_NODE_SHADER_INFO,
                         SH_NODE_NPR_REFRACTION,
                         SH_NODE_RAYCAST,
                         SH_NODE_SHADOW_RAYCAST,
                         SH_NODE_BEVEL,
                         SH_NODE_NPR_INPUT,
                         SH_NODE_INPUT_AOV) &&
                   !ELEM(node.type_legacy,
                         SH_NODE_LIGHT_PROBE_COLOR,
                         SH_NODE_PLANAR_PROBE,
                         SH_NODE_RENDER_TEXTURE,
                         SH_NODE_AMBIENT_OCCLUSION,
                         SH_NODE_CURVATURE,
                         SH_NODE_STENCIL_VALUE,
                         SH_NODE_FOREACH_LIGHT_OUTPUT,
                         SH_NODE_LIGHT_EVALUATION,
                         SH_NODE_LIGHT_ACCUMULATION);
      std::string source;
      if (node.type_legacy == SH_NODE_GLSL_FUNCTION) {
        std::string error;
        early_safe = node_shader_glsl_function_source_get(node, source, error);
      }
      else if (node.type_legacy == SH_NODE_SCRIPT_EXPRESSION && node.storage != nullptr) {
        source = static_cast<const NodeShaderScriptExpression *>(node.storage)->expression;
      }
      if (!source.empty()) {
        for (const char *symbol : {"glsl_light_shadow",
                                   "glsl_light_eval",
                                   "glsl_light_probe_color",
                                   "glsl_ambient_lighting",
                                   "glsl_light_cast_shadow",
                                   "node_shader_info",
                                   "node_scene_color",
                                   "node_screenspace_info",
                                   "closure_to_rgba",
                                   "hiz_tx",
                                   "stencil_value_tx",
                                   "gbuf_",
                                   "radiance_"})
        {
          early_safe &= source.find(symbol) == std::string::npos;
        }
      }
      for (const bNodeSocket &socket : node.inputs) {
        if (socket.link && socket.link->is_used()) {
          pending.append(socket.link->fromnode);
        }
      }
    }
    if (!early_safe) {
      if (output->runtime->original) {
        result.errors.append(
            {output->runtime->original,
             std::string(input.name) + " must be available before lighting; scene buffer and "
                                       "lighting inputs are ignored"});
      }
      bke::node_remove_link(&tree, *input.link);
      disconnected = true;
    }
  }
  if (disconnected) {
    BKE_ntree_update_without_main(tree);
  }
}

/* Compile the surface through the same closure and G-buffer packing as Principled BSDF. The
 * geometric inputs still use the G-buffer prepass, including the reconstructed shading normal. */
static void gpu_material_gbuffer_build_pbr_surface(bNodeTree &tree)
{
  const bNode &output = *ntreeShaderGBufferOutputNode(&tree);

  bNode *material_output = ntreeShaderOutputNode(&tree, SHD_OUTPUT_EEVEE);
  if (material_output == nullptr || material_output->type_legacy != SH_NODE_OUTPUT_MATERIAL) {
    material_output = bke::node_add_node(nullptr, tree, "ShaderNodeOutputMaterial"_ustr);
    material_output->custom1 = SHD_OUTPUT_EEVEE;
    material_output->flag |= NODE_DO_OUTPUT;
  }
  bNode *principled = bke::node_add_node(nullptr, tree, "ShaderNodeBsdfPrincipled"_ustr);

  for (const UString identifier : {"Base Color"_ustr,
                                   "Roughness"_ustr,
                                   "Metallic"_ustr,
                                   "Specular IOR Level"_ustr,
                                   "IOR"_ustr,
                                   "Transmission Weight"_ustr,
                                   "Emission Color"_ustr,
                                   "Emission Strength"_ustr})
  {
    const bNodeSocket &src = *bke::node_find_socket(output, SOCK_IN, identifier);
    bNodeSocket &dst = *bke::node_find_socket(*principled, SOCK_IN, identifier);
    BLI_assert(src.type == dst.type);
    bke::socket_value_copy_content(dst.type, dst.default_value, src.default_value, false);
    if (bNodeLink *link = src.link) {
      bke::node_add_link(tree, *link->fromnode, *link->fromsock, *principled, dst);
      bke::node_remove_link(&tree, *link);
    }
  }
  bNodeSocket &surface = *bke::node_find_socket(*material_output, SOCK_IN, "Surface"_ustr);
  /* Inlining omits the original Surface connection in PBR mode. */
  BLI_assert(surface.link == nullptr);
  bke::node_add_link(tree,
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_OUT, "BSDF"_ustr),
                     *material_output,
                     surface);
  BKE_ntree_update_without_main(tree);
}

static void gpu_material_stencil_errors_append(const GPUMaterial &mat,
                                               const bNodeTree &source_tree,
                                               GPUMaterialFromNodeTreeResult &result)
{
  for (const bNode *node : mat.planar_probe_error_nodes) {
    if (!mat.planar_probe_error.empty()) {
      result.errors.append({node, mat.planar_probe_error});
    }
  }
  const bool marker = mat.source_material &&
                      mat.source_material->stencil_mode != MA_STENCIL_STANDARD;
  const std::string &message = marker ? mat.stencil_marker_error : mat.stencil_value_error;
  if (message.empty()) {
    return;
  }
  for (const bNode &node : source_tree.nodes) {
    if ((node.flag & NODE_DO_OUTPUT) &&
        ELEM(node.type_legacy, SH_NODE_OUTPUT_MATERIAL, SH_NODE_OUTPUT_OUTLINE_SHELL))
    {
      result.errors.append({&node, message});
    }
  }
}

GPUMaterialFromNodeTreeResult GPU_material_from_nodetree(
    Material *ma,
    bNodeTree *ntree,
    ListBaseT<LinkData> *gpumaterials,
    const char *name,
    eGPUMaterialEngine engine,
    uint64_t shader_uuid,
    bool compile_surface_graph,
    bool compile_npr_graph,
    bool compile_light_shader_graph,
    bool force_npr_graph,
    bool deferred_compilation,
    GPUCodegenCallbackFn callback,
    void *thunk,
    GPUMaterialPassReplacementCallbackFn pass_replacement_cb,
    bool outline_shell_root,
    bool enable_gbuffer_output,
    bNodeTree *world_gbuffer_tree,
    bool decal_receiver_variant,
    const uint32_t npr_capture_stage,
    Span<const GPUMaterialAttribute *> surface_attributes,
    const nodes::npr::Plan *capture_plan,
    const bool use_ray_surface,
    const uint64_t shader_graph_key,
    const uint64_t evaluation_id,
    const bNode *material_output_override)
{
  /* Material and preprocessed graph reuse must agree on the selected root. Only an
   * overridden output changes the existing cache identity. */
  const int output_id = material_output_override ? material_output_override->identifier : 0;
  const uint64_t graph_key = output_id ? get_default_hash(shader_graph_key, output_id) :
                                         shader_graph_key;
  bNodeTree *gbuffer_tree = world_gbuffer_tree ? world_gbuffer_tree : ntree;
  const bNode *gbuffer_output = enable_gbuffer_output ?
                                    ntreeShaderGBufferOutputNode(gbuffer_tree) :
                                    nullptr;
  const bool has_gbuffer = gbuffer_output && ntreeShaderGBufferOutputHasInputs(*gbuffer_output);
  /* Search if this material is not already compiled. */
  const bool cache_surface = !npr_capture_stage && ma != nullptr &&
                             ma->eevee_domain == MA_EEVEE_DOMAIN_SURFACE &&
                             engine == GPU_MAT_EEVEE && compile_surface_graph &&
                             !compile_light_shader_graph && !has_gbuffer;
  bNodeTree *cached_surface = nullptr;
  const GPUMaterial *cached_surface_owner = nullptr;
  const GPUMaterial *animation_owner = nullptr;
  for (LinkData &link : *gpumaterials) {
    GPUMaterial *mat = static_cast<GPUMaterial *>(link.data);
    if (!animation_owner && mat->engine == engine && mat->source_material == ma) {
      animation_owner = mat;
    }
    if (mat->uuid == shader_uuid && mat->graph_key == graph_key && mat->engine == engine) {
      if (mat->expression_sources.empty()) {
        mat->expression_context = existing_expression_context(*ntree);
      }
      GPU_material_profile_count(GPUMaterialProfileCounter::MaterialHits);
      if (mat->uniform_update_pending) {
        BLI_assert(mat->ubo && !mat->uniform_cpu_data.is_empty());
        GPU_uniformbuf_update(mat->ubo, mat->uniform_cpu_data.data());
        mat->uniform_update_pending = false;
        mat->flag |= GPU_MATFLAG_UPDATED;
        GPU_material_profile_count(GPUMaterialProfileCounter::UniformUpdates);
      }
      if (!deferred_compilation) {
        GPUMaterialProfileTimer profile(GPUMaterialProfileStage::LookupWait);
        GPU_pass_ensure_its_ready(mat->pass);
      }
      GPUMaterialFromNodeTreeResult cached_result{mat};
      gpu_material_stencil_errors_append(*mat, *ntree, cached_result);
      return cached_result;
    }
    /* Only preprocessing is evaluation-local. Compiled passes remain valid across updates. */
    if (mat->surface_preprocessed_tree && mat->surface_evaluation_id != evaluation_id) {
      mat->clear_surface_tree();
    }
    /* Pruning and closure weights depend on the chosen output, even for the same tree. */
    if (cache_surface && mat->surface_source_tree == ntree &&
        mat->surface_output_override_id == output_id &&
        mat->is_outline_shell == outline_shell_root &&
        (!mat->surface_has_ray_output || mat->surface_uses_ray_output == use_ray_surface))
    {
      cached_surface = mat->surface_preprocessed_tree;
      cached_surface_owner = mat;
    }
  }

  GPUMaterialFromNodeTreeResult result;

  GPUMaterial *mat = MEM_new<GPUMaterial>(__func__, engine);
  GPU_material_profile_count(GPUMaterialProfileCounter::MaterialBuilds);
  mat->source_material = ma;
  if (decal_receiver_variant) {
    mat->flag |= GPU_MATFLAG_DECAL_RECEIVER;
  }
  if (ma != nullptr && engine == GPU_MAT_EEVEE) {
    GPUMaterialProfileTimer profile(GPUMaterialProfileStage::AnimationState);
    if (animation_owner) {
      mat->animation_state = animation_owner->animation_state;
      mat->animation_state_valid = animation_owner->animation_state_valid;
    }
    else {
      auto state = std::make_shared<Vector<double>>();
      mat->animation_state_valid = BKE_material_animation_state_get(*ma, *state);
      mat->animation_state = std::move(state);
    }
  }
  /* Image Texture uses camera coordinates when its Vector is unconnected in the World.
   * The same default applies to the virtual surface, which has no mesh UV layer. */
  mat->is_world = compile_surface_graph && !compile_light_shader_graph &&
                  (ma == nullptr || world_gbuffer_tree != nullptr);
  mat->npr_capture_stage = npr_capture_stage;
  mat->is_outline_shell = outline_shell_root;
  mat->uuid = shader_uuid;
  mat->graph_key = graph_key;
  mat->name = name;
  bNodeTree *expression_root = ntree->id.orig_id ?
                                   reinterpret_cast<bNodeTree *>(ntree->id.orig_id) :
                                   ntree;
  mat->expression_root = expression_root;
  mat->expression_context = existing_expression_context(*expression_root);
  result.material = mat;

  bNodeTree *npr_localtree = nullptr;
  bNodeTree *localtree = nullptr;
  bool owns_localtree = true;
  const bool track_uniforms = cache_surface && GPU_backend_get_type() != GPU_BACKEND_METAL;
  if (track_uniforms) {
    if (animation_owner) {
      mat->uniform_revisions = animation_owner->uniform_revisions;
    }
    else {
      mat->uniform_revisions = std::make_shared<UniformTreeRevisions>();
      if (!uniform_collect_revisions(*ntree, *mat->uniform_revisions)) {
        mat->uniform_revisions.reset();
      }
    }
    if (cached_surface) {
      mat->uniform_tracking = cached_surface_owner->uniform_tracking;
      mat->uniform_tracking_supported = cached_surface_owner->uniform_tracking_supported;
      mat->uniform_tracking_tree = cached_surface;
    }
    else {
      mat->uniform_tracking = std::make_shared<nodes::ShaderUniformTracking>();
    }
  }
  if (cached_surface != nullptr) {
    GPU_material_profile_count(GPUMaterialProfileCounter::SurfaceReuses);
    localtree = cached_surface;
    /* Preprocessing has inverted Mix factors into BSDF weights. Reuse the validation of the
     * original closure graph, not the rewritten weights, which no longer express coverage. */
    mat->planar_probe_error = cached_surface_owner->planar_probe_error;
    mat->planar_probe_error_nodes = cached_surface_owner->planar_probe_error_nodes;
    mat->stencil_value_error = cached_surface_owner->stencil_value_error;
    mat->stencil_marker_error = cached_surface_owner->stencil_marker_error;
    owns_localtree = false;
    /* Begin/EndExecTree rebuild and discard the per-pass stacks. Preprocessing is the only
     * step shared here; GPU nodes, resources, flags and uniforms still belong to this mat. */
    GPUMaterialProfileTimer profile(GPUMaterialProfileStage::Execute);
    ntreeGPUMaterialNodes(localtree, mat, true);
  }
  else if (compile_surface_graph || compile_light_shader_graph) {
    /* Localize tree to create links for reroute and mute. */
    localtree = bke::node_tree_add_tree(
        nullptr, (StringRef(ntree->id.name) + " Inlined").c_str(), ntree->idname);
    localtree->flag |= NTREE_IS_GPU_SHADER_INTERNAL;
    mat->uniform_tracking_tree = track_uniforms ? localtree : nullptr;
    nodes::InlineShaderNodeTreeParams inline_params;
    inline_params.allow_preserving_repeat_zones = true;
    inline_params.target_engine_ = engine == GPU_MAT_EEVEE ? SHD_OUTPUT_EEVEE : SHD_OUTPUT_ALL;
    inline_params.material_output_override = material_output_override;
    inline_params.r_uniform_tracking = mat->uniform_tracking.get();
    inline_params.gbuffer_output = has_gbuffer ? gbuffer_output : nullptr;
    inline_params.gbuffer_output_only = world_gbuffer_tree != nullptr;
    bool inline_success;
    {
      GPUMaterialProfileTimer profile(GPUMaterialProfileStage::Inline);
      inline_success = nodes::inline_shader_node_tree(*gbuffer_tree, *localtree, inline_params);
      if (inline_success && world_gbuffer_tree != nullptr && world_gbuffer_tree != ntree) {
        inline_params.gbuffer_output = nullptr;
        inline_params.gbuffer_output_only = false;
        inline_success = nodes::inline_shader_node_tree(*ntree, *localtree, inline_params);
      }
    }

    std::string callback_inline_failure_helper;
    bool fatal_inline_error = false;
    if (track_uniforms) {
      /* Closure duplication does not copy socket provenance. Only independent, direct
       * inputs on non-closure nodes remain eligible in these graphs. */
      for (const bNode &node : localtree->nodes) {
        if (node.is_type("ShaderNodeShaderToRGB"_ustr) ||
            node.is_type("ShaderNodeNPRSurfaceDiffusion"_ustr))
        {
          mat->uniform_tracking->has_indirect_inputs = true;
          break;
        }
      }
      mat->uniform_tracking_supported = inline_success &&
                                        inline_params.r_error_messages.is_empty() &&
                                        !mat->uniform_tracking->unsupported_context;
      if (mat->uniform_tracking_supported && mat->animation_state_valid) {
        mat->uniform_tracking_supported = !mat->uniform_tracking->has_indirect_inputs &&
                                          uniform_tracking_animation_safe(
                                              *ma,
                                              mat->animation_state->as_span(),
                                              *mat->uniform_tracking);
      }
    }
    for (nodes::InlineShaderNodeTreeParams::ErrorMessage &error : inline_params.r_error_messages) {
      fatal_inline_error |= error.fatal;
      if (error.fatal && mat->inline_node_error.empty()) {
        mat->inline_node_error = error.message;
      }
      if (!inline_success && callback_inline_failure_helper.empty()) {
        const StringRef message(error.message);
        static constexpr StringRef prefix = "GLSL closure callback '";
        if (message.startswith(prefix)) {
          const StringRef helper_and_suffix = message.drop_prefix(prefix.size());
          const int64_t helper_end = helper_and_suffix.find("'");
          if (helper_end != StringRef::not_found) {
            callback_inline_failure_helper = helper_and_suffix.substr(0, helper_end);
          }
        }
      }
      if (!error.fatal || !gpu_material_bundle_error_record(mat, *error.node, error.message)) {
        result.errors.append({error.node, std::move(error.message),
                              GPUMaterialFromNodeTreeResult::WarningType(error.type)});
      }
    }

    if (compile_surface_graph) {
      if (has_gbuffer) {
        gpu_material_gbuffer_validate_inputs(*localtree, result);
        if (inline_success && inline_params.gbuffer_surface == SHD_GBUFFER_PBR)
        {
          gpu_material_gbuffer_build_pbr_surface(*localtree);
        }
      }
      gpu_material_validate_stencil_dependencies(*mat, *localtree);
      {
        GPUMaterialProfileTimer profile(GPUMaterialProfileStage::Preprocess);
        if (npr_capture_stage) {
          nodes::npr::lower(*localtree, *capture_plan, npr_capture_stage);
        }
        mat->surface_has_ray_output = ntreeGPUMaterialNodesPreprocess(
            localtree, mat, use_ray_surface);
      }
      if (cache_surface && evaluation_id != 0 && inline_success && result.errors.is_empty() &&
          mat->inline_node_error.empty() && gpu_material_can_cache_surface_tree(*localtree))
      {
        mat->surface_evaluation_id = evaluation_id;
        mat->surface_source_tree = ntree;
        mat->surface_output_override_id = output_id;
        mat->surface_preprocessed_tree = localtree;
        mat->surface_uses_ray_output = use_ray_surface;
        owns_localtree = false;
      }
      GPUMaterialProfileTimer profile(GPUMaterialProfileStage::Execute);
      ntreeGPUMaterialNodes(localtree, mat, true);
      if (inline_params.gbuffer_surface != SHD_GBUFFER_MATERIAL) {
        /* Material Output can set this even when its Surface and attached NPR are inactive. */
        mat->flag &= ~GPU_MATFLAG_NPR;
      }
    }
    if (compile_light_shader_graph) {
      ntreeGPULightShaderNodes(localtree, mat);
    }
    if (!fatal_inline_error && !inline_success && !callback_inline_failure_helper.empty()) {
      gpu_material_force_glsl_closure_callback_inline_error(
          mat, callback_inline_failure_helper);
    }
  }
  if (compile_npr_graph && (!has_gbuffer || gbuffer_output->custom1 == SHD_GBUFFER_MATERIAL)) {
    if (force_npr_graph || npr_tree_get(ntree) != nullptr) {
      GPU_material_flag_set(mat, GPU_MATFLAG_NPR);
    }
    if (GPU_material_flag_get(mat, GPU_MATFLAG_NPR)) {
      GPUMaterialProfileTimer profile(GPUMaterialProfileStage::NPR);
      nodes::InlineShaderNodeTreeParams inline_params;
      npr_localtree = ntreeGPUNPRNodes(ntree, mat, inline_params, capture_plan);
      for (auto &error : inline_params.r_error_messages) {
        if (error.fatal && mat->inline_node_error.empty()) {
          mat->inline_node_error = error.message;
        }
        if (!error.fatal || !gpu_material_bundle_error_record(mat, *error.node, error.message)) {
          result.errors.append({error.node, std::move(error.message)});
        }
      }
    }
  }

  if (!surface_attributes.is_empty()) {
    GPU_material_flag_set(mat, GPU_MATFLAG_NPR);
    if (!gpu_node_graph_capture_attributes(mat->graph, surface_attributes)) {
      mat->inline_node_error = "NPR capture exceeds the mesh vertex attribute limit";
    }
  }
  mat->expression_root = nullptr;
  {
    GPUMaterialProfileTimer profile(GPUMaterialProfileStage::Textures);
    gpu_material_ramp_texture_build(mat);
    gpu_material_sky_texture_build(mat);
  }

  /* Use default material pass when possible. */
  if (!mat->inline_node_error.empty()) {
    /* A valid fallback pass must not hide an invalid authored Bundle interface. */
    mat->pass = nullptr;
  }
  else if (GPUPass *default_pass = pass_replacement_cb ? pass_replacement_cb(thunk, mat) : nullptr) {
    mat->pass = default_pass;
    GPU_pass_acquire(mat->pass);
    /* WORKAROUND:
     * The node tree code is never executed in default replaced passes,
     * but the GPU validation will still complain if the node tree UBO is not bound.
     * So we create a dummy UBO with (at least) the size of the default material one (192 bytes).
     * We allocate 256 bytes to leave some room for future changes. */
    mat->ubo = GPU_uniformbuf_create_ex(256, nullptr, "Dummy UBO");
  }
  else {
    /* Create source code and search pass cache for an already compiled version. */
    mat->pass = GPU_generate_pass(
        mat, &mat->graph, mat->name.c_str(), engine, deferred_compilation, callback, thunk, false);
  }

  /* Determine whether we should generate an optimized variant of the graph.
   * Heuristic is based on complexity of default material pass and shader node graph. */
  if (GPU_pass_should_optimize(mat->pass)) {
    mat->optimized_pass = GPU_generate_pass(
        mat, &mat->graph, mat->name.c_str(), engine, true, callback, thunk, true);
  }

  gpu_node_graph_free_nodes(&mat->graph);

#if 0
  /* Dump localtree to a .dot file */
  std::cout << ">>>>>>>>>>>>>>>>>" << name << std::endl
            << blender::bke::node_tree_to_dot(*localtree) << std::endl;
#endif

  if (mat->uniform_tracking_supported) {
    mat->uniform_unsafe_sources.extend(mat->uniform_tracking->unsafe_sources);
  }
  if (!mat->surface_preprocessed_tree) {
    mat->uniform_tracking.reset();
  }
  mat->uniform_tracking_tree = nullptr;
  mat->uniform_origins.clear();
  /* Only free after GPU_pass_shader_get where gpu::UniformBuf read data from the local
   * tree. */
  if (localtree != nullptr && owns_localtree) {
    GPUMaterialProfileTimer profile(GPUMaterialProfileStage::Cleanup);
    BKE_id_free(nullptr, &localtree->id);
  }
  if (npr_localtree != nullptr) {
    BKE_id_free(nullptr, &npr_localtree->id);
  }

  /* Note that even if building the shader fails in some way, we want to keep
   * it to avoid trying to compile again and again, and simply do not use
   * the actual shader on drawing. */
  LinkData *link = MEM_new_zeroed<LinkData>("GPUMaterialLink");
  link->data = mat;
  BLI_addtail(gpumaterials, link);

  gpu_material_stencil_errors_append(*mat, *ntree, result);
  return result;
}

/* Make sure the two enums are actually the same. */
static_assert(int(GPUMaterialFromNodeTreeResult::WarningType::Error) ==
              int(nodes::NodeWarningType::Error));
static_assert(int(GPUMaterialFromNodeTreeResult::WarningType::Warning) ==
              int(nodes::NodeWarningType::Warning));
static_assert(int(GPUMaterialFromNodeTreeResult::WarningType::Info) ==
              int(nodes::NodeWarningType::Info));

GPUMaterial *GPU_material_from_callbacks(eGPUMaterialEngine engine,
                                         ConstructGPUMaterialFn construct_function_cb,
                                         GPUCodegenCallbackFn generate_code_function_cb,
                                         void *thunk,
                                         const uint64_t uuid)
{
  /* Allocate a new material and its material graph. */
  GPUMaterial *material = MEM_new<GPUMaterial>(__func__, engine);
  material->uuid = uuid;

  /* Construct the material graph by adding and linking the necessary GPU material nodes. */
  construct_function_cb(thunk, material);

  /* Create and initialize the texture storing color bands used by Ramp and Curve nodes. */
  gpu_material_ramp_texture_build(material);

  /* Lookup an existing pass in the cache or generate a new one. */
  material->pass = GPU_generate_pass(material,
                                     &material->graph,
                                     __func__,
                                     engine,
                                     false,
                                     generate_code_function_cb,
                                     thunk,
                                     false);

  /* Determine whether we should generate an optimized variant of the graph.
   * Heuristic is based on complexity of default material pass and shader node graph. */
  if (GPU_pass_should_optimize(material->pass)) {
    material->optimized_pass = GPU_generate_pass(material,
                                                 &material->graph,
                                                 __func__,
                                                 engine,
                                                 true,
                                                 generate_code_function_cb,
                                                 thunk,
                                                 true);
  }

  gpu_node_graph_free_nodes(&material->graph);

  return material;
}

int GPU_material_uniform_source_register(GPUMaterial *material, const bNodeSocket *socket)
{
  if (!material || !material->uniform_tracking_tree || !material->uniform_tracking_supported ||
      &socket->owner_tree() != material->uniform_tracking_tree)
  {
    return 0;
  }
  const nodes::ShaderUniformTarget *target = material->uniform_tracking->sources.lookup_ptr(
      socket);
  if (!target) {
    return 0;
  }
  const bNode &node = socket->owner_node();
  if (node.identifier != target->node_identifier || node.name != target->node_name ||
      socket->identifier != target->socket_identifier || socket->in_out != target->in_out ||
      socket->type != target->socket_type)
  {
    /* Preprocessing may delete/replace a socket and reuse its address. */
    return 0;
  }
  if (material->uniform_tracking->has_indirect_inputs && !target->independent_input) {
    material->uniform_unsafe_sources.append(target->source);
    return 0;
  }
  if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED && STREQ(socket->identifier, "Base Color")) {
    /* A monochrome layout may omit color channels. An already colored layout can
     * represent any later input, including grey. */
    const float4 color(socket->default_value_typed<bNodeSocketValueRGBA>()->value);
    if (!GPUNodeStack{GPU_VEC4, color}.might_be_tinted()) {
      material->uniform_unsafe_sources.append(target->source);
      return 0;
    }
  }
  for (const int i : material->uniform_origins.index_range()) {
    if (material->uniform_origins[i] == target->source) {
      return i + 1;
    }
  }
  material->uniform_origins.append(target->source);
  return material->uniform_origins.size();
}

void GPU_material_uniform_capture_input(GPUMaterial *material,
                                        const GPUInput &input,
                                        size_t byte_offset)
{
  if (!input.uniform_source_index || !material->uniform_tracking_supported) {
    return;
  }
  const auto &source = material->uniform_origins[input.uniform_source_index - 1];
  if (gpu_type_element_count(input.type) != source.components ||
      !ELEM(input.type,
            GPU_FLOAT,
            GPU_INT,
            GPU_INT2,
            GPU_INT3,
            GPU_INT4,
            GPU_VEC3,
            GPU_VEC4,
            GPU_UINT,
            GPU_UINT2,
            GPU_UINT3,
            GPU_UINT4))
  {
    material->uniform_unsafe_sources.append(source);
    return;
  }
  material->uniform_bindings.append({source, byte_offset, source.components});
}

void GPU_material_uniform_capture_data(GPUMaterial *material, const void *data, size_t size)
{
  if (!material->uniform_bindings.is_empty()) {
    material->uniform_cpu_data.resize(size);
    memcpy(material->uniform_cpu_data.data(), data, size);
  }
}

static uint32_t uniform_tree_uid(const bNodeTree &tree)
{
  return tree.id.orig_id ? tree.id.orig_id->session_uid : tree.id.session_uid;
}

static const bNodeSocket *uniform_source_resolve(const Material &material,
                                                 const nodes::ShaderUniformSource &source)
{
  const bNodeTree *tree = material.nodetree;
  if (!tree) {
    return nullptr;
  }
  for (const auto &step : source.group_path) {
    if (uniform_tree_uid(*tree) != step.parent_tree_uid) {
      return nullptr;
    }
    const bNode *group = tree->node_by_id(step.group_node_identifier);
    if (!group || !group->is_group() || !group->id) {
      return nullptr;
    }
    tree = reinterpret_cast<const bNodeTree *>(group->id);
    if (uniform_tree_uid(*tree) != step.child_tree_uid) {
      return nullptr;
    }
  }
  if (uniform_tree_uid(*tree) != source.tree_uid) {
    return nullptr;
  }
  const bNode *node = tree->node_by_id(source.node_identifier);
  if (!node) {
    return nullptr;
  }
  const auto &sockets = source.in_out == SOCK_IN ? node->inputs : node->outputs;
  for (const bNodeSocket &socket : sockets) {
    if (socket.identifier == source.socket_identifier && socket.type == source.socket_type) {
      return &socket;
    }
  }
  return nullptr;
}

static bool uniform_change_matches(const UniformChange &change,
                                   const nodes::ShaderUniformSource &source)
{
  return change.tree_uid == source.tree_uid &&
         change.socket->owner_node().identifier == source.node_identifier &&
         change.socket->identifier == source.socket_identifier &&
         change.socket->in_out == source.in_out && change.socket->type == source.socket_type;
}

/* The existing exact snapshot includes every supported Action curve and its full RNA path.
 * Only the final value word of a curve may differ; every identity word must still match. */
static bool animation_uniform_changes(const Material &material,
                                      Span<double> old_state,
                                      Span<double> state,
                                      Vector<UniformChange> &changes,
                                      bool include_unchanged = false)
{
  if (old_state.size() != state.size() || !material.nodetree) {
    return false;
  }
  Map<uint32_t, const bNodeTree *> trees;
  StructRNA *socket_rna = RNA_struct_find("NodeSocket");
  if (!socket_rna) {
    return false;
  }
  const auto visit = [&](const auto &self, const bNodeTree &tree) -> void {
    if (trees.contains(uniform_tree_uid(tree))) {
      return;
    }
    trees.add_new(uniform_tree_uid(tree), &tree);
    /* Copy-on-evaluation replaces socket runtimes. Rebuild owner links before resolving
     * stable source identities; never consult an owner pointer from a previous evaluation. */
    tree.ensure_topology_cache();
    for (const bNode &node : tree.nodes) {
      if (node.id && GS(node.id->name) == ID_NT) {
        self(self, *reinterpret_cast<const bNodeTree *>(node.id));
      }
    }
  };
  visit(visit, *material.nodetree);
  int64_t index = 0;
  const auto same = [&]() {
    if (index >= state.size() || state[index] != old_state[index]) {
      return false;
    }
    index++;
    return true;
  };
  while (index < state.size()) {
    if (state[index] < 0.0) {
      return false;
    }
    const uint32_t uid = uint32_t(state[index]);
    if (!same() || !same() || !same() || index >= state.size()) {
      return false;
    }
    const int count = int(state[index]);
    if (!same() || count < 0 || count > state.size() - index) {
      return false;
    }
    const bNodeTree *tree = trees.lookup_default(uid, nullptr);
    if (!tree) {
      return false;
    }
    for (int curve = 0; curve < count; curve++) {
      if (index >= state.size()) {
        return false;
      }
      const int length = int(state[index]);
      if (!same() || length < 0 || length > state.size() - index - 2) {
        return false;
      }
      std::string path;
      path.reserve(length);
      for (int c = 0; c < length; c++) {
        path.push_back(char(uint8_t(state[index])));
        if (!same()) {
          return false;
        }
      }
      const int component = int(state[index]);
      if (!same() || index >= state.size()) {
        return false;
      }
      const uint32_t bits = uint32_t(state[index]);
      if (include_unchanged || bits != uint32_t(old_state[index])) {
        PointerRNA owner = RNA_id_pointer_create(const_cast<ID *>(&tree->id));
        PointerRNA ptr;
        PropertyRNA *property = nullptr;
        if (!RNA_path_resolve_property(&owner, path.c_str(), &ptr, &property) ||
            !RNA_struct_is_a(ptr.type, socket_rna))
        {
          return false;
        }
        changes.append({uid, static_cast<const bNodeSocket *>(ptr.data), component, bits});
      }
      index++;
    }
  }
  return !changes.is_empty();
}

static bool uniform_tracking_animation_safe(const Material &material,
                                            Span<double> state,
                                            const nodes::ShaderUniformTracking &tracking)
{
  if (tracking.unsafe_sources.is_empty()) {
    return true;
  }
  Vector<UniformChange> animated;
  if (!animation_uniform_changes(material, state, state, animated, true)) {
    return false;
  }
  for (const auto &source : tracking.unsafe_sources) {
    for (const auto &value : animated) {
      if (uniform_change_matches(value, source)) {
        return false;
      }
    }
  }
  return true;
}

static bool uniform_apply_changes(Material *material,
                                  Span<UniformChange> changes,
                                  Span<double> state)
{
  if (!material || material->gpumaterial.is_empty()) {
    return false;
  }
  GPUMaterial *first = static_cast<GPUMaterial *>(
      material->gpumaterial.first()->data);
  const bool animated = !state.is_empty();
  Vector<bool> covered(changes.size(), false);
  struct Pending {
    GPUMaterial *material;
    Vector<uint8_t> data;
  };
  Vector<Pending> pending;
  /* Validate every pass before changing any shadow UBO. No GPU calls in this evaluation path. */
  for (LinkData &link : material->gpumaterial) {
    GPUMaterial *mat = static_cast<GPUMaterial *>(link.data);
    if (!mat->uniform_tracking_supported || mat->engine != GPU_MAT_EEVEE ||
        GPU_material_status(mat) != GPU_MAT_SUCCESS || mat->optimized_pass ||
        (!animated && mat->uniform_revisions != first->uniform_revisions) ||
        (animated && (!mat->animation_state_valid || !mat->animation_state ||
                      mat->animation_state->as_span() != first->animation_state->as_span() ||
                      mat->uses_referenced_object_data || !mat->generated_sources.is_empty())))
    {
      return false;
    }
    for (const auto &unsafe : mat->uniform_unsafe_sources) {
      for (const auto &change : changes) {
        if (uniform_change_matches(change, unsafe)) {
          return false;
        }
      }
    }
    Pending item{mat, {}};
    for (const MaterialUniformBinding &binding : mat->uniform_bindings) {
      for (const int i : changes.index_range()) {
        const auto &change = changes[i];
        if (uniform_change_matches(change, binding.source)) {
          if (!mat->ubo || change.component < 0 || change.component >= binding.components ||
              binding.byte_offset + binding.components * sizeof(float) >
                  mat->uniform_cpu_data.size() ||
              uniform_source_resolve(*material, binding.source) != change.socket)
          {
            return false;
          }
          if (item.data.is_empty()) {
            item.data = mat->uniform_cpu_data;
          }
          memcpy(item.data.data() + binding.byte_offset + change.component * sizeof(float),
                 &change.bits,
                 sizeof(float));
          covered[i] = true;
        }
      }
    }
    if (!item.data.is_empty()) {
      pending.append(std::move(item));
    }
  }
  for (const bool found : covered) {
    if (!found) {
      return false;
    }
  }
  auto new_state = animated ? std::make_shared<Vector<double>>(state) : first->animation_state;
  for (Pending &item : pending) {
    item.material->uniform_cpu_data = std::move(item.data);
    item.material->uniform_update_pending = true;
  }
  for (LinkData &link : material->gpumaterial) {
    GPUMaterial *mat = static_cast<GPUMaterial *>(link.data);
    mat->animation_state = new_state;
    /* Never retain evaluated node pointers through another depsgraph evaluation. */
    mat->clear_surface_tree();
  }
  return true;
}

bool GPU_material_animation_uniform_update(Material *material, Span<double> state)
{
  if (!material || material->gpumaterial.is_empty()) {
    return false;
  }
  const GPUMaterial *first = static_cast<GPUMaterial *>(material->gpumaterial.first()->data);
  Vector<UniformChange> changes;
  return first->uniform_tracking_supported && first->animation_state_valid &&
         first->animation_state &&
         animation_uniform_changes(*material, first->animation_state->as_span(), state, changes) &&
         uniform_apply_changes(material, changes, state);
}

bool GPU_material_uniform_update_from_nodetree(Material *material)
{
  if (!material || material->gpumaterial.is_empty() || !material->nodetree) {
    return false;
  }
  if (uniform_has_animation(material->adt)) {
    return false;
  }
  const GPUMaterial *first = static_cast<GPUMaterial *>(material->gpumaterial.first()->data);
  if (!first->uniform_tracking_supported || !first->uniform_revisions) {
    return false;
  }
  UniformTreeRevisions &previous = *first->uniform_revisions;
  UniformTreeRevisions current;
  Vector<UniformChange> changes;
  if (!uniform_collect_revisions(*material->nodetree, current, &previous, &changes) ||
      current.trees.size() != previous.trees.size() || current.texts != previous.texts ||
      changes.is_empty() || !uniform_apply_changes(material, changes, {}))
  {
    return false;
  }
  previous = std::move(current);
  return true;
}

bool GPU_material_animation_state_matches(ListBaseT<LinkData> *gpumaterial,
                                          Span<double> state,
                                          int *r_reject_reason)
{
  const auto reject = [&](const int reason) {
    if (r_reject_reason) {
      *r_reject_reason = reason;
    }
    return false;
  };
  if (gpumaterial->is_empty()) {
    return reject(13);
  }
  for (LinkData &link : *gpumaterial) {
    GPUMaterial *mat = static_cast<GPUMaterial *>(link.data);
    if (!mat->animation_state_valid || !mat->animation_state) {
      return reject(2);
    }
    if (mat->engine != GPU_MAT_EEVEE || GPU_material_status(mat) != GPU_MAT_SUCCESS) {
      return reject(12);
    }
    if (mat->animation_state->as_span() != state) {
      return reject(9);
    }
  }
  /* Evaluated node trees may have been replaced during animation evaluation. Keep GPU data,
   * but discard preprocessing trees holding references to the previous evaluated nodes. */
  for (LinkData &link : *gpumaterial) {
    GPUMaterial *mat = static_cast<GPUMaterial *>(link.data);
    mat->clear_surface_tree();
  }
  return true;
}

void GPU_material_free_single(GPUMaterial *material)
{
  MEM_delete(material);
}

void GPU_material_free(ListBaseT<LinkData> *gpumaterial)
{
  for (LinkData &link : *gpumaterial) {
    GPUMaterial *material = static_cast<GPUMaterial *>(link.data);
    GPU_material_free_single(material);
  }
  gpumaterial->free_no_destruct();
}

void GPU_materials_free(Main *bmain)
{
  for (Material &ma : bmain->materials) {
    GPU_material_free(&ma.gpumaterial);
  }

  for (World &wo : bmain->worlds) {
    GPU_material_free(&wo.gpumaterial);
  }

  for (Light &la : bmain->lights) {
    GPU_material_free(&la.gpumaterial);
  }

  BKE_material_defaults_free_gpu();
}

const char *GPU_material_get_name(GPUMaterial *material)
{
  return material->name.c_str();
}

uint64_t GPU_material_uuid_get(GPUMaterial *mat)
{
  return mat->uuid;
}

uint64_t GPU_material_graph_key_get(const GPUMaterial *mat)
{
  return mat->graph_key;
}

Material *GPU_material_get_material(GPUMaterial *material)
{
  return material->source_material;
}

bool GPU_material_is_world(const GPUMaterial *material)
{
  return material->is_world;
}

uint32_t GPU_material_npr_capture_stage(const GPUMaterial *material)
{
  return material->npr_capture_stage;
}

bool GPU_material_is_outline_shell(const GPUMaterial *material)
{
  return material->is_outline_shell;
}

bool GPU_material_outline_shell_has_alpha(const GPUMaterial *material)
{
  return material->outline_shell_has_alpha;
}

void GPU_material_outline_shell_alpha_set(GPUMaterial *material, bool has_alpha)
{
  material->outline_shell_has_alpha = has_alpha;
}

GPUPass *GPU_material_get_pass(GPUMaterial *material)
{
  /* If an optimized pass variant is available, and optimization is
   * flagged as complete, we use this one instead. */
  return GPU_material_optimization_status(material) == GPU_MAT_OPTIMIZATION_SUCCESS ?
             material->optimized_pass :
             material->pass;
}

gpu::Shader *GPU_material_get_shader(GPUMaterial *material)
{
  return GPU_pass_shader_get(GPU_material_get_pass(material));
}

GPUMaterialStatus GPU_material_status(GPUMaterial *mat)
{
  if (!mat->planar_probe_error.empty() || !mat->stencil_value_error.empty() ||
      !mat->inline_node_error.empty())
  {
    return GPU_MAT_FAILED;
  }
  switch (GPU_pass_status(mat->pass)) {
    case GPU_PASS_SUCCESS:
      return GPU_MAT_SUCCESS;
    case GPU_PASS_QUEUED:
      return GPU_MAT_QUEUED;
    default:
      return GPU_MAT_FAILED;
  }
}

std::string GPU_material_error_message(GPUMaterial *material)
{
  if (!material->planar_probe_error.empty()) {
    return material->planar_probe_error;
  }
  if (!material->inline_node_error.empty()) {
    return material->inline_node_error;
  }
  if (!material->stencil_value_error.empty()) {
    return material->stencil_value_error;
  }
  return GPU_pass_error_message(material->pass);
}

void GPU_material_expression_source_add(GPUMaterial *material,
                                        const bNode &node,
                                        gpu::ShaderDiagnosticSource source,
                                        std::string signature)
{
  auto context = material->expression_context.lock();
  if (!context && material->expression_root) {
    context = bke::shader_node_compile_context_get(*material->expression_root);
    material->expression_context = context;
  }
  if (!context) {
    return;
  }
  const bNode &original = node.runtime->original ? *node.runtime->original : node;
  const bNodeTree &owner = original.owner_tree();
  bNodeTree &tree = owner.id.orig_id ? *reinterpret_cast<bNodeTree *>(owner.id.orig_id) :
                                       const_cast<bNodeTree &>(owner);
  {
    std::lock_guard lock(context->mutex);
    if (!context->valid) {
      return;
    }
    const uint64_t origin_key = (uint64_t(tree.id.session_uid) << 32) |
                                uint32_t(original.identifier);
    context->signatures.add_overwrite(origin_key, signature);
  }
  bke::shader_node_compile_reference_add(tree, original.identifier, context);
  material->expression_sources.push_back(std::move(source));
  material->expression_origins.append(
      {tree.id.session_uid, original.identifier, std::move(signature)});
}

void GPU_material_node_error_record(GPUMaterial *material,
                                    const bNode &node,
                                    std::string signature,
                                    std::string message)
{
  const int64_t previous_count = material->expression_origins.size();
  GPU_material_expression_source_add(
      material,
      node,
      {"node_inline_error_" + std::to_string(node.identifier), "", ""},
      std::move(signature));
  if (material->expression_origins.size() != previous_count) {
    const auto &origin = material->expression_origins.last();
    material->inline_diagnostics.append(
        {origin.tree_uid, origin.node_id, origin.signature, std::move(message)});
  }
}

const std::vector<gpu::ShaderDiagnosticSource> &GPU_material_expression_diagnostic_sources(
    const GPUMaterial *material)
{
  return material->expression_sources;
}

void GPU_material_expression_diagnostics_publish(GPUMaterial *material,
                                                 const StringRef context_key,
                                                 const std::shared_ptr<const void> &context_owner,
                                                 const uint64_t sync_epoch)
{
  auto context = material->expression_context.lock();
  if (!context) {
    return;
  }
  /* Copy under the pass lock, release it before taking the root revision lock. */
  const auto errors = material->pass ? GPU_pass_expression_errors(material->pass) :
                                      std::vector<gpu::ShaderDiagnostic>{};
  Vector<bke::ShaderNodeCompileContext::Message> messages = material->inline_diagnostics;
  if (GPU_material_status(material) == GPU_MAT_FAILED) {
    for (const auto &error : errors) {
      for (size_t i = 0; i < material->expression_sources.size(); i++) {
        if (material->expression_sources[i].function_name == error.function_name) {
          const auto &origin = material->expression_origins[i];
          const auto &source = material->expression_sources[i];
          const std::string message = source.constructor.empty() && !source.evaluation_target.empty() ?
              source.evaluation_target + ": " + error.message : error.message;
          messages.append({origin.tree_uid, origin.node_id, origin.signature, message});
        }
      }
    }
  }
  const std::string variant = std::to_string(int(material->engine)) + "/" +
                              std::to_string(material->uuid) + "/" +
                              std::to_string(material->graph_key);
  std::lock_guard lock(context->mutex);
  if (!context->valid) {
    return;
  }
  messages.remove_if([&](const auto &message) {
    const uint64_t origin_key = (uint64_t(message.tree_uid) << 32) | uint32_t(message.node_id);
    const std::string *signature = context->signatures.lookup_ptr(origin_key);
    return signature == nullptr || *signature != message.signature;
  });
  context->snapshots.remove_if([](const auto &item) { return item.value.owner.expired(); });
  auto &snapshot = context->snapshots.lookup_or_add_default(std::string(context_key));
  if (sync_epoch < snapshot.sync_epoch) {
    return;
  }
  if (sync_epoch != snapshot.sync_epoch) {
    snapshot.variants.clear();
    snapshot.sync_epoch = sync_epoch;
  }
  snapshot.owner = context_owner;
  snapshot.variants.add_overwrite(variant, std::move(messages));
}

eGPUMaterialOptimizationStatus GPU_material_optimization_status(GPUMaterial *mat)
{
  if (!GPU_pass_should_optimize(mat->pass)) {
    return GPU_MAT_OPTIMIZATION_SKIP;
  }

  switch (GPU_pass_status(mat->optimized_pass)) {
    case GPU_PASS_SUCCESS:
      return GPU_MAT_OPTIMIZATION_SUCCESS;
    case GPU_PASS_QUEUED:
      return GPU_MAT_OPTIMIZATION_QUEUED;
    default:
      BLI_assert_unreachable();
      return GPU_MAT_OPTIMIZATION_SKIP;
  }
}

uint64_t GPU_material_compilation_timestamp(GPUMaterial *mat)
{
  return GPU_pass_compilation_timestamp(mat->pass);
}

double GPU_material_compilation_time(GPUMaterial *mat)
{
  return GPU_pass_compilation_time(GPU_material_get_pass(mat));
}

int GPU_material_recompile_serial_get(const GPUMaterial *mat)
{
  if (mat->source_material == nullptr) {
    return 0;
  }

  const Material *source_material = gpu_material_recompile_serial_key(mat->source_material);
  std::lock_guard lock(g_material_recompile_serials_mutex);
  const auto serial = g_material_recompile_serials.find(source_material);
  return serial == g_material_recompile_serials.end() ? 0 : serial->second;
}

void GPU_material_recompile_serial_increment(Material *material)
{
  if (material == nullptr) {
    return;
  }

  const Material *source_material = gpu_material_recompile_serial_key(material);
  std::lock_guard lock(g_material_recompile_serials_mutex);
  int &serial = g_material_recompile_serials[source_material];
  serial = (serial == INT_MAX) ? 1 : serial + 1;
}

void GPU_material_recompile_serial_clear(const Material *material)
{
  if (material == nullptr) {
    return;
  }

  std::lock_guard lock(g_material_recompile_serials_mutex);
  g_material_recompile_serials.erase(material);
}

void GPU_material_planar_probe_used_set(GPUMaterial *mat, bool used)
{
  mat->uses_planar_probe = used;
}

bool GPU_material_planar_probe_used(const GPUMaterial *mat)
{
  return mat != nullptr && mat->uses_planar_probe;
}

void GPU_material_stencil_value_used_set(GPUMaterial *mat)
{
  mat->uses_stencil_value = true;
}

void GPU_material_render_texture_register(GPUMaterial *mat, const int uid)
{
  mat->render_texture_ids.append_non_duplicates(uid);
}

Span<int> GPU_material_render_texture_ids(const GPUMaterial *mat)
{
  return mat->render_texture_ids;
}

bool GPU_material_stencil_value_used(const GPUMaterial *mat)
{
  return mat != nullptr && mat->uses_stencil_value;
}

void GPU_material_stencil_value_readable_set(GPUMaterial *mat)
{
  mat->reads_stencil_value = true;
}

bool GPU_material_stencil_value_readable(const GPUMaterial *mat)
{
  return mat != nullptr && mat->reads_stencil_value;
}

void GPU_material_stencil_surface_used_set(GPUMaterial *mat)
{
  mat->uses_stencil_surface = true;
}

bool GPU_material_stencil_surface_used(const GPUMaterial *mat)
{
  return mat != nullptr && mat->uses_stencil_surface;
}

void GPU_material_stencil_surface_readable_set(GPUMaterial *mat)
{
  mat->reads_stencil_surface = true;
}

bool GPU_material_stencil_surface_readable(const GPUMaterial *mat)
{
  return mat != nullptr && mat->reads_stencil_surface;
}

StringRef GPU_material_stencil_marker_error(const GPUMaterial *mat)
{
  return mat ? StringRef(mat->stencil_marker_error) : StringRef();
}

bool GPU_material_has_surface_output(GPUMaterial *mat)
{
  return mat->has_surface_output || GPU_material_has_gbuffer_output(mat, GPU_GBUFFER_COLOR);
}

bool GPU_material_has_volume_output(GPUMaterial *mat)
{
  return mat->has_volume_output;
}

bool GPU_material_has_displacement_output(GPUMaterial *mat)
{
  return mat->has_displacement_output;
}

bool GPU_material_has_depth_offset_output(GPUMaterial *mat)
{
  return mat->has_depth_offset_output;
}

bool GPU_material_has_gbuffer_output(const GPUMaterial *mat, eGPUMaterialGBufferOutput channel)
{
  return mat != nullptr && mat->gbuffer_outputs[channel];
}

bool GPU_material_has_tessellation_output(GPUMaterial *mat)
{
  return mat->has_tessellation_output;
}

bool GPU_material_has_filter_output(GPUMaterial *mat)
{
  return mat->has_filter_output;
}

bool GPU_material_has_light_shader_output(GPUMaterial *mat)
{
  return mat != nullptr && mat->has_light_shader_output;
}

bool GPU_material_has_glsl_light_shader_eval(const GPUMaterial *mat)
{
  return mat != nullptr && mat->has_glsl_light_shader_eval;
}

bool GPU_material_has_shader_info_shadow_classification(const GPUMaterial *mat)
{
  return mat != nullptr && mat->has_shader_info_shadow_classification;
}

bool GPU_material_has_shader_info_cast_shadow(const GPUMaterial *mat)
{
  return mat != nullptr && mat->has_shader_info_cast_shadow;
}

bool GPU_material_has_node_soft_shadow(const GPUMaterial *mat)
{
  return mat != nullptr && mat->has_node_soft_shadow;
}

bool GPU_material_has_node_shadow_cache(const GPUMaterial *mat)
{
  return mat != nullptr && mat->node_shadow_cache_quality != 0;
}

int GPU_material_node_shadow_cache_quality(const GPUMaterial *mat)
{
  return mat != nullptr ? mat->node_shadow_cache_quality : 0;
}

bool GPU_material_principled_npr_v2_has(const GPUMaterial *mat)
{
  return mat != nullptr && mat->has_principled_npr_v2;
}

bool GPU_material_surface_diffusion_has(const GPUMaterial *mat)
{
  return mat != nullptr && mat->has_surface_diffusion;
}

void GPU_material_surface_diffusion_set(GPUMaterial *mat)
{
  mat->has_surface_diffusion = true;
}

eGPUMaterialNPRFeature GPU_material_npr_features_get(const GPUMaterial *mat)
{
  return mat != nullptr ? mat->npr_features : GPU_MAT_NPR_FEATURE_NONE;
}

bool GPU_material_uses_hiz_data(const GPUMaterial *mat)
{
  return mat != nullptr && mat->uses_hiz_data;
}

int GPU_material_filter_sdf_ensure(GPUMaterial *material, const GPUNodeLink *image)
{
  if (!image || image->link_type != GPU_NODE_LINK_OUTPUT || !image->output) {
    return -1;
  }
  /* Resolve after shader groups and reroutes are inlined, in the same image-only
   * index space used by Pass Input. Never retain links past shader compilation. */
  const GPUNode &source = *image->output->node;
  if (!STREQ(source.name, "node_filter_graph_input")) {
    return -1;
  }
  const int index = int(std::get<float>(source.inputs.first()->constant_data));
  Vector<int> &inputs = material->filter_sdf_inputs;
  const int existing = inputs.first_index_of_try(index);
  if (existing >= 0) {
    return existing;
  }
  inputs.append(index);
  return inputs.size() - 1;
}

Span<int> GPU_material_filter_sdf_inputs(const GPUMaterial *material)
{
  return material->filter_sdf_inputs;
}

int GPU_material_filter_object_info_ensure(GPUMaterial *material, Object *object)
{
  if (material == nullptr || object == nullptr) {
    return -1;
  }

  const int existing_index = material->filter_object_infos.first_index_of_try(object);
  if (existing_index != -1) {
    return existing_index;
  }

  material->filter_object_infos.append(object);
  return material->filter_object_infos.size() - 1;
}

static Object *gpu_material_referenced_object_original(Object *object)
{
  if (object == nullptr) {
    return nullptr;
  }
  if (object->id.orig_id != nullptr) {
    return reinterpret_cast<Object *>(object->id.orig_id);
  }
  return object;
}

uint32_t GPU_material_referenced_object_ensure(GPUMaterial *material,
                                               Object *object,
                                               eGPUReferencedObjectDataFlag flags)
{
  if (material == nullptr) {
    return 0;
  }
  material->uses_referenced_object_data = true;

  Object *original = gpu_material_referenced_object_original(object);
  if (original == nullptr) {
    return 0;
  }

  /* Temporary Main IDs intentionally do not receive session UIDs. Referenced-object requests
   * from runtime-only graphs must degrade to the shader default instead of tripping the UID assert. */
  if (original->id.tag & ID_TAG_TEMP_MAIN) {
    return 0;
  }
  if (original->id.session_uid == 0) {
    BKE_lib_libblock_session_uid_ensure(&original->id);
  }
  const uint32_t session_uid = original->id.session_uid;
  if (session_uid == 0) {
    return 0;
  }

  for (GPUReferencedObject &entry : material->referenced_objects) {
    if (entry.session_uid == session_uid) {
      entry.flags |= flags;
      return session_uid;
    }
  }

  GPUReferencedObject entry;
  entry.object = original;
  entry.session_uid = session_uid;
  entry.flags = flags;
  material->referenced_objects.append(entry);
  return session_uid;
}

bool GPU_material_uses_referenced_object_data(const GPUMaterial *material)
{
  return material != nullptr && material->uses_referenced_object_data;
}

uint64_t GPU_light_shader_parameter_key(const char *name)
{
  /* Stable FNV-1a key. Draw Manager checks full names for collisions before upload. */
  uint64_t key = 14695981039346656037ull;
  for (const unsigned char *p = reinterpret_cast<const unsigned char *>(name); *p; p++) {
    key = (key ^ *p) * 1099511628211ull;
  }
  return key;
}

uint64_t GPU_material_light_shader_parameter_ensure(GPUMaterial *material,
                                                   const char *name,
                                                   Object *object)
{
  GPULightShaderParameterRequest request;
  STRNCPY(request.name, name);
  request.key = GPU_light_shader_parameter_key(request.name);
  if (!material) {
    return request.key;
  }
  material->uses_referenced_object_data = true;
  if (object) {
    request.object_uid = GPU_material_referenced_object_ensure(
        material, object, GPU_REFERENCED_OBJECT_DATA_LIGHT);
    if (request.object_uid == 0) {
      return request.key;
    }
  }
  for (const auto &existing : material->light_shader_parameters) {
    if (existing.object_uid == request.object_uid && STREQ(existing.name, request.name)) {
      return request.key;
    }
  }
  material->light_shader_parameters.append(request);
  return request.key;
}

Span<GPULightShaderParameterRequest> GPU_material_light_shader_parameters(const GPUMaterial *material)
{
  return material ? material->light_shader_parameters.as_span() : Span<GPULightShaderParameterRequest>();
}

int GPU_material_referenced_object_count(const GPUMaterial *material)
{
  return (material != nullptr) ? material->referenced_objects.size() : 0;
}

const GPUReferencedObject *GPU_material_referenced_object_get(const GPUMaterial *material,
                                                              int index)
{
  if (material == nullptr || index < 0 || index >= material->referenced_objects.size()) {
    return nullptr;
  }
  return &material->referenced_objects[index];
}

int GPU_material_filter_object_info_count(const GPUMaterial *material)
{
  return (material != nullptr) ? material->filter_object_infos.size() : 0;
}

Object *GPU_material_filter_object_info_get(const GPUMaterial *material, int index)
{
  if (material == nullptr || index < 0 || index >= material->filter_object_infos.size()) {
    return nullptr;
  }
  return material->filter_object_infos[index];
}

int GPU_material_filter_mask_object_append(GPUMaterial *material, Object *object)
{
  if (material == nullptr || object == nullptr) {
    return -1;
  }

  material->filter_mask_objects.append(object);
  return material->filter_mask_objects.size() - 1;
}

int GPU_material_filter_mask_object_count(const GPUMaterial *material)
{
  return (material != nullptr) ? material->filter_mask_objects.size() : 0;
}

Object *GPU_material_filter_mask_object_get(const GPUMaterial *material, int index)
{
  if (material == nullptr || index < 0 || index >= material->filter_mask_objects.size()) {
    return nullptr;
  }
  return material->filter_mask_objects[index];
}

/**
 * Generated sources (e.g. GLSL Function nodes) are not processed by the shader tool, so their
 * `out` / `inout` parameters keep the bare qualifier. On Metal these expand to `thread`, which
 * passes the argument by value and silently drops every write. Inject the same argument
 * decorators the shader tool adds (`out T _out_sta name _out_end`), which become references in
 * MSL and expand to nothing in GLSL.
 */
static std::string metal_argument_decorator_injection(StringRefNull source)
{
  const auto is_ident_start = [](char c) { return std::isalpha((unsigned char)c) || c == '_'; };
  const auto is_ident = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
  const int64_t len = int64_t(source.size());
  const char *src = source.c_str();

  /* Returns the end of the identifier starting at `i` (after skipping whitespace), or -1. */
  const auto next_ident = [&](int64_t i, int64_t &r_start) -> int64_t {
    while (i < len && std::isspace((unsigned char)src[i])) {
      i++;
    }
    if (i >= len || !is_ident_start(src[i])) {
      return -1;
    }
    r_start = i;
    while (i < len && is_ident(src[i])) {
      i++;
    }
    return i;
  };

  std::string result;
  result.reserve(source.size() + source.size() / 8);
  int64_t i = 0;
  /* Only rewrite qualifiers inside parentheses (parameter lists). */
  int paren_depth = 0;
  while (i < len) {
    /* Copy comments verbatim. */
    if (src[i] == '/' && i + 1 < len && (src[i + 1] == '/' || src[i + 1] == '*')) {
      const bool line = src[i + 1] == '/';
      int64_t end = line ? source.find('\n', i) : source.find("*/", i + 2);
      end = (end == -1) ? len : (line ? end : end + 2);
      result.append(src + i, end - i);
      i = end;
      continue;
    }
    if (!is_ident_start(src[i])) {
      paren_depth += (src[i] == '(') - (src[i] == ')');
      result += src[i++];
      continue;
    }
    int64_t word_end = i;
    while (word_end < len && is_ident(src[word_end])) {
      word_end++;
    }
    const StringRef word(src + i, word_end - i);
    result.append(word.data(), word.size());
    if (paren_depth <= 0 || (word != "out" && word != "inout")) {
      i = word_end;
      continue;
    }
    /* `out [precision] Type name` */
    int64_t type_start, name_start;
    int64_t type_end = next_ident(word_end, type_start);
    if (type_end != -1) {
      const StringRef type(src + type_start, type_end - type_start);
      if (ELEM(type, "highp", "mediump", "lowp")) {
        type_end = next_ident(type_end, type_start);
      }
    }
    const int64_t name_end = (type_end == -1) ? -1 : next_ident(type_end, name_start);
    if (name_end == -1 ||
        ELEM(StringRef(src + name_start, name_end - name_start), "_out_sta", "_inout_sta"))
    {
      i = word_end;
      continue;
    }
    result.append(src + word_end, name_start - word_end);
    result += " _" + std::string(word) + "_sta ";
    result.append(src + name_start, name_end - name_start);
    result += " _" + std::string(word) + "_end ";
    i = name_end;
  }
  return result;
}

void GPU_material_generated_source_add(GPUMaterial *material,
                                       StringRefNull filename,
                                       Span<StringRefNull> dependencies,
                                       StringRefNull content,
                                       bool shadow_independent)
{
  if (material == nullptr || filename.is_empty() || content.is_empty()) {
    return;
  }

  GPUMaterialGeneratedSource generated_source;
  generated_source.filename = filename;
  generated_source.content = (GPU_backend_get_type() == GPU_BACKEND_METAL) ?
                                 metal_argument_decorator_injection(content) :
                                 std::string(content);
  generated_source.shadow_independent = shadow_independent;
  generated_source.dependencies.reserve(dependencies.size());
  for (const StringRefNull dependency : dependencies) {
    if (!dependency.is_empty()) {
      generated_source.dependencies.append(dependency);
    }
  }

  for (GPUMaterialGeneratedSource &existing_source : material->generated_sources) {
    if (existing_source.filename == generated_source.filename) {
      existing_source.dependencies = std::move(generated_source.dependencies);
      existing_source.content = std::move(generated_source.content);
      existing_source.shadow_independent = shadow_independent;
      return;
    }
  }

  material->generated_sources.append(generated_source);
}

int GPU_material_generated_source_count(const GPUMaterial *material)
{
  return (material != nullptr) ? material->generated_sources.size() : 0;
}

const GPUMaterialGeneratedSource *GPU_material_generated_source_get(const GPUMaterial *material,
                                                                    int index)
{
  if (material == nullptr || index < 0 || index >= material->generated_sources.size()) {
    return nullptr;
  }
  return &material->generated_sources[index];
}

bool GPU_material_flag_get(const GPUMaterial *mat, eGPUMaterialFlag flag)
{
  return (mat->flag & flag) != 0;
}

bool GPU_material_has_outline_output(const GPUMaterial *mat)
{
  return mat != nullptr && !BLI_listbase_is_empty(&mat->graph.outlink_outlines);
}

eGPUMaterialFlag GPU_material_flag(const GPUMaterial *mat)
{
  return mat->flag;
}

void GPU_material_flag_set(GPUMaterial *mat, eGPUMaterialFlag flag)
{
  if ((flag & GPU_MATFLAG_GLOSSY) && (mat->flag & GPU_MATFLAG_GLOSSY)) {
    /* Tag material using multiple glossy BSDF as using clear coat. */
    mat->flag |= GPU_MATFLAG_COAT;
  }
  mat->flag |= flag;
}

void GPU_material_set_time_dependent(GPUMaterial *mat)
{
  mat->is_time_dependent = true;
}

bool GPU_material_is_time_dependent(const GPUMaterial *mat)
{
  if (mat->is_time_dependent) {
    return true;
  }
  for (const GPUMaterialTexture &texture : mat->graph.textures) {
    if (texture.ima && texture.iuser_available && (texture.iuser.flag & IMA_ANIM_ALWAYS) &&
        BKE_image_is_animated(texture.ima))
    {
      return true;
    }
  }
  return false;
}

void GPU_material_uniform_buffer_create(GPUMaterial *material, ListBaseT<LinkData> *inputs)
{
  material->ubo = GPU_uniformbuf_create_from_list(inputs, material->name.c_str(), material);
}

gpu::UniformBuf *GPU_material_uniform_buffer_get(GPUMaterial *material)
{
  return material->ubo;
}

ListBaseT<GPUMaterialAttribute> GPU_material_attributes(const GPUMaterial *material)
{
  return material->graph.attributes;
}

int GPU_raycast_attribute_id(const UString name)
{
  if (name.is_empty()) {
    return 0;
  }
  static std::mutex mutex;
  static Map<UString, int> ids;
  std::lock_guard lock(mutex);
  return ids.lookup_or_add_cb(name, [&]() { return int(ids.size()) + 1; });
}

void GPU_material_raycast_attributes_set(GPUMaterial *mat, Span<UString> names)
{
  mat->raycast_attribute_names = Vector<UString>(names);
}

Span<UString> GPU_material_raycast_attributes(const GPUMaterial *mat)
{
  return mat->raycast_attribute_names;
}

ListBaseT<GPUMaterialTexture> GPU_material_textures(GPUMaterial *material)
{
  return material->graph.textures;
}

const GPUUniformAttrList *GPU_material_uniform_attributes(const GPUMaterial *material)
{
  const GPUUniformAttrList *attrs = &material->graph.uniform_attrs;
  return attrs->count > 0 ? attrs : nullptr;
}

const ListBaseT<GPULayerAttr> *GPU_material_layer_attributes(const GPUMaterial *material)
{
  const ListBaseT<GPULayerAttr> *attrs = &material->graph.layer_attrs;
  return !attrs->is_empty() ? attrs : nullptr;
}

GPUNodeGraph *gpu_material_node_graph(GPUMaterial *material)
{
  return &material->graph;
}

void GPU_material_closure_uv_source_push(GPUMaterial *material, StringRefNull source)
{
  GPU_material_closure_uv_source_push(material, source, GPU_VEC2);
}

void GPU_material_closure_uv_source_push(GPUMaterial *material,
                                         StringRefNull source,
                                         GPUType source_type)
{
  if (material == nullptr) {
    return;
  }
  material->closure_uv_source_stack.append(std::string(source));
  material->closure_uv_source_type_stack.append(source_type);
}

void GPU_material_closure_uv_source_pop(GPUMaterial *material)
{
  if (material == nullptr || material->closure_uv_source_stack.is_empty()) {
    return;
  }
  material->closure_uv_source_stack.pop_last();
  if (!material->closure_uv_source_type_stack.is_empty()) {
    material->closure_uv_source_type_stack.pop_last();
  }
}

StringRefNull GPU_material_closure_uv_source_get(const GPUMaterial *material)
{
  if (material == nullptr || material->closure_uv_source_stack.is_empty()) {
    return {};
  }
  return material->closure_uv_source_stack.last();
}

GPUType GPU_material_closure_uv_source_type_get(const GPUMaterial *material)
{
  if (material == nullptr || material->closure_uv_source_type_stack.is_empty()) {
    return GPU_NONE;
  }
  return material->closure_uv_source_type_stack.last();
}

void GPU_material_closure_uv_gradient_source_push(GPUMaterial *material,
                                                  StringRefNull dx_source,
                                                  StringRefNull dy_source)
{
  if (material == nullptr) {
    return;
  }
  material->closure_uv_dx_source_stack.append(std::string(dx_source));
  material->closure_uv_dy_source_stack.append(std::string(dy_source));
}

void GPU_material_closure_uv_gradient_source_pop(GPUMaterial *material)
{
  if (material == nullptr || material->closure_uv_dx_source_stack.is_empty() ||
      material->closure_uv_dy_source_stack.is_empty())
  {
    return;
  }
  material->closure_uv_dx_source_stack.pop_last();
  material->closure_uv_dy_source_stack.pop_last();
}

void GPU_material_closure_uv_gradient_source_get(const GPUMaterial *material,
                                                 StringRefNull &r_dx_source,
                                                 StringRefNull &r_dy_source)
{
  r_dx_source = {};
  r_dy_source = {};
  if (material == nullptr || material->closure_uv_dx_source_stack.is_empty() ||
      material->closure_uv_dy_source_stack.is_empty())
  {
    return;
  }
  r_dx_source = material->closure_uv_dx_source_stack.last();
  r_dy_source = material->closure_uv_dy_source_stack.last();
}

void GPU_material_closure_callback_input_frame_push(GPUMaterial *material,
                                                    Span<GPUMaterialClosureCallbackInput> inputs)
{
  if (material == nullptr) {
    return;
  }

  GPUMaterialClosureCallbackFrameStorage frame;
  frame.inputs.reserve(inputs.size());
  for (const GPUMaterialClosureCallbackInput &input : inputs) {
    GPUMaterialClosureCallbackInputStorage stored_input;
    stored_input.closure_output_node_id = input.closure_output_node_id;
    stored_input.item_key = std::string(input.item_key.data(), size_t(input.item_key.size()));
    stored_input.type = input.type;
    stored_input.function_input_index = input.function_input_index;
    frame.inputs.append(std::move(stored_input));
  }
  material->closure_callback_input_frame_stack.append(std::move(frame));
}

void GPU_material_closure_callback_input_frame_pop(GPUMaterial *material)
{
  if (material == nullptr || material->closure_callback_input_frame_stack.is_empty()) {
    return;
  }
  material->closure_callback_input_frame_stack.pop_last();
}

bool GPU_material_closure_callback_input_find(const GPUMaterial *material,
                                              const int closure_output_node_id,
                                              const StringRef item_key,
                                              GPUType &r_type,
                                              int &r_function_input_index,
                                              bool &r_is_ancestor_capture)
{
  r_type = GPU_NONE;
  r_function_input_index = -1;
  r_is_ancestor_capture = false;
  if (material == nullptr || material->closure_callback_input_frame_stack.is_empty()) {
    return false;
  }

  const auto &frames = material->closure_callback_input_frame_stack;
  for (const GPUMaterialClosureCallbackInputStorage &input : frames.last().inputs) {
    if (input.closure_output_node_id == closure_output_node_id &&
        StringRef(input.item_key) == item_key)
    {
      r_type = input.type;
      r_function_input_index = input.function_input_index;
      return true;
    }
  }

  /* Inputs from an outer callback function are not in scope in the nested function. Treat them as
   * an unsupported capture instead of aliasing their inN index to the nested frame. */
  for (int64_t frame_index = frames.size() - 1; frame_index-- > 0;) {
    for (const GPUMaterialClosureCallbackInputStorage &input : frames[frame_index].inputs) {
      if (input.closure_output_node_id == closure_output_node_id &&
          StringRef(input.item_key) == item_key)
      {
        r_is_ancestor_capture = true;
        return false;
      }
    }
  }
  return false;
}

bool GPU_material_closure_callback_input_frame_error_set(GPUMaterial *material,
                                                         const StringRef error)
{
  if (material == nullptr || material->closure_callback_input_frame_stack.is_empty()) {
    return false;
  }
  GPUMaterialClosureCallbackFrameStorage &frame =
      material->closure_callback_input_frame_stack.last();
  if (frame.error.empty()) {
    frame.error = std::string(error);
  }
  return true;
}

bool GPU_material_closure_callback_input_frame_error_get(const GPUMaterial *material,
                                                         std::string &r_error)
{
  r_error.clear();
  if (material == nullptr || material->closure_callback_input_frame_stack.is_empty()) {
    return false;
  }
  r_error = material->closure_callback_input_frame_stack.last().error;
  return !r_error.empty();
}

/* Resources */

gpu::Texture **gpu_material_sky_texture_layer_set(
    GPUMaterial *mat, int width, int height, const float *pixels, float *row)
{
  /* In order to put all sky textures into one 2D array texture,
   * we need them to be the same size. */
  BLI_assert(width == GPU_SKY_WIDTH);
  BLI_assert(height == GPU_SKY_HEIGHT);
  UNUSED_VARS_NDEBUG(width, height);

  if (mat->sky_builder == nullptr) {
    mat->sky_builder = MEM_new_uninitialized<GPUSkyBuilder>("GPUSkyBuilder");
    mat->sky_builder->current_layer = 0;
  }

  int layer = mat->sky_builder->current_layer;
  *row = float(layer);

  if (*row == MAX_GPU_SKIES) {
    printf("Too many sky textures in shader!\n");
  }
  else {
    float *dst = reinterpret_cast<float *>(mat->sky_builder->pixels[layer]);
    memcpy(dst, pixels, sizeof(float) * GPU_SKY_WIDTH * GPU_SKY_HEIGHT * 4);
    mat->sky_builder->current_layer += 1;
  }

  return &mat->sky_tex;
}

gpu::Texture **gpu_material_ramp_texture_row_set(GPUMaterial *mat,
                                                 int size,
                                                 const float *pixels,
                                                 float *r_row)
{
  /* In order to put all the color-bands into one 1D array texture,
   * we need them to be the same size. */
  BLI_assert(size == CM_TABLE + 1);
  UNUSED_VARS_NDEBUG(size);

  if (mat->coba_builder == nullptr) {
    mat->coba_builder = MEM_new_uninitialized<GPUColorBandBuilder>("GPUColorBandBuilder");
    mat->coba_builder->current_layer = 0;
  }

  int layer = mat->coba_builder->current_layer;
  *r_row = float(layer);

  if (*r_row == MAX_COLOR_BAND) {
    printf("Too many color band in shader! Remove some Curve, Black Body or Color Ramp Node.\n");
  }
  else {
    float *dst = reinterpret_cast<float *>(mat->coba_builder->pixels[layer]);
    memcpy(dst, pixels, sizeof(float) * (CM_TABLE + 1) * 4);
    mat->coba_builder->current_layer += 1;
  }

  return &mat->coba_tex;
}

static void gpu_material_ramp_texture_build(GPUMaterial *mat)
{
  if (mat->coba_builder == nullptr) {
    return;
  }

  GPUColorBandBuilder *builder = mat->coba_builder;

  mat->coba_tex = GPU_texture_create_1d_array("mat_ramp",
                                              CM_TABLE + 1,
                                              builder->current_layer,
                                              1,
                                              gpu::TextureFormat::SFLOAT_32_32_32_32,
                                              GPU_TEXTURE_USAGE_SHADER_READ,
                                              reinterpret_cast<float *>(builder->pixels));

  MEM_delete(builder);
  mat->coba_builder = nullptr;
}

static void gpu_material_sky_texture_build(GPUMaterial *mat)
{
  if (mat->sky_builder == nullptr) {
    return;
  }

  mat->sky_tex = GPU_texture_create_2d_array("mat_sky",
                                             GPU_SKY_WIDTH,
                                             GPU_SKY_HEIGHT,
                                             mat->sky_builder->current_layer,
                                             1,
                                             gpu::TextureFormat::SFLOAT_32_32_32_32,
                                             GPU_TEXTURE_USAGE_SHADER_READ,
                                             reinterpret_cast<float *>(mat->sky_builder->pixels));

  MEM_delete(mat->sky_builder);
  mat->sky_builder = nullptr;
}

/* Code generation */

void GPU_material_output_surface(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_surface) {
    material->graph.outlink_surface = link;
    material->has_surface_output = true;
  }
}

void GPU_material_output_volume(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_volume) {
    material->graph.outlink_volume = link;
    material->has_volume_output = true;
  }
}

void GPU_material_output_displacement(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_displacement) {
    material->graph.outlink_displacement = link;
    material->has_displacement_output = true;
  }
}

void GPU_material_output_thickness(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_thickness) {
    material->graph.outlink_thickness = link;
  }
}

void GPU_material_output_depth_offset(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_depth_offset) {
    material->graph.outlink_depth_offset = link;
    material->has_depth_offset_output = true;
  }
}

void GPU_material_output_gbuffer(GPUMaterial *material,
                                 eGPUMaterialGBufferOutput channel,
                                 GPUNodeLink *link)
{
  GPUNodeLink *&output = material->graph.outlink_gbuffer[channel];
  if (output == nullptr && link != nullptr) {
    output = link;
    material->gbuffer_outputs[channel] = true;
    if (channel == GPU_GBUFFER_COLOR) {
      material->flag |= GPU_MATFLAG_EMISSION;
    }
  }
}

void GPU_material_output_tessellation(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_tessellation) {
    material->graph.outlink_tessellation = link;
    material->has_tessellation_output = true;
  }
}

void GPU_material_output_npr(GPUMaterial *material, GPUNodeLink *link)
{
  if (!material->graph.outlink_npr) {
    material->graph.outlink_npr = link;
  }
}

void GPU_material_output_filter(GPUMaterial *material, GPUNodeLink *link)
{
  GPU_material_output_filter_item(material, 0, link);
}

void GPU_material_output_filter_item(GPUMaterial *material, int identifier, GPUNodeLink *link)
{
  if (link != nullptr && !material->graph.outlink_filter) {
    material->graph.outlink_filter = link;
    material->has_filter_output = true;
  }
  if (link == nullptr) {
    return;
  }
  GPUNodeGraphOutputLink *filter_link = MEM_new<GPUNodeGraphOutputLink>(__func__);
  filter_link->hash = identifier;
  filter_link->outlink = link;
  BLI_addtail(&material->graph.outlink_filters, filter_link);
  material->has_filter_output = true;
}

void GPU_material_output_light_shader(GPUMaterial *material, GPUNodeLink *link)
{
  if (link != nullptr && !material->graph.outlink_light_shader) {
    material->graph.outlink_light_shader = link;
    material->has_light_shader_output = true;
  }
}

void GPU_material_glsl_light_shader_eval_set(GPUMaterial *material)
{
  if (material != nullptr) {
    material->has_glsl_light_shader_eval = true;
  }
}

void GPU_material_shader_info_shadow_classification_set(GPUMaterial *material)
{
  if (material != nullptr) {
    material->has_shader_info_shadow_classification = true;
  }
}

void GPU_material_shader_info_cast_shadow_set(GPUMaterial *material)
{
  material->has_shader_info_cast_shadow = true;
}

void GPU_material_node_soft_shadow_set(GPUMaterial *material)
{
  if (material != nullptr) {
    material->has_node_soft_shadow = true;
  }
}

void GPU_material_node_shadow_cache_set(GPUMaterial *material, int quality)
{
  if (material != nullptr) {
    material->node_shadow_cache_quality = material->node_shadow_cache_quality == 0 ?
                                              quality :
                                              std::min(material->node_shadow_cache_quality,
                                                       quality);
  }
}

void GPU_material_principled_npr_v2_set(GPUMaterial *material)
{
  if (material != nullptr) {
    material->has_principled_npr_v2 = true;
  }
}

void GPU_material_npr_features_add(GPUMaterial *material, eGPUMaterialNPRFeature features)
{
  if (material != nullptr) {
    material->npr_features |= features;
  }
}

void GPU_material_hiz_data_set(GPUMaterial *material)
{
  if (material != nullptr) {
    material->uses_hiz_data = true;
  }
}

void GPU_material_add_output_link_aov(GPUMaterial *material, GPUNodeLink *link, int hash)
{
  GPUNodeGraphOutputLink *aov_link = MEM_new_zeroed<GPUNodeGraphOutputLink>(__func__);
  aov_link->outlink = link;
  aov_link->hash = hash;
  BLI_addtail(&material->graph.outlink_aovs, aov_link);
}

void GPU_material_add_output_link_outline(GPUMaterial *material, GPUNodeLink *link)
{
  GPUNodeGraphOutputLink *outline_link = MEM_new_zeroed<GPUNodeGraphOutputLink>(__func__);
  outline_link->outlink = link;
  BLI_addtail(&material->graph.outlink_outlines, outline_link);
}

void GPU_material_add_output_link_composite(GPUMaterial *material, GPUNodeLink *link)
{
  GPUNodeGraphOutputLink *compositor_link = MEM_new_zeroed<GPUNodeGraphOutputLink>(__func__);
  compositor_link->outlink = link;
  BLI_addtail(&material->graph.outlink_compositor, compositor_link);
}

static bool gpu_node_link_uses_closure_callback_input(const GPUNodeGraph &graph,
                                                      const GPUNodeLink *root_link)
{
  if (root_link == nullptr) {
    return false;
  }
  if (root_link->link_type == GPU_NODE_LINK_FUNCTION_CALL) {
    return root_link->function_call != nullptr &&
           StringRef(root_link->function_call).startswith("$OUT = in");
  }
  if (root_link->link_type != GPU_NODE_LINK_OUTPUT || root_link->output == nullptr) {
    return false;
  }

  Set<const GPUNode *> visited_nodes;
  Vector<const GPUNode *> nodes_to_visit;
  nodes_to_visit.append(root_link->output->node);
  while (!nodes_to_visit.is_empty()) {
    const GPUNode *node = nodes_to_visit.pop_last();
    if (node == nullptr || !visited_nodes.add(node)) {
      continue;
    }
    for (const GPUInput &input : node->inputs) {
      if (input.source == GPU_SOURCE_FUNCTION_CALL && input.function_call != nullptr &&
          StringRef(input.function_call).startswith("$OUT = in"))
      {
        return true;
      }
      if (input.source == GPU_SOURCE_OUTPUT && input.link != nullptr &&
          input.link->output != nullptr)
      {
        nodes_to_visit.append(input.link->output->node);
      }
    }

    /* Zone start nodes are implicit dependencies of their matching zone end nodes. */
    if (node->is_zone_end) {
      for (const GPUNode &zone_node : graph.nodes) {
        if (zone_node.zone_index == node->zone_index && !zone_node.is_zone_end) {
          nodes_to_visit.append(&zone_node);
        }
      }
    }
  }
  return false;
}

char *GPU_material_split_sub_function(GPUMaterial *material,
                                      GPUType return_type,
                                      GPUNodeLink **link,
                                      StringRefNull dependency_name,
                                      const bool preserve_shading_state)
{
  if (!material->closure_callback_input_frame_stack.is_empty() &&
      gpu_node_link_uses_closure_callback_input(material->graph,
                                                link != nullptr ? *link : nullptr))
  {
    GPU_material_closure_callback_input_frame_error_set(
        material,
        "Callback input-dependent graph cannot be captured by a legacy zero-input GPU "
        "sub-function");
  }

  const char *set_function = GPU_material_set_function(return_type);
  if (!set_function || !GPU_link(material, set_function, *link, link)) {
    return nullptr;
  }

  GPUNodeGraphFunctionLink *func_link = MEM_new_zeroed<GPUNodeGraphFunctionLink>(__func__);
  func_link->mode = GPU_NODE_GRAPH_FUNCTION_LEGACY;
  func_link->outlink = *link;
  func_link->return_type = return_type;
    func_link->preserve_shading_state = preserve_shading_state;
  SNPRINTF(func_link->name, "ntree_fn%d", material->generated_function_len++);
  if (!dependency_name.is_empty()) {
    BLI_strncpy(func_link->dependency_name, dependency_name.c_str(), sizeof(func_link->dependency_name));
  }
  BLI_addtail(&material->graph.material_functions, func_link);

  return func_link->name;
}

char *GPU_material_split_closure_scope_function(GPUMaterial *material,
                                                GPUType return_type,
                                                GPUNodeLink **link,
                                                StringRefNull dependency_name,
                                                Vector<GPUNodeLink *> &r_captured_inputs,
                                                Vector<GPUType> &r_captured_types)
{
  r_captured_inputs.clear();
  r_captured_types.clear();
  if (!material->closure_callback_input_frame_stack.is_empty() &&
      gpu_node_link_uses_closure_callback_input(material->graph,
                                                link != nullptr ? *link : nullptr))
  {
    GPU_material_closure_callback_input_frame_error_set(
        material,
        "Callback input-dependent graph cannot be captured by a legacy zero-input GPU "
        "sub-function");
  }

  const char *set_function = GPU_material_set_function(return_type);
  if (!set_function || !GPU_link(material, set_function, *link, link)) {
    return nullptr;
  }

  GPUNode *root = (*link && (*link)->output) ? (*link)->output->node : nullptr;
  GPUNodeLink *func_outlink = *link;
  Vector<const GPUOutput *> captured_outputs;
  Vector<GPUNodeLink *> captured_links;
  Vector<GPUType> captured_types;

  if (root != nullptr) {
    Set<const GPUNode *> reachable;
    Vector<const GPUNode *> worklist;
    worklist.append(root);
    while (!worklist.is_empty()) {
      const GPUNode *node = worklist.pop_last();
      if (!reachable.add(node)) {
        continue;
      }
      for (const GPUInput &input : node->inputs) {
        if (input.link && input.link->output && input.link->output->node) {
          worklist.append(input.link->output->node);
        }
      }
      if (node->is_zone_end) {
        for (const GPUNode &node2 : material->graph.nodes) {
          if (node2.zone_index == node->zone_index && !node2.is_zone_end) {
            worklist.append(&node2);
          }
        }
      }
    }

    auto is_ident_char = [](const unsigned char ch) {
      return std::isalnum(ch) || ch == '_';
    };
    auto contains_identifier_match = [&](const char *text,
                                         const char *ident,
                                         const bool prefix_only) {
      if (text == nullptr || ident == nullptr || ident[0] == '\0') {
        return false;
      }
      const size_t ident_len = strlen(ident);
      const char *pos = text;
      while ((pos = strstr(pos, ident)) != nullptr) {
        const bool left_ok = (pos == text) || !is_ident_char(static_cast<unsigned char>(pos[-1]));
        const bool right_ok = prefix_only || !is_ident_char(static_cast<unsigned char>(pos[ident_len]));
        if (left_ok && right_ok) {
          return true;
        }
        pos += ident_len;
      }
      return false;
    };
    auto contains_identifier = [&](const char *text, const char *ident) {
      return contains_identifier_match(text, ident, false);
    };
    auto strip_glsl_comments = [](StringRef src) {
      std::string out;
      out.reserve(src.size());
      for (int64_t i = 0; i < src.size(); i++) {
        const char ch = src[i];
        const char next = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (ch == '/' && next == '/') {
          out.push_back(' ');
          i++;
          while (i + 1 < src.size() && src[i + 1] != '\n') {
            i++;
          }
          continue;
        }
        if (ch == '/' && next == '*') {
          out.push_back(' ');
          i += 2;
          while (i < src.size()) {
            if (src[i] == '\n') {
              out.push_back('\n');
            }
            if (src[i] == '*' && i + 1 < src.size() && src[i + 1] == '/') {
              i++;
              break;
            }
            i++;
          }
          continue;
        }
        out.push_back(ch);
      }
      return out;
    };

    Set<StringRef> stateful_generated_sources;
    for (const GPUMaterialGeneratedSource &src : material->generated_sources) {
      const std::string stripped = strip_glsl_comments(src.content);
      const char *text = stripped.c_str();
      if (contains_identifier(text, "npr_diffusion") ||
          contains_identifier(text, "npr_diffusion_weight") ||
          contains_identifier(text, "npr_diffusion_scope") ||
          contains_identifier(text, "g_npr_diffusion") ||
          contains_identifier(text, "g_npr_diffusion_weight") ||
          contains_identifier(text, "g_npr_diffusion_scope") ||
          contains_identifier(text, "sd.emission") ||
          contains_identifier(text, "sd.transmittance") ||
          contains_identifier(text, "sd.holdout") ||
          contains_identifier(text, "sd.npr_rim") ||
          contains_identifier(text, "sd.closures") ||
          contains_identifier_match(text, "closure_", true))
      {
        stateful_generated_sources.add(src.filename);
      }
    }

    auto node_directly_touches_scope = [&](const GPUNode *node) {
      if (STRPREFIX(node->name, "npr_diffusion_") ||
          STRPREFIX(node->name, "npr_surface_diffusion") || node->zone_index != -1)
      {
        return true;
      }
      if (node->dependency_name[0] != '\0' &&
          stateful_generated_sources.contains(StringRef(node->dependency_name)))
      {
        return true;
      }
      for (const GPUOutput &output : node->outputs) {
        if (output.type == GPU_CLOSURE) {
          return true;
        }
      }
      for (const GPUInput &input : node->inputs) {
        if (input.type == GPU_CLOSURE) {
          return true;
        }
      }
      return false;
    };

    Map<StringRef, bool> fn_touches_scope_cache;
    Set<StringRef> fn_visiting;
    std::function<bool(const GPUNodeGraphFunctionLink &)> function_touches_scope;
    auto calls_scope_material_function = [&](const char *call_str) {
      if (call_str == nullptr) {
        return false;
      }
      for (const GPUNodeGraphFunctionLink &fn : material->graph.material_functions) {
        if (contains_identifier(call_str, fn.name) && function_touches_scope(fn)) {
          return true;
        }
      }
      return false;
    };
    function_touches_scope = [&](const GPUNodeGraphFunctionLink &fn) -> bool {
      if (fn.preserve_shading_state) {
        return true;
      }
      const StringRef fn_name(fn.name);
      if (const bool *cached = fn_touches_scope_cache.lookup_ptr(fn_name)) {
        return *cached;
      }
      if (!fn_visiting.add(fn_name)) {
        return false;
      }
      bool result = false;
      Set<const GPUNode *> fn_visited;
      Vector<const GPUNode *> fn_stack;
      if (fn.mode == GPU_NODE_GRAPH_FUNCTION_LEGACY) {
        if (fn.outlink && fn.outlink->output && fn.outlink->output->node) {
          fn_stack.append(fn.outlink->output->node);
        }
      }
      else {
        for (int output_index = 0; output_index < fn.outputs_len; output_index++) {
          if (fn.outputs[output_index].outlink && fn.outputs[output_index].outlink->output &&
              fn.outputs[output_index].outlink->output->node)
          {
            fn_stack.append(fn.outputs[output_index].outlink->output->node);
          }
        }
      }
      while (!fn_stack.is_empty() && !result) {
        const GPUNode *fn_node = fn_stack.pop_last();
        if (!fn_visited.add(fn_node)) {
          continue;
        }
        if (node_directly_touches_scope(fn_node)) {
          result = true;
          break;
        }
        for (const GPUInput &input : fn_node->inputs) {
          if (input.source == GPU_SOURCE_FUNCTION_CALL &&
              calls_scope_material_function(input.function_call))
          {
            result = true;
            break;
          }
          if (input.link && input.link->output && input.link->output->node) {
            fn_stack.append(input.link->output->node);
          }
        }
      }
      fn_visiting.remove(fn_name);
      fn_touches_scope_cache.add_new(fn_name, result);
      return result;
    };

    Map<const GPUNode *, Vector<const GPUNode *>> consumers;
    Set<const GPUNode *> scope_nodes;
    Vector<const GPUNode *> scope_worklist;
    for (const GPUNode *node : reachable) {
      bool touches_scope = node_directly_touches_scope(node);
      for (const GPUInput &input : node->inputs) {
        if (!touches_scope && input.source == GPU_SOURCE_FUNCTION_CALL &&
            calls_scope_material_function(input.function_call))
        {
          touches_scope = true;
        }
        if (input.source == GPU_SOURCE_OUTPUT && input.link && input.link->output &&
            input.link->output->node)
        {
          const GPUNode *prod = input.link->output->node;
          if (reachable.contains(prod)) {
            consumers.lookup_or_add_default(prod).append(node);
          }
        }
      }
      if (node->is_zone_end) {
        for (const GPUNode *node2 : reachable) {
          if (node2->zone_index == node->zone_index && !node2->is_zone_end) {
            consumers.lookup_or_add_default(node2).append(node);
          }
        }
      }
      if (touches_scope && scope_nodes.add(node)) {
        scope_worklist.append(node);
      }
    }

    while (!scope_worklist.is_empty()) {
      const GPUNode *node = scope_worklist.pop_last();
      if (const Vector<const GPUNode *> *node_consumers = consumers.lookup_ptr(node)) {
        for (const GPUNode *consumer : *node_consumers) {
          if (scope_nodes.add(consumer)) {
            scope_worklist.append(consumer);
          }
        }
      }
    }

    bool scope_has_zone = false;
    for (const GPUNode *node : scope_nodes) {
      if (node->zone_index != -1) {
        scope_has_zone = true;
        break;
      }
    }
    if (!scope_has_zone && scope_nodes.contains(root)) {
      auto scalar_cost_of = [](const GPUType type) {
        switch (type) {
          case GPU_FLOAT:
          case GPU_INT:
          case GPU_BOOL:
            return 1;
          case GPU_VEC2:
            return 2;
          case GPU_VEC3:
            return 3;
          case GPU_VEC4:
            return 4;
          case GPU_MAT3:
            return 9;
          case GPU_MAT4:
            return 16;
          default:
            return 1;
        }
      };

      struct CaptureGroup {
        const GPUNode *producer = nullptr;
        Vector<const GPUOutput *> outputs;
        int scalar_cost = 0;
        int subgraph_weight = 0;
        int order = 0;
      };

      Map<const GPUNode *, int> group_index_map;
      Vector<CaptureGroup> groups;
      Set<const GPUNode *> visited;
      Set<const GPUOutput *> captured_set;
      worklist.append(root);
      while (!worklist.is_empty()) {
        const GPUNode *node = worklist.pop_last();
        if (!visited.add(node)) {
          continue;
        }
        for (const GPUInput &input : node->inputs) {
          if (input.source != GPU_SOURCE_OUTPUT || !input.link || !input.link->output ||
              input.is_zone_io)
          {
            continue;
          }
          const GPUOutput *out = input.link->output;
          const GPUNode *prod = out->node;
          if (scope_nodes.contains(prod)) {
            worklist.append(prod);
          }
          else if (ELEM(out->type,
                        GPU_FLOAT,
                        GPU_VEC2,
                        GPU_VEC3,
                        GPU_VEC4,
                        GPU_INT,
                        GPU_BOOL,
                        GPU_MAT3,
                        GPU_MAT4) &&
                   out->link != nullptr && out->link->link_type == GPU_NODE_LINK_OUTPUT &&
                   captured_set.add(out))
          {
            int g_idx = -1;
            if (const int *existing = group_index_map.lookup_ptr(prod)) {
              g_idx = *existing;
            }
            else {
              g_idx = int(groups.size());
              group_index_map.add_new(prod, g_idx);
              CaptureGroup group;
              group.producer = prod;
              group.order = g_idx;
              groups.append(std::move(group));
            }
            groups[g_idx].outputs.append(out);
            groups[g_idx].scalar_cost += scalar_cost_of(out->type);
          }
        }
      }

      /* Compute upstream subgraph size per candidate producer to prioritize heavy chains. */
      for (CaptureGroup &group : groups) {
        Set<const GPUNode *> up_visited;
        Vector<const GPUNode *> up_stack;
        up_stack.append(group.producer);
        while (!up_stack.is_empty()) {
          const GPUNode *u = up_stack.pop_last();
          if (!up_visited.add(u)) {
            continue;
          }
          for (const GPUInput &input : u->inputs) {
            if (input.link && input.link->output && input.link->output->node) {
              up_stack.append(input.link->output->node);
            }
          }
        }
        group.subgraph_weight = int(up_visited.size());
      }

      /* Atomically select producer groups within parameter and scalar budgets (no cliff). */
      std::stable_sort(groups.begin(), groups.end(), [](const CaptureGroup &a, const CaptureGroup &b) {
        if (a.subgraph_weight != b.subgraph_weight) {
          return a.subgraph_weight > b.subgraph_weight;
        }
        return a.order < b.order;
      });
      constexpr int MAX_CAPTURE_PARAMS = 64;
      constexpr int MAX_CAPTURE_SCALARS = 192;
      int used_params = 0;
      int used_scalars = 0;
      Vector<bool> selected(groups.size(), false);
      bool any_skipped = false;
      for (const int64_t i : groups.index_range()) {
        const CaptureGroup &group = groups[i];
        const int group_params = int(group.outputs.size());
        if (used_params + group_params > MAX_CAPTURE_PARAMS ||
            used_scalars + group.scalar_cost > MAX_CAPTURE_SCALARS)
        {
          any_skipped = true;
          continue;
        }
        selected[i] = true;
        used_params += group_params;
        used_scalars += group.scalar_cost;
      }
      if (any_skipped) {
        /* Avoid hoisting any producer that is still transitively required by an uncaptured
         * skipped group, otherwise it would be evaluated both in the caller and inside the
         * sub-function. */
        Set<const GPUNode *> skipped_upstream;
        Vector<const GPUNode *> skip_stack;
        for (const int64_t i : groups.index_range()) {
          if (!selected[i]) {
            skip_stack.append(groups[i].producer);
          }
        }
        while (!skip_stack.is_empty()) {
          const GPUNode *u = skip_stack.pop_last();
          if (!skipped_upstream.add(u)) {
            continue;
          }
          for (const GPUInput &input : u->inputs) {
            if (input.link && input.link->output && input.link->output->node) {
              skip_stack.append(input.link->output->node);
            }
          }
          if (u->is_zone_end) {
            for (const GPUNode &node2 : material->graph.nodes) {
              if (node2.zone_index == u->zone_index && !node2.is_zone_end) {
                skip_stack.append(&node2);
              }
            }
          }
        }
        for (const int64_t i : groups.index_range()) {
          if (selected[i] && skipped_upstream.contains(groups[i].producer)) {
            selected[i] = false;
          }
        }
      }
      Map<const GPUOutput *, int> captured_param_indices;
      for (const int64_t i : groups.index_range()) {
        if (!selected[i]) {
          continue;
        }
        for (const GPUOutput *out : groups[i].outputs) {
          captured_param_indices.add_new(out, int(captured_outputs.size()));
          captured_outputs.append(out);
          captured_links.append(out->link);
          captured_types.append(out->type);
        }
      }

      if (!captured_outputs.is_empty()) {
        GPUNodeLink *cloned_root = gpu_node_graph_clone_scope_subgraph(
            &material->graph, scope_nodes, captured_param_indices, *link);
        if (cloned_root != nullptr) {
          func_outlink = cloned_root;
        }
        else {
          captured_outputs.clear();
          captured_links.clear();
          captured_types.clear();
        }
      }
    }
  }

  GPUNodeGraphFunctionLink *func_link = MEM_new_zeroed<GPUNodeGraphFunctionLink>(__func__);
  func_link->mode = GPU_NODE_GRAPH_FUNCTION_LEGACY;
  func_link->outlink = func_outlink;
  func_link->return_type = return_type;
  func_link->preserve_shading_state = true;
  if (!captured_types.is_empty()) {
    func_link->input_types = MEM_new_array_uninitialized<GPUType>(size_t(captured_types.size()),
                                                                  __func__);
    memcpy(func_link->input_types,
           captured_types.data(),
           size_t(captured_types.size()) * sizeof(GPUType));
    func_link->input_types_len = int(captured_types.size());
  }
  SNPRINTF(func_link->name, "ntree_fn%d", material->generated_function_len++);
  if (!dependency_name.is_empty()) {
    BLI_strncpy(func_link->dependency_name, dependency_name.c_str(), sizeof(func_link->dependency_name));
  }
  BLI_addtail(&material->graph.material_functions, func_link);

  r_captured_inputs = std::move(captured_links);
  r_captured_types = std::move(captured_types);
  return func_link->name;
}

char *GPU_material_split_sub_function_multi(GPUMaterial *material,
                                            const Span<GPUType> input_types,
                                            const Span<GPUMaterialFunctionOutput> outputs,
                                            const StringRefNull dependency_name)
{
  BLI_assert(material != nullptr);
  BLI_assert(!outputs.is_empty());
  BLI_assert(input_types.size() <= INT_MAX && outputs.size() <= INT_MAX);
  if (material == nullptr || outputs.is_empty() || input_types.size() > INT_MAX ||
      outputs.size() > INT_MAX)
  {
    return nullptr;
  }

  for (const GPUType type : input_types) {
    BLI_assert(GPU_material_set_function(type));
    if (!GPU_material_set_function(type)) {
      return nullptr;
    }
  }
  for (const GPUMaterialFunctionOutput &output : outputs) {
    BLI_assert(GPU_material_set_function(output.type));
    BLI_assert(output.link != nullptr && *output.link != nullptr);
    if (!GPU_material_set_function(output.type) || output.link == nullptr ||
        *output.link == nullptr)
    {
      return nullptr;
    }
  }

  /* Force every graph output to its declared function output type. Outputs that share the same
   * source link and type are serialized once so a shared value (e.g. one nested callback result
   * feeding several closure outputs) is not duplicated. */
  Map<std::pair<GPUNodeLink *, GPUType>, GPUNodeLink *> shared_serialized;
  Array<GPUNodeLink *> serialized_outlinks(outputs.size());
  for (const int64_t index : outputs.index_range()) {
    const GPUMaterialFunctionOutput &output = outputs[index];
    GPUNodeLink *source = *output.link;
    const std::pair<GPUNodeLink *, GPUType> key(source, output.type);
    if (GPUNodeLink *const *found = shared_serialized.lookup_ptr(key)) {
      serialized_outlinks[index] = *found;
      if (source->link_type != GPU_NODE_LINK_OUTPUT) {
        gpu_node_link_discard(source);
      }
      continue;
    }
    GPUNodeLink *serialized = nullptr;
    if (!GPU_link(material, GPU_material_set_function(output.type), source, &serialized)) {
      return nullptr;
    }
    shared_serialized.add_new(key, serialized);
    serialized_outlinks[index] = serialized;
  }

  GPUNodeGraphFunctionLink *func_link = MEM_new_zeroed<GPUNodeGraphFunctionLink>(__func__);
  func_link->mode = GPU_NODE_GRAPH_FUNCTION_MULTI_IO;
  func_link->input_types_len = int(input_types.size());
  if (!input_types.is_empty()) {
    func_link->input_types = MEM_new_array<GPUType>(input_types.size(), __func__);
    for (const int64_t index : input_types.index_range()) {
      func_link->input_types[index] = input_types[index];
    }
  }
  func_link->outputs_len = int(outputs.size());
  func_link->outputs = MEM_new_array<GPUNodeGraphFunctionOutput>(outputs.size(), __func__);
  for (const int64_t index : outputs.index_range()) {
    func_link->outputs[index].type = outputs[index].type;
    func_link->outputs[index].outlink = serialized_outlinks[index];
  }
  SNPRINTF(func_link->name, "ntree_fn%d", material->generated_function_len++);
  if (!dependency_name.is_empty()) {
    BLI_strncpy(
        func_link->dependency_name, dependency_name.c_str(), sizeof(func_link->dependency_name));
  }
  BLI_addtail(&material->graph.material_functions, func_link);

  return func_link->name;
}

}  // namespace blender
