/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "BKE_appdir.hh"

#include "BLI_fileops.hh"
#include "BLI_mutex.hh"
#include "BLI_path_utils.hh"
#include "BLI_simd.hh"
#include "GPU_capabilities.hh"
#ifdef _WIN32
#  include "BLI_winstuff.hh"
#endif

#include "BLI_system.hh"
#include BLI_SYSTEM_PID_H

#include "vk_backend.hh"
#include "vk_device.hh"
#include "vk_shader.hh"
#include "vk_shader_compiler.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "CLG_log.h"

#include "spirv/unified1/spirv.h"

#ifdef WITH_GPU_BACKEND_TESTS
#  if 0
#    include "spirv-tools/libspirv.h"
#  endif
#endif

namespace blender::gpu {

namespace {

class ShadercCompilerPool {
  std::mutex mutex_;
  Vector<std::unique_ptr<shaderc::Compiler>> pool_;
  std::unique_ptr<shaderc::CompileOptions> cached_options_[2][2][2];

  static std::unique_ptr<shaderc::CompileOptions> build_baseline_options(
      const bool spirv_1_4, const bool do_optimize, const bool debug_info)
  {
    auto options = std::make_unique<shaderc::CompileOptions>();
    if (spirv_1_4) {
      options->SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
      options->SetTargetSpirv(shaderc_spirv_version_1_4);
    }
    else {
      options->SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
    }
    options->SetOptimizationLevel(do_optimize ? shaderc_optimization_level_performance :
                                                shaderc_optimization_level_zero);
    /* Increase the max id bound to avoid glslang/spirv-opt out-of-bounds failures (#144614). */
    options->SetMaxIdBound(0xffffff);
    /* Should always be called after setting the optimization level. Setting optimization level
     * resets all previous passes. */
    if (debug_info) {
      options->SetGenerateDebugInfo();
    }
    return options;
  }

 public:
  std::unique_ptr<shaderc::Compiler> acquire()
  {
    std::lock_guard lock(mutex_);
    if (!pool_.is_empty()) {
      return pool_.pop_last();
    }
    return std::make_unique<shaderc::Compiler>();
  }

  void release(std::unique_ptr<shaderc::Compiler> compiler)
  {
    if (!compiler) {
      return;
    }
    std::lock_guard lock(mutex_);
    if (pool_.size() < 64) {
      pool_.append(std::move(compiler));
    }
  }

  shaderc::CompileOptions clone_options(const bool spirv_1_4,
                                        const bool do_optimize,
                                        const bool debug_info)
  {
    std::lock_guard lock(mutex_);
    std::unique_ptr<shaderc::CompileOptions> &slot =
        cached_options_[int(spirv_1_4)][int(do_optimize)][int(debug_info)];
    if (!slot) {
      slot = build_baseline_options(spirv_1_4, do_optimize, debug_info);
    }
    return shaderc::CompileOptions(*slot);
  }

  void clear()
  {
    std::lock_guard lock(mutex_);
    pool_.clear();
    for (int a = 0; a < 2; a++) {
      for (int b = 0; b < 2; b++) {
        for (int c = 0; c < 2; c++) {
          cached_options_[a][b][c].reset();
        }
      }
    }
  }
};

ShadercCompilerPool &shaderc_compiler_pool()
{
  static ShadercCompilerPool pool;
  return pool;
}

class ScopedShadercCompiler {
  std::unique_ptr<shaderc::Compiler> compiler_;

