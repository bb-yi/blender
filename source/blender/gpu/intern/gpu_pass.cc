/* SPDX-FileCopyrightText: 2025 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Convert material node-trees to GLSL.
 */

#include "MEM_guardedalloc.h"

#include "BLI_map.hh"
#include "BLI_span.hh"
#include "BLI_time.hh"
#include "BLI_vector.hh"

#include "DNA_material_types.h"

#include "GPU_capabilities.hh"
#include "GPU_compile_telemetry.hh"
#include "GPU_context.hh"
#include "GPU_pass.hh"
#include "GPU_material_profile.hh"
#include "GPU_vertex_format.hh"
#include "gpu_backend.hh"
#include "gpu_codegen.hh"
#include "gpu_shader_private.hh"

#include <mutex>
#include <string>

namespace blender {

using namespace blender::gpu::shader;

static bool gpu_pass_validate(GPUCodegenCreateInfo *create_info);

/* -------------------------------------------------------------------- */
/** \name GPUPass
 * \{ */

struct GPUPass {
  std::shared_ptr<gpu::ShaderCompileDiagnostics> diagnostics =
      std::make_shared<gpu::ShaderCompileDiagnostics>();
  static inline std::atomic<uint64_t> compilation_counts = 0;

  GPUCodegenCreateInfo *create_info = nullptr;
  AsyncCompilationHandle compilation_handle = 0;
  std::atomic<gpu::Shader *> shader = nullptr;
  std::atomic<GPUPassStatus> status = GPU_PASS_QUEUED;
  /* Orphaned GPUPasses gets freed by the garbage collector. */
  std::atomic<int> refcount = 1;
  double creation_timestamp = 0.0f;
  /* The last time the refcount was greater than 0. */
  double gc_timestamp = 0.0f;

  uint64_t compilation_timestamp = 0;
  double compilation_start_timestamp = 0.0;
  double compilation_time = 0.0;
  double worker_compile_time_ms = 0.0;

  uint64_t telemetry_pass_key = 0;
  uint32_t telemetry_session_uid = 0;
  std::string telemetry_raw_name;
  std::string telemetry_variant_label;

  /**
   * Hint that an optimized variant of this pass should be created.
   * Based on a complexity heuristic from pass code generation.
   */
  bool should_optimize = false;
  bool is_optimization_pass = false;
  /** Material flags inferred by the engine from this pass's generated source. */
  const eGPUMaterialFlag codegen_flags;

  /* Number of seconds after creation required before compiling an optimization pass. */
  static constexpr float optimization_delay = 10.0f;

  GPUPass(GPUCodegenCreateInfo *info,
          bool deferred_compilation,
          bool is_optimization_pass,
          bool should_optimize,
          eGPUMaterialFlag codegen_flags,
          uint64_t pass_key,
          uint32_t session_uid,
          std::string raw_name,
          std::string variant_label)
      : create_info(info),
        creation_timestamp(BLI_time_now_seconds()),
        telemetry_pass_key(pass_key),
        telemetry_session_uid(session_uid),
        telemetry_raw_name(std::move(raw_name)),
        telemetry_variant_label(std::move(variant_label)),
        should_optimize(should_optimize),
        is_optimization_pass(is_optimization_pass),
        codegen_flags(codegen_flags)
  {
    BLI_assert(!is_optimization_pass || !should_optimize);
    create_info->compilation_diagnostics = diagnostics;
    diagnostics->sources = create_info->expression_sources;
    if (is_optimization_pass && deferred_compilation) {
      // Defer until all non optimization passes are compiled.
      return;
    }

    GPUShaderCreateInfo *base_info = reinterpret_cast<GPUShaderCreateInfo *>(create_info);

    if (deferred_compilation) {
      start_compilation_timer();
      compilation_handle = GPU_shader_async_compilation(base_info, compilation_priority());
    }
    else {
      start_compilation_timer();
      shader = GPU_shader_create_from_info(base_info);
      finalize_compilation();
    }
  }

  ~GPUPass()
  {
    if (compilation_handle) {
      GPU_shader_async_compilation_cancel(compilation_handle);
    }
    else {
      BLI_assert(create_info == nullptr || (is_optimization_pass && status == GPU_PASS_QUEUED));
    }
    MEM_delete(create_info);
    GPU_SHADER_FREE_SAFE(shader);
  }

  CompilationPriority compilation_priority()
  {
    return is_optimization_pass ? CompilationPriority::Low : CompilationPriority::Medium;
  }

  void start_compilation_timer()
  {
    compilation_start_timestamp = BLI_time_now_seconds();
    compilation_time = 0.0;
  }

  void finalize_compilation()
  {
    BLI_assert_msg(create_info, "GPUPass::finalize_compilation() called more than once.");

    if (compilation_handle) {
      worker_compile_time_ms = GPU_shader_async_compilation_time_ms(compilation_handle);
      shader = GPU_shader_async_compilation_finalize(compilation_handle);
    }

    if (compilation_start_timestamp != 0.0) {
      compilation_time = BLI_time_now_seconds() - compilation_start_timestamp;
    }
    if (worker_compile_time_ms <= 0.0 && compilation_time > 0.0) {
      worker_compile_time_ms = compilation_time * 1000.0;
    }
    compilation_timestamp = ++compilation_counts;

    if (!shader && !gpu_pass_validate(create_info)) {
      fprintf(stderr, "gpu::Shader: error: too many samplers in shader.\n");
    }

    status = shader ? GPU_PASS_SUCCESS : GPU_PASS_FAILED;

    if (!telemetry_raw_name.empty()) {
      std::string err_msg;
      if (status == GPU_PASS_FAILED) {
        std::lock_guard lock(diagnostics->mutex);
        err_msg = diagnostics->message;
      }
      gpu::compile_telemetry::record_material_compile_done(
          telemetry_session_uid,
          telemetry_raw_name.c_str(),
          telemetry_pass_key,
          telemetry_variant_label.c_str(),
          worker_compile_time_ms,
          compilation_time * 1000.0,
          status == GPU_PASS_SUCCESS,
          err_msg.c_str());
    }

    MEM_delete(create_info);
    create_info = nullptr;
  }

  void update(double timestamp)
  {
    update_compilation(timestamp);
    update_gc_timestamp(timestamp);
  }

  void update_compilation(double timestamp)
  {
    if (compilation_handle) {
      if (GPU_shader_async_compilation_is_ready(compilation_handle)) {
        finalize_compilation();
      }
    }
    else if (status == GPU_PASS_QUEUED && refcount > 0 &&
             ((creation_timestamp + optimization_delay) <= timestamp))
    {
      BLI_assert(is_optimization_pass);
      GPUShaderCreateInfo *base_info = reinterpret_cast<GPUShaderCreateInfo *>(create_info);
      start_compilation_timer();
      compilation_handle = GPU_shader_async_compilation(base_info, compilation_priority());
    }
  }

  void update_gc_timestamp(double timestamp)
  {
    if (refcount != 0 || gc_timestamp == 0.0f) {
      gc_timestamp = timestamp;
    }
  }