 public:
  ScopedShadercCompiler() : compiler_(shaderc_compiler_pool().acquire()) {}
  ~ScopedShadercCompiler()
  {
    shaderc_compiler_pool().release(std::move(compiler_));
  }
  shaderc::Compiler &get()
  {
    return *compiler_;
  }
};

}  // namespace

static std::optional<std::string> cache_dir_get();
static void cache_dir_clear_old_impl(const std::string &dir, const std::atomic<bool> *cancel);

VKShaderCompiler::VKShaderCompiler()
    : ShaderCompiler(GPU_max_parallel_compilations(), GPUWorker::ContextType::Main, true)
{
  /* Run cache expiry and size-cap trimming off the main/compiler threads on startup so the
   * SPIR-V cache stays bounded even if Blender exits abnormally or runs short sessions. */
  if (const std::optional<std::string> dir = cache_dir_get(); dir && !dir->empty()) {
    std::string cache_dir = *dir;
    cache_cleanup_thread_ = std::thread([this, cache_dir = std::move(cache_dir)]() {
      cache_dir_clear_old_impl(cache_dir, &cache_cleanup_cancel_);
    });
  }
}

VKShaderCompiler::~VKShaderCompiler()
{
  cache_cleanup_cancel_.store(true, std::memory_order_relaxed);
  if (cache_cleanup_thread_.joinable()) {
    cache_cleanup_thread_.join();
  }
  /* Join all compilation workers before draining the pooled shaderc::Compiler instances. */
  destruct_compilation_worker();
  shaderc_compiler_pool().clear();
}

void VKShaderCompiler::specialize_shader(const ShaderSpecialization &specialization)
{
  BLI_assert(specialization.graphics_pipeline);
  shader::PipelineState pipeline = *specialization.graphics_pipeline;
  pipeline.specialization_constants_ = specialization.constants.values;
  auto &vk_shader = *static_cast<VKShader *>(specialization.shader);
  vk_shader.ensure_graphics_pipelines(Span<shader::PipelineState>(&pipeline, 1), false);
}

static CLG_LogRef LOG = {"gpu.vulkan"};

static std::optional<std::string> cache_dir_get()
{
  static std::optional<std::string> result = []() -> std::optional<std::string> {
    static char tmp_dir_buffer[FILE_MAX];
    /* Shader builder doesn't return the correct appdir. */
    BKE_appdir_folder_caches(tmp_dir_buffer, sizeof(tmp_dir_buffer));

    std::string cache_dir = std::string(tmp_dir_buffer) + "vk-spirv-cache" + SEP_STR;
    BLI_dir_create_recursive(cache_dir.c_str());
    return cache_dir;
  }();

  return result;
}

/* -------------------------------------------------------------------- */
/** \name SPIR-V disk cache
 * \{ */

struct SPIRVSidecar {
  /** Size of the SPIRV binary. */
  uint64_t spirv_size;
  /** SPIR-V version. */
  uint32_t spirv_version;
};

static constexpr int64_t SPIRV_HEADER_WORD_COUNT = 5;
static constexpr uint32_t SPIRV_MAX_ID_BOUND = 0x3fffff;

static uint32_t spirv_target_version_get()
{
  const VKDevice &device = VKBackend::get().device;
  return device.extensions_get().spirv_1_4 ? shaderc_spirv_version_1_4 : shaderc_spirv_version_1_3;
}

static bool read_spirv_from_disk(VKShaderModule &shader_module)
{
  BLI_assert(!shader_module.sources_hash.empty());
  std::string spirv_path = (*cache_dir_get()) + SEP_STR + shader_module.sources_hash + ".spv";
  std::string sidecar_path = (*cache_dir_get()) + SEP_STR + shader_module.sources_hash +
                             ".sidecar.bin";

  /* Read sidecar. */
  fstream sidecar_file(sidecar_path, std::ios::binary | std::ios::in | std::ios::ate);
  SPIRVSidecar sidecar = {};
  if (sidecar_file.tellg() != sizeof(sidecar) ||
      !sidecar_file.seekg(0).read(reinterpret_cast<char *>(&sidecar), sizeof(sidecar)))
  {
    return false;
  }
  sidecar_file.close();

  if (sidecar.spirv_version != spirv_target_version_get()) {
    CLOG_TRACE(
        &LOG,
        "Recompiling SPIR-V cache entry for %s. Cached SPIR-V version %08x, but %08x requested.",
        spirv_path.c_str(),
        sidecar.spirv_version,
        spirv_target_version_get());
    return false;
  }

  /* Read the SPIR-V binary and reject incomplete or invalid cache entries. */
  fstream spirv_file(spirv_path, std::ios::binary | std::ios::in | std::ios::ate);
  constexpr std::streamsize word_size = sizeof(uint32_t);
  const std::streamsize size = spirv_file.tellg();
  if (size <= SPIRV_HEADER_WORD_COUNT * word_size || size % word_size != 0 ||
      uint64_t(size) != sidecar.spirv_size)
  {
    return false;
  }
  Vector<uint32_t> binary(size / word_size);
  if (!spirv_file.seekg(0).read(reinterpret_cast<char *>(binary.data()), size) ||
      binary[0] != SpvMagicNumber || binary[1] != sidecar.spirv_version || binary[3] == 0 ||
      binary[3] > SPIRV_MAX_ID_BOUND || binary[4] != 0)
  {
    CLOG_DEBUG(&LOG, "Ignoring invalid SPIR-V cache entry %s", spirv_path.c_str());
    return false;
  }
  spirv_file.close();

  const auto now = std::filesystem::file_time_type::clock::now();
  std::error_code error;
  const std::u8string spirv_u8(spirv_path.begin(), spirv_path.end());
  const auto existing_mtime = std::filesystem::last_write_time(spirv_u8, error);
  if (error || (now - existing_mtime) > std::chrono::hours(24)) {
    error.clear();
    std::filesystem::last_write_time(spirv_u8, now, error);
    std::filesystem::last_write_time(
        std::u8string(sidecar_path.begin(), sidecar_path.end()), now, error);
  }

  shader_module.spirv_binary = std::move(binary);
  CLOG_TRACE(&LOG, "reading SpirV from disk %s", spirv_path.c_str());
  return true;
}

bool VKShaderCompiler::write_cache_file(const std::string &path,
                                        const char *data,
                                        std::streamsize size)
{
  static std::atomic<uint64_t> next_write_id = 0;
  const std::string tmp_path = path + ".tmp-" + std::to_string(getpid()) + "-" +
                               std::to_string(
                                   next_write_id.fetch_add(1, std::memory_order_relaxed));
  fstream file(tmp_path, std::ios::binary | std::ios::out);
  if (!file.is_open()) {
    return false;
  }
  file.write(data, size);
  file.close();
  if (file && BLI_rename_overwrite(tmp_path.c_str(), path.c_str()) == 0) {
    return true;
  }
  BLI_delete(tmp_path.c_str(), false, false);
  return false;
}

static void write_spirv_to_disk(VKShaderModule &shader_module)
{
  if (G.debug & G_DEBUG_GPU_SHADER_DEBUG_INFO) {
    /* Debug information is not part of the cached SPIR-V, so don't use the cache in this case. */
    return;
  }
  if (!cache_dir_get().has_value()) {
    return;
  }

  /* Write the SPIR-V binary. Note that spirv_binary is used instead of compilation_result so
   * that any post-processing (e.g. the injected OpString shader name) is stored in the cache and
   * does not have to be redone every time the cache entry is read back. */
  std::string spirv_path = (*cache_dir_get()) + SEP_STR + shader_module.sources_hash + ".spv";
  const uint64_t size = shader_module.spirv_binary.size() * sizeof(uint32_t);
  if (!VKShaderCompiler::write_cache_file(
          spirv_path, reinterpret_cast<const char *>(shader_module.spirv_binary.data()), size))
  {
    CLOG_DEBUG(&LOG, "Could not write SPIR-V cache entry %s", spirv_path.c_str());
    return;
  }

  /* Write the sidecar */
  const SPIRVSidecar sidecar = {size, spirv_target_version_get()};
  std::string sidecar_path = (*cache_dir_get()) + SEP_STR + shader_module.sources_hash +
                             ".sidecar.bin";
  if (!VKShaderCompiler::write_cache_file(
          sidecar_path, reinterpret_cast<const char *>(&sidecar), sizeof(sidecar)))
  {
    CLOG_DEBUG(&LOG, "Could not write SPIR-V cache metadata %s", sidecar_path.c_str());
    return;
  }
  CLOG_TRACE(&LOG, "write SpirV to disk %s", spirv_path.c_str());
}

static std::atomic<bool> g_cache_cleanup_active = false;
static std::atomic<int64_t> g_cache_last_cleanup_sec = -1;

static void cache_dir_clear_old_impl(const std::string &dir, const std::atomic<bool> *cancel)
{
  if (dir.empty()) {
    return;
  }
  if (g_cache_cleanup_active.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  struct ActiveGuard {
    ~ActiveGuard()
    {
      g_cache_cleanup_active.store(false, std::memory_order_release);
    }
  } active_guard;

  /* A shader cache can contain hundreds of thousands of files. Expiry needs neither a
   * sorted file browser list nor a separate stat per path on platforms that return the
   * modification time with the directory entry. Other Blender instances may evict files. */
  namespace fs = std::filesystem;
  constexpr uint64_t kMaxCacheBytes = 1024ULL * 1024ULL * 1024ULL;   /* 1 GiB cap */
  constexpr uint64_t kTargetCacheBytes = 768ULL * 1024ULL * 1024ULL; /* trim to 768 MiB */
  const auto now = fs::file_time_type::clock::now();
  const auto cutoff = now - std::chrono::days(30);
  const auto tmp_cutoff = now - std::chrono::hours(1);
  const auto protect_recent = now - std::chrono::minutes(10);
  const fs::path path = std::u8string(dir.begin(), dir.end());

  struct CacheEntry {
    std::u8string filename;
    fs::file_time_type modified;
    uint64_t size;
  };
  Vector<CacheEntry> evictable_entries;
  uint64_t total_bytes = 0;

  std::error_code error;
  for (fs::directory_iterator it(path, error), end; !error && it != end; it.increment(error)) {
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      return;
    }
    std::error_code entry_error;
    if (!fs::is_regular_file(it->symlink_status(entry_error)) || entry_error) {
      continue;
    }
    const auto modified = it->last_write_time(entry_error);
    if (entry_error) {
      continue;
    }
    const fs::path entry_path = it->path();
    std::u8string filename_u8 = entry_path.filename().u8string();
    const StringRef filename(reinterpret_cast<const char *>(filename_u8.data()),
                             int64_t(filename_u8.size()));
    const bool is_tmp = filename.find(".tmp-") != StringRef::not_found;
    if (modified < cutoff || (is_tmp && modified < tmp_cutoff)) {
      fs::remove(entry_path, entry_error);
      continue;
    }
    const uint64_t file_size = it->file_size(entry_error);
    if (entry_error) {
      continue;
    }
    total_bytes += file_size;
    if (modified < protect_recent) {
      evictable_entries.append({std::move(filename_u8), modified, file_size});
    }
  }
  if (error) {
    CLOG_DEBUG(&LOG, "Cannot enumerate SPIR-V cache: %s", error.message().c_str());
    return;
  }

  if (total_bytes > kMaxCacheBytes && !evictable_entries.is_empty()) {
    std::sort(evictable_entries.begin(),
              evictable_entries.end(),
              [](const CacheEntry &a, const CacheEntry &b) { return a.modified < b.modified; });
    for (const CacheEntry &entry : evictable_entries) {
      if (total_bytes <= kTargetCacheBytes ||
          (cancel && cancel->load(std::memory_order_relaxed)))
      {
        break;
      }
      std::error_code rm_error;
      if (fs::remove(path / fs::path(entry.filename), rm_error) && !rm_error) {
        total_bytes = (total_bytes > entry.size) ? (total_bytes - entry.size) : 0;
      }
    }
  }

  if (!cancel || !cancel->load(std::memory_order_relaxed)) {
    const int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
    g_cache_last_cleanup_sec.store(now_sec, std::memory_order_relaxed);
  }
}

void VKShaderCompiler::cache_dir_clear_old()
{
  const int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
  const int64_t last_sec = g_cache_last_cleanup_sec.load(std::memory_order_relaxed);
  if (last_sec >= 0 && (now_sec - last_sec) < 600) {
    return;
  }
  const std::optional<std::string> dir = cache_dir_get();
  if (!dir || dir->empty()) {
    return;
  }
  cache_dir_clear_old_impl(*dir, nullptr);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Compilation
 * \{ */

static StringRef to_stage_name(shaderc_shader_kind stage)
{
  switch (stage) {
    case shaderc_vertex_shader:
      return "vertex";
    case shaderc_geometry_shader:
      return "geometry";
    case shaderc_fragment_shader:
      return "fragment";
    case shaderc_compute_shader:
      return "compute";

    default:
      BLI_assert_msg(false, "Do not know how to convert shaderc_shader_kind to stage name.");
      break;
  }
  return "unknown stage";
}

/**
 * Injects an "OpString" holding the shader name into the SPIR-V binary, and references it via an
 * "OpSource" instruction. This is not necessary when G_DEBUG_GPU_SHADER_DEBUG_INFO is used, as
 * then shaderc/glslang will generate this OpString together with an OpSource instruction that
 * contains the full GLSL source code.
 *
 * This way, the human-readable shader name can be found/referenced when inspecting the binary or
 * debugging even when not using the flag G_DEBUG_GPU_SHADER_DEBUG_INFO.
 */
static void spirv_inject_op_string(const Span<uint32_t> &spirv_in,
                                   Vector<uint32_t> &spirv_out,
                                   StringRef name,
                                   uint32_t glsl_version)
{
  struct SpirvHeader {
    uint32_t magic_number;
    uint32_t version;
    uint32_t generator;
    uint32_t bound; /* Indicates the next available result ID. */
    uint32_t schema;
  };
  static_assert(sizeof(SpirvHeader) == SPIRV_HEADER_WORD_COUNT * sizeof(uint32_t));
  const SpirvHeader *header_in = reinterpret_cast<const SpirvHeader *>(spirv_in.data());
  if (spirv_in.size() < SPIRV_HEADER_WORD_COUNT || header_in->magic_number != SpvMagicNumber) {
    spirv_out.extend(spirv_in); /* pass through unmodified */
    BLI_assert_msg(false, "Invalid SPIR-V header");
    return;
  }

  /* Insertion point = start of the debug section: After all OpCapability / OpExtension /
   * OpExtInstImport / OpMemoryModel / OpEntryPoint / OpExecutionMode instructions. */
  int64_t pos_inject = SPIRV_HEADER_WORD_COUNT;
  while (pos_inject < spirv_in.size()) {
    const uint32_t opcode = spirv_in[pos_inject] & SpvOpCodeMask;
    const uint32_t length = spirv_in[pos_inject] >> SpvWordCountShift;
    if (length == 0) {
      /* Invalid SPIR-V binary. */
      spirv_out.extend(spirv_in); /* pass through unmodified */
      BLI_assert_msg(false, "Invalid SPIR-V code word length");
      return;
    }
    const bool pre_debug = ELEM(opcode,
                                SpvOpCapability,
                                SpvOpExtension,
                                SpvOpExtInstImport,
                                SpvOpMemoryModel,
                                SpvOpEntryPoint,
                                SpvOpExecutionMode,
                                SpvOpExecutionModeId);
    if (!pre_debug) {
      break;
    }
    pos_inject += length;
  }

  /* Literal string: UTF-8, null-terminated, packed 4 bytes/word, zero-padded. */
  const size_t byte_len = name.size() + 1; /* +1 for null terminator. */
  const uint32_t num_string_words = divide_ceil_u(byte_len, 4);

  /* Compute the number of words to inject; OpString (2 + string) + OpSource (4). */
  const uint32_t num_words_inject = 2u + num_string_words + 4u;

  /* Compute the size of the SPIR-V output binary and add the part until the injection point. */
  spirv_out.reserve(spirv_in.size() + num_words_inject);
  spirv_out.extend(spirv_in.take_front(pos_inject));

  /* Inject OpString holding the shader name. */
  const uint32_t op_string_word_count = 2u + num_string_words;
  spirv_out.append((op_string_word_count << SpvWordCountShift) | SpvOpString);
  spirv_out.append(header_in->bound);
  const int64_t string_offset = spirv_out.size();
  spirv_out.resize(spirv_out.size() + num_string_words, 0u);
  memcpy(spirv_out.data() + string_offset, name.data(), name.size());

  /* Inject OpSource referencing the OpString above as the source file so tools can associate the
   * shader name with this module. */
  constexpr uint32_t op_source_word_count = 4u;
  spirv_out.append((op_source_word_count << SpvWordCountShift) | SpvOpSource);
  spirv_out.append(SpvSourceLanguageGLSL);
  spirv_out.append(glsl_version);
  spirv_out.append(header_in->bound);

  /* Add the part from the source binary after the injection position to the output. */
  spirv_out.extend(spirv_in.drop_front(pos_inject));

  /* Raise the result ID bound in the output binary by one due to adding OpString. */
  SpirvHeader *header_out = reinterpret_cast<SpirvHeader *>(spirv_out.data());
  header_out->bound = header_in->bound + 1u;
}

#ifdef WITH_GPU_BACKEND_TESTS
/* Validate the SPIR-V binary using SPIRV-Tools. Only compiled into test builds since validation
 * is expensive. Used to catch breakage of spirv_inject_op_string with future SPIR-V versions.
 * \todo Enable the code below once SPIRV-Tools static library is included in the dependencies. */
#  if 0
static bool spirv_validate(const Span<uint32_t> &spirv, StringRef name)
{
  spv_context context = spvContextCreate(SPV_ENV_VULKAN_1_2);
  spv_diagnostic diagnostic = nullptr;
  const spv_result_t result = spvValidateBinary(context, spirv.data(), spirv.size(), &diagnostic);
  const bool valid = result == SPV_SUCCESS;
  if (!valid) {
    CLOG_ERROR(&LOG,
               "SPIR-V validation failed for %s: %s",
               std::string(name).c_str(),
               (diagnostic && diagnostic->error) ? diagnostic->error : "unknown error");
  }
  spvDiagnosticDestroy(diagnostic);
  spvContextDestroy(context);
  return valid;
}
#  endif
#endif

static std::string patch_line_directives(std::string source)
{
  /* Patch line directives so that we can make error reporting consistent. */
  size_t start_pos = 0;
  while ((start_pos = source.find("#line ", start_pos)) != std::string::npos) {
    source[start_pos] = '/';
    source[start_pos + 1] = '/';
  }
  return source;
}

namespace {

class LargeShaderOptimizeGate {
  std::mutex mutex_;
  std::condition_variable cv_;
  int active_weight_ = 0;

  static int budget_get()
  {
    /* Allow 128-384 KB material shaders (weight=2) to scale up to clamp(threads, 4, 24)
     * workers, and huge >384 KB shaders (weight=3) up to 16 concurrent workers on 24+ thread
     * CPUs while still bounding spirv-opt memory pressure. */
    return std::clamp(BLI_system_thread_count(), 4, 24) * 2;
  }

 public:
  void acquire(const int weight)
  {
    if (weight <= 0) {
      return;
    }
    const int budget = budget_get();
    const int clamped_weight = std::min(weight, budget);
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [&]() { return active_weight_ + clamped_weight <= budget; });
    active_weight_ += clamped_weight;
  }

  void release(const int weight)
  {
    if (weight <= 0) {
      return;
    }
    const int budget = budget_get();
    const int clamped_weight = std::min(weight, budget);
    {
      std::lock_guard lock(mutex_);
      BLI_assert(active_weight_ >= clamped_weight);
      active_weight_ -= clamped_weight;
    }
    cv_.notify_all();
  }
};

LargeShaderOptimizeGate &large_shader_optimize_gate()
{
  static LargeShaderOptimizeGate gate;
  return gate;
}

class ScopedLargeOptimizeGuard {
  int weight_ = 0;

 public:
  explicit ScopedLargeOptimizeGuard(const int weight) : weight_(weight)
  {
    if (weight_ > 0) {
      large_shader_optimize_gate().acquire(weight_);
    }
  }
  ~ScopedLargeOptimizeGuard()
  {
    if (weight_ > 0) {
      large_shader_optimize_gate().release(weight_);
    }
  }
};

}  // namespace

bool VKShaderCompiler::compile_module(VKShader &shader,
                                      shaderc_shader_kind stage,
                                      VKShaderModule &shader_module)
{
  std::string full_name = shader.name_get() + "_" + to_stage_name(stage);

  shader_module.original_sources = std::move(shader_module.combined_sources);

  Shader::dump_source_to_disk(
      shader.name_get(), full_name, ".glsl", shader_module.original_sources);

  if (!shader.skip_preprocessor) {
    shader_module.combined_sources = Shader::run_preprocessor(shader_module.original_sources,
                                                              G.debug & G_DEBUG_GPU_SHADER_NO_DCE);

    Shader::dump_source_to_disk(
        shader.name_get(), full_name + ".expanded", ".glsl", shader_module.combined_sources);
  }
  else {
    shader_module.combined_sources = shader_module.original_sources;
  }

  bool do_optimize = true;
  if (G.debug & G_DEBUG_GPU_RENDERDOC) {
    do_optimize = false;
  }
  /* WORKAROUND: Qualcomm driver can crash when handling optimized SPIR-V. */
  if (GPU_type_matches(GPU_DEVICE_QUALCOMM, GPU_OS_ANY, GPU_DRIVER_ANY)) {
    do_optimize = false;
  }
  /* The SPIR-V optimizer crashes when optimizing probe lighting with the shared shadow tracer.
   * The planar variant faults in shaderc; the sphere variant takes 16+ seconds to optimize
   * (id_bound ~900k). Keep them unoptimized and rely on async specialization so they never stall
   * the main thread. */
  if (stage == shaderc_fragment_shader &&
      ELEM(shader.name_get(), "eevee_deferred_sphere_eval", "eevee_deferred_planar_eval"))
  {
    do_optimize = false;
  }
  /* WORKAROUND: Performance-optimized SPIR-V for the ray-query G-Buffer unpack compute shader
   * miscompiles transparent-peel and foreground-alpha ray-query loops on NVIDIA Vulkan drivers,
   * causing raster-rejected pixels to fall through to sky. Keep it unoptimized (hashed under
   * `:unoptimized-v1` in vk-spirv-cache). */
  if (stage == shaderc_compute_shader && shader.name_get() == "eevee_pathtracing_gbuf_unpack") {
    do_optimize = false;
  }

  /* Keep performance optimization enabled up to 1 MiB for dynamic material shaders and static
   * compute shaders (e.g. eevee_volume_scatter_with_hwrt, which drops from 7.3s to 1.2s PSO).
   * Keep large static graphics shaders (eevee_deferred_light_*) on the 128 KB limit because
   * optimizing their 240+ KB loops regresses NVIDIA PSO compile time from ~30ms to 5-9s per
   * specialization. */
  const size_t max_optimize_source_size =
      (shader.is_static_shader_get() && stage != shaderc_compute_shader) ? 128000 : 1048576;
  if (shader_module.combined_sources.size() > max_optimize_source_size) {
    CLOG_INFO(&LOG,
              "Disabling shader optimization steps, source of %s source is %d bytes",
              full_name.c_str(),
              int32_t(shader_module.combined_sources.size()));
    do_optimize = false;
  }

  const bool debug_info = (G.debug & G_DEBUG_GPU_SHADER_DEBUG_INFO) != 0;
  /* Do not embed per-material shader names (OpString) into normal SPIR-V binaries or cache keys:
   * identical vertex/fragment stages across materials then deduplicate in both vk-spirv-cache and
   * driver VkPipelineCache. VkShaderModule debug object labels still carry `full_name`. Only
   * inject OpString when RenderDoc debugging is active without full shader debug info. */
  const bool inject_op_string = !debug_info && ((G.debug & G_DEBUG_GPU_RENDERDOC) != 0);
  const std::string optimized_hash_extra =
      inject_op_string ? (std::string("op_string:") + full_name) :
                         (std::string("spirv-v4:") + std::string(to_stage_name(stage)));
  const std::string unoptimized_hash_extra = optimized_hash_extra + ":unoptimized-v1";
  const std::string fallback_hash_extra = optimized_hash_extra + ":unoptimized-fallback-v1";
  const bool canonicalize_hash = !shader.skip_preprocessor && !debug_info && !inject_op_string &&
                                 (shader_module.combined_sources.find("__LINE__") ==
                                  std::string::npos);
  std::string fallback_sources_hash;
  std::unique_lock<Mutex> compile_lock;
  if (!debug_info && cache_dir_get()) {
    shader_module.build_sources_hash(do_optimize ? optimized_hash_extra : unoptimized_hash_extra,
                                     canonicalize_hash);
    if (read_spirv_from_disk(shader_module)) {
      return true;
    }

    /* Different material passes often share a stage. Serialize cold misses until both
     * cache files are published, then validate the result just like any other hit.
     * Striped locks bound storage. Collisions only delay work, never select a binary. */
    static std::array<Mutex, 4096> compile_locks;
    const size_t index = std::hash<std::string>{}(shader_module.sources_hash) % compile_locks.size();
    compile_lock = std::unique_lock(compile_locks[index]);
    if (read_spirv_from_disk(shader_module)) {
      return true;
    }
    if (do_optimize) {
      std::string optimized_sources_hash = std::move(shader_module.sources_hash);
      shader_module.build_sources_hash(fallback_hash_extra, canonicalize_hash);
      if (read_spirv_from_disk(shader_module)) {
        return true;
      }
      fallback_sources_hash = std::move(shader_module.sources_hash);
      shader_module.sources_hash = std::move(optimized_sources_hash);
    }
  }

  ScopedShadercCompiler scoped_compiler;
  shaderc::Compiler &compiler = scoped_compiler.get();
  const bool spirv_1_4 = VKBackend::get().device.extensions_get().spirv_1_4;
  shaderc::CompileOptions options = shaderc_compiler_pool().clone_options(
      spirv_1_4, do_optimize, debug_info);

  /* Removes line directive. */
  shader_module.combined_sources = patch_line_directives(
      std::move(shader_module.combined_sources));
  const std::string &sources = shader_module.combined_sources;

  /* The task scheduler enables flush-to-zero. Some platforms convert floating point literals using
   * floating point instructions, which would then turn denormal literals into zero. That happens
   * for example with the `1.17549435e-38` guard inside OCIO generated for the Filmic view
   * transform. */
  const int large_optimize_weight =
      !do_optimize ? 0 :
                     (shader_module.combined_sources.size() > 384000 ? 3 :
                      shader_module.combined_sources.size() > 128000 ? 2 :
                                                                       0);
  const auto compile_glsl = [&](const shaderc::CompileOptions &compile_options,
                                const int optimize_weight) {
    ScopedLargeOptimizeGuard large_guard(optimize_weight);
    ScopedNoFlushToZero scoped_no_flush_to_zero;
    return compiler.CompileGlslToSpv(sources, stage, full_name.c_str(), compile_options);
  };
  const auto exceeds_id_limit = [](const shaderc::SpvCompilationResult &result) {
    return result.GetCompilationStatus() == shaderc_compilation_status_success &&
           (result.end() - result.begin()) > 3 && result.begin()[3] > SPIRV_MAX_ID_BOUND;
  };
  const auto is_optimizer_failure = [](const shaderc::SpvCompilationResult &result) {
    const shaderc_compilation_status status = result.GetCompilationStatus();
    if (status == shaderc_compilation_status_transformation_error) {
      return true;
    }
    if (status != shaderc_compilation_status_compilation_error) {
      return false;
    }
    /* libshaderc_util/src/compiler.cc reports SpirvToolsOptimize() failures (including
     * pre-optimization spirv-val failures) with compilation_error status and this prefix.
     * Only retry at O0 for genuine optimizer / ID-limit / post-pass failures so invalid
     * unoptimized SPIR-V from glslang is never silently cached or handed to the driver. */
    constexpr StringRef opt_prefix = "compilation succeeded but failed to optimize:";
    const std::string error_msg = result.GetErrorMessage();
    const size_t prefix_pos = error_msg.find(opt_prefix.data(), 0, opt_prefix.size());
    if (prefix_pos == std::string::npos) {
      return false;
    }
    const StringRef detail(error_msg.c_str() + prefix_pos + opt_prefix.size());
    return detail.find("exceeds the universal ID limit") != StringRef::not_found ||
           detail.find("max_id_bound") != StringRef::not_found ||
           detail.find("id bound") != StringRef::not_found ||
           detail.find("ID bound") != StringRef::not_found ||
           detail.find("ID limit") != StringRef::not_found ||
           detail.find("CompactIds") != StringRef::not_found ||
           detail.find("Validation failed after pass ") != StringRef::not_found;
  };
  bool used_unoptimized_fallback = false;
  const auto compile_start = std::chrono::steady_clock::now();
  shader_module.compilation_result = compile_glsl(options, large_optimize_weight);
  if (large_optimize_weight > 0) {
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compile_start)
            .count();
    const uint32_t id_bound =
        (shader_module.compilation_result.GetCompilationStatus() ==
             shaderc_compilation_status_success &&
         (shader_module.compilation_result.end() - shader_module.compilation_result.begin()) > 3) ?
            shader_module.compilation_result.begin()[3] :
            0;
    CLOG_DEBUG(&LOG,
               "Large shader optimize '%s': %zu bytes, %.1f ms, status=%d, id_bound=%u",
               full_name.c_str(),
               shader_module.combined_sources.size(),
               elapsed_ms,
               int(shader_module.compilation_result.GetCompilationStatus()),
               id_bound);
  }
  if (do_optimize && (is_optimizer_failure(shader_module.compilation_result) ||
                      exceeds_id_limit(shader_module.compilation_result)))
  {
    CLOG_WARN(&LOG,
              "Optimized compilation failed for '%s' (status=%d), retrying without optimization: "
              "%s",
              full_name.c_str(),
              int(shader_module.compilation_result.GetCompilationStatus()),
              shader_module.compilation_result.GetErrorMessage().c_str());
    shaderc::CompileOptions fallback_options = shaderc_compiler_pool().clone_options(
        spirv_1_4, false, debug_info);
    shader_module.compilation_result = compile_glsl(fallback_options, 0);
    used_unoptimized_fallback = true;
  }
  if (exceeds_id_limit(shader_module.compilation_result)) {
    CLOG_ERROR(&LOG, "Shader '%s' exceeds the SPIR-V ID limit", full_name.c_str());
    return false;
  }
  if (shader_module.compilation_result.GetCompilationStatus() == shaderc_compilation_status_success)
  {
    /* Copy the compiled SPIR-V code into spirv_binary so it can be post-processed.
     * The function VKShaderModule::finalize prefers spirv_binary when it is not empty. */
    const uint32_t *begin = shader_module.compilation_result.begin();
    const uint32_t *end = shader_module.compilation_result.end();
    if ((end - begin) <= SPIRV_HEADER_WORD_COUNT || begin[0] != SpvMagicNumber || begin[3] == 0 ||
        begin[3] > SPIRV_MAX_ID_BOUND)
    {
      CLOG_ERROR(&LOG, "Shader '%s' produced an invalid SPIR-V header", full_name.c_str());
      return false;
    }
    Span<uint32_t> compilation_result_span(begin, end - begin);
    if (inject_op_string && compilation_result_span[3] < SPIRV_MAX_ID_BOUND) {
      const VKDevice &device = VKBackend::get().device;
      const bool stage_use_ray_query = stage != shaderc_geometry_shader &&
                                       shader.use_ray_query_get();
      const uint32_t glsl_version = device.glsl_patch_version_get(stage_use_ray_query);
      spirv_inject_op_string(
          compilation_result_span, shader_module.spirv_binary, full_name, glsl_version);
    }
    else {
      shader_module.spirv_binary = Vector<uint32_t>(compilation_result_span);
    }

#ifdef WITH_GPU_BACKEND_TESTS
    /* TODO(@chrismile): enable the code below once SPIRV-Tools library is available. */
#  if 0
    if (!spirv_validate(shader_module.spirv_binary, full_name)) {
      return false;
    }
#  endif
#endif

    if (used_unoptimized_fallback && !fallback_sources_hash.empty()) {
      shader_module.sources_hash = fallback_sources_hash;
    }
    write_spirv_to_disk(shader_module);
    return true;
  }
  return false;
}

/** \} */

}  // namespace blender::gpu