  bool should_gc(int gc_collect_rate, double timestamp)
  {
    BLI_assert(gc_timestamp != 0.0f);
    return !compilation_handle && status != GPU_PASS_FAILED &&
           (timestamp - gc_timestamp) >= gc_collect_rate;
  }
};

GPUPassStatus GPU_pass_status(GPUPass *pass)
{
  return pass->status;
}

std::string GPU_pass_error_message(GPUPass *pass)
{
  std::lock_guard lock(pass->diagnostics->mutex);
  return pass->diagnostics->message;
}

std::vector<gpu::ShaderDiagnostic> GPU_pass_expression_errors(GPUPass *pass)
{
  std::lock_guard lock(pass->diagnostics->mutex);
  return pass->diagnostics->errors;
}

bool GPU_pass_should_optimize(GPUPass *pass)
{
  /* Returns optimization heuristic prepared during
   * initial codegen.
   * NOTE: Only enabled on Metal, since it doesn't seem to yield any performance improvements for
   * other backends. */
  return pass && (GPU_backend_get_type() == GPU_BACKEND_METAL) && pass->should_optimize;
}

gpu::Shader *GPU_pass_shader_get(GPUPass *pass)
{
  return pass->shader;
}

void GPU_pass_acquire(GPUPass *pass)
{
  int previous_refcount = pass->refcount++;
  UNUSED_VARS_NDEBUG(previous_refcount);
  BLI_assert(previous_refcount > 0);
}

void GPU_pass_release(GPUPass *pass)
{
  int previous_refcount = pass->refcount--;
  UNUSED_VARS_NDEBUG(previous_refcount);
  BLI_assert(previous_refcount > 0);
}

uint64_t GPU_pass_global_compilation_count()
{
  return GPUPass::compilation_counts;
}

uint64_t GPU_pass_compilation_timestamp(GPUPass *pass)
{
  return pass->compilation_timestamp;
}

double GPU_pass_compilation_time(GPUPass *pass)
{
  return pass->compilation_time;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name GPUPass Cache
 *
 * Internal shader cache: This prevent the shader recompilation / stall when
 * using undo/redo AND also allows for GPUPass reuse if the Shader code is the
 * same for 2 different Materials. Unused GPUPasses are free by Garbage collection.
 * \{ */

class GPUPassCache {

  /** Number of seconds with 0 users required before garbage collecting a pass. */
  static constexpr float gc_collect_rate_ = 60.0f;
  static constexpr float optimization_gc_collect_rate_ = 1.0f;

  Map<GPUPassHash, std::unique_ptr<GPUPass>> passes_[GPU_MAT_ENGINE_MAX][2 /*is_optimization_pass*/];
  std::mutex mutex_;

 public:
  ~GPUPassCache()
  {
    /* Pause to prevent new compilations to start while we are cancelling them. */
    GPU_shader_compiler_pause();
    for (int i : IndexRange(GPU_MAT_ENGINE_MAX)) {
      passes_[i][0].clear();
      passes_[i][1].clear();
    }
    GPU_shader_compiler_resume();
  }

  void add(eGPUMaterialEngine engine,
           GPUCodegen &codegen,
           bool deferred_compilation,
           bool is_optimization_pass,
           eGPUMaterialFlag codegen_flags,
           uint32_t session_uid,
           const char *raw_name,
           const char *variant_label)
  {
    std::lock_guard lock(mutex_);

    const GPUPassHash hash = codegen.hash_get();
    const uint64_t pass_key = hash.hi ^ (uint64_t(hash.lo) << 32);
    passes_[engine][is_optimization_pass].add(
        codegen.hash_get(),
        std::make_unique<GPUPass>(codegen.create_info,
                                  deferred_compilation,
                                  is_optimization_pass,
                                  !is_optimization_pass && codegen.should_optimize_heuristic(),
                                  codegen_flags,
                                  pass_key,
                                  session_uid,
                                  raw_name ? raw_name : "",
                                  variant_label ? variant_label : ""));
  };

  GPUPass *get(eGPUMaterialEngine engine,
               const GPUPassHash hash,
               bool allow_deferred,
               bool is_optimization_pass)
  {
    std::lock_guard lock(mutex_);
    std::unique_ptr<GPUPass> *pass = passes_[engine][is_optimization_pass].lookup_ptr(hash);
    if (!allow_deferred && pass && pass->get()->status == GPU_PASS_QUEUED) {
      pass->get()->finalize_compilation();
    }
    return pass ? pass->get() : nullptr;
  }

  void update()
  {
    std::lock_guard lock(mutex_);

    double timestamp = BLI_time_now_seconds();

    /* Base Passes. */
    for (auto &engine_passes : passes_) {
      for (std::unique_ptr<GPUPass> &pass : engine_passes[false].values()) {
        pass->update(timestamp);
      }

      engine_passes[false].remove_if(
          [&](auto item) { return item.value->should_gc(gc_collect_rate_, timestamp); });
    }

    /* Optimization Passes */
    for (auto &engine_passes : passes_) {
      for (std::unique_ptr<GPUPass> &pass : engine_passes[true].values()) {
        pass->update(timestamp);
      }

      engine_passes[true].remove_if([&](auto item) {
        return item.value->should_gc(optimization_gc_collect_rate_, timestamp);
      });
    }
  }

  std::mutex &get_mutex()
  {
    return mutex_;
  }
};

static GPUPassCache *g_cache = nullptr;

void GPU_pass_ensure_its_ready(GPUPass *pass)
{
  if (pass->status == GPU_PASS_QUEUED) {
    std::lock_guard lock(g_cache->get_mutex());
    if (pass->status == GPU_PASS_QUEUED) {
      pass->finalize_compilation();
    }
  }
}

void GPU_pass_cache_init()
{
  g_cache = MEM_new<GPUPassCache>(__func__);
}

void GPU_pass_cache_update()
{
  g_cache->update();
}

void GPU_pass_cache_wait_for_all()
{
  gpu::GPUBackend::get()->get_compiler()->wait_for_shaders();
  g_cache->update();
}

void GPU_pass_cache_free()
{
  MEM_SAFE_DELETE(g_cache);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Compilation
 * \{ */

static bool gpu_pass_validate(GPUCodegenCreateInfo *create_info)
{
  int samplers_len = 0;
  for (const ShaderCreateInfo::Resource &res : create_info->resources_get_all_()) {
    if (res.bind_type == ShaderCreateInfo::Resource::BindType::SAMPLER &&
        res.conditions.evaluate(create_info->compilation_constants_)) {
      samplers_len++;
    }
  }

  /* Validate against GPU limit. */
  return samplers_len <= GPU_max_textures();
}

GPUPass *GPU_generate_pass(GPUMaterial *material,
                           GPUNodeGraph *graph,
                           const char *debug_name,
                           eGPUMaterialEngine engine,
                           bool deferred_compilation,
                           GPUCodegenCallbackFn finalize_source_cb,
                           void *thunk,
                           bool optimize_graph)
{
  GPUMaterialProfileTimer profile_codegen(GPUMaterialProfileStage::Codegen);
  const double codegen_start = BLI_time_now_seconds();
  gpu_node_graph_prune_unused(graph, material);
  if (GPU_material_flag_get(material, GPU_MATFLAG_HARDWARE_RAYCAST) && !optimize_graph) {
    Vector<UString> names;
    for (const GPUNode &node : graph->nodes) {
      if (node.raycast_attribute_name) {
        names.append_non_duplicates(UString(node.raycast_attribute_name));
      }
    }
    GPU_material_raycast_attributes_set(material, names);
  }

  GPUCodegen codegen(material, graph, debug_name);
  codegen.generate_material_props();
  codegen.extract_uniform_list();

  if (optimize_graph) {
    /* The optimized version of the shader should not re-generate a UBO.
     * For the builtin uniforms (i.e. cryptomatte), the non-optimized-pass UBO will be reused.
     * Ensure that inputs are sorted the same way so that the UBO declaration still match.  */
    codegen.sort_uniform_inputs();
  }
  else {
    codegen.generate_uniform_buffer();
  }

  /* If Optimize flag is passed in, we are generating an optimized
   * variant of the GPUMaterial's GPUPass. */
  if (optimize_graph) {
    gpu_node_graph_optimize(graph);
  }

  /* Extract attributes before compiling so the generated VBOs are ready to accept the future
   * shader. */
  gpu_node_graph_finalize_uniform_attrs(graph);

  codegen.generate_graphs();
  codegen.create_info->expression_sources = GPU_material_expression_diagnostic_sources(material);

  GPUPass *pass = nullptr;

  /* Cache lookup: Reuse shaders already compiled. */
  profile_codegen.stop();
  {
    GPUMaterialProfileTimer profile(GPUMaterialProfileStage::CompileWait);
    pass = g_cache->get(engine, codegen.hash_get(), deferred_compilation, optimize_graph);
  }

  if (pass) {
    GPU_material_profile_count(GPUMaterialProfileCounter::PassHits);
    pass->refcount++;
    /* A cache hit skips the engine's finalizer. Keep CPU-side material decisions in
     * agreement with the shared shader, including the Forward shadow receiver path. */
    if (pass->codegen_flags != 0) {
      GPU_material_flag_set(material, pass->codegen_flags & ~GPU_material_flag(material));
    }
    const double codegen_ms = (BLI_time_now_seconds() - codegen_start) * 1000.0;
    const Material *src_ma = GPU_material_get_material(material);
    const char *raw_name = (src_ma != nullptr) ? src_ma->id.name : debug_name;
    const uint32_t session_uid = (src_ma != nullptr) ? src_ma->id.session_uid : 0;
    const GPUPassHash pass_hash = codegen.hash_get();
    const uint64_t pass_key = pass_hash.hi ^ (uint64_t(pass_hash.lo) << 32);
    if (raw_name != nullptr && raw_name[0] != '\0') {
      const char *variant_label = optimize_graph ? "Optimized" : "Surface";
      gpu::compile_telemetry::record_material_codegen(
          session_uid, raw_name, pass_key, variant_label, codegen_ms, pass->status == GPU_PASS_QUEUED, true);
    }
    return pass;
  }

  /* The shader is not compiled, continue generating the shader strings. */
  GPU_material_profile_count(GPUMaterialProfileCounter::PassMisses);
  GPUMaterialProfileTimer profile_source(GPUMaterialProfileStage::Codegen);
  codegen.generate_attribs();
  codegen.generate_resources();

  /* Make engine add its own code and implement the generated functions. */
  const eGPUMaterialFlag input_flags = GPU_material_flag(material);
  finalize_source_cb(thunk, material, &codegen.output);
  const eGPUMaterialFlag codegen_flags = GPU_material_flag(material) & ~input_flags;

  codegen.create_info->finalize();
  profile_source.stop();
  const double codegen_ms = (BLI_time_now_seconds() - codegen_start) * 1000.0;
  const Material *src_ma = GPU_material_get_material(material);
  const char *raw_name = (src_ma != nullptr) ? src_ma->id.name : debug_name;
  const uint32_t session_uid = (src_ma != nullptr) ? src_ma->id.session_uid : 0;
  const char *variant_label = optimize_graph ? "Optimized" : "Surface";
  if (raw_name != nullptr && raw_name[0] != '\0') {
    const GPUPassHash pass_hash = codegen.hash_get();
    const uint64_t pass_key = pass_hash.hi ^ (uint64_t(pass_hash.lo) << 32);
    gpu::compile_telemetry::record_material_codegen(
        session_uid, raw_name, pass_key, variant_label, codegen_ms, deferred_compilation, false);
  }
  GPUMaterialProfileTimer profile_compile(GPUMaterialProfileStage::CompileWait);
  g_cache->add(engine,
               codegen,
               deferred_compilation,
               optimize_graph,
               codegen_flags,
               session_uid,
               raw_name,
               variant_label);
  codegen.create_info = nullptr;

  return g_cache->get(engine, codegen.hash_get(), deferred_compilation, optimize_graph);
}

/** \} */

}  // namespace blender
