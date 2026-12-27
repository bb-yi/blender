/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace blender::gpu::compile_telemetry {

enum class CompileCategory : uint8_t {
  EEVEECore = 0,
  Raytracing,
  PathTracing,
  Shadows,
  Volume,
  PostFX,
  NPR,
  Overlay,
  Compositor,
  VulkanPSO,
  OtherEngine,
  Count,
};

constexpr int kCategoryCount = int(CompileCategory::Count);

const char *category_label(CompileCategory category);
CompileCategory classify_name(const char *name, const char *kind = nullptr);
bool is_material_shader_name(const char *name);

struct EngineCompileEvent {
  uint64_t seq = 0;
  double timestamp_sec = 0.0;
  CompileCategory category = CompileCategory::OtherEngine;
  std::string kind; /* "Shader", "RT Pipeline", "PSO" */
  std::string name;
  double compile_ms = 0.0;
  bool is_async = false;
};

struct EngineCompileWave {
  uint64_t wave_id = 0;
  double start_sec = 0.0;
  double end_sec = 0.0;
  double wall_ms = 0.0;
  double sum_compile_ms = 0.0;
  int event_count = 0;
  std::string primary_label;
  std::array<double, kCategoryCount> category_ms{};
  std::array<int, kCategoryCount> category_counts{};
  std::vector<EngineCompileEvent> top_events;
};

struct EngineCompileSnapshot {
  double total_compile_ms = 0.0;
  int total_event_count = 0;
  int active_pending_count = 0;
  double active_wave_wall_ms = 0.0;
  std::array<double, kCategoryCount> category_ms{};
  std::array<int, kCategoryCount> category_counts{};
  std::vector<EngineCompileWave> waves; /* Most recent first. */
};

struct MaterialPassCompileRecord {
  uint64_t pass_key = 0;
  std::string pass_label;
  std::string status; /* "Queued", "Ready", "Failed" */
  double codegen_ms = 0.0;
  double worker_compile_ms = 0.0;
  double pso_ms = 0.0;
  double wall_ms = 0.0;
  bool is_cache_hit = false;
  std::string error;
};

struct MaterialCompileRecord {
  uint32_t session_uid = 0;
  std::string raw_id_name;   /* e.g. "MAWood" */
  std::string material_name; /* e.g. "Wood" */
  std::string status;        /* "Queued", "Ready", "Failed" */
  double total_codegen_ms = 0.0;
  double total_worker_compile_ms = 0.0;
  double total_pso_ms = 0.0;
  double total_compile_ms = 0.0;
  double max_wall_ms = 0.0;
  int variant_count = 0;
  uint64_t last_seq = 0;
  std::vector<MaterialPassCompileRecord> passes;
};

void active_compile_begin();
void active_compile_end();
void active_compile_summary(int &r_pending_shaders, double &r_current_wave_wall_ms);

void record_engine_compile(const char *name,
                           const char *kind,
                           double compile_ms,
                           bool is_async,
                           std::optional<CompileCategory> explicit_cat = std::nullopt);

void record_material_codegen(uint32_t session_uid,
                             const char *raw_id_name,
                             uint64_t pass_key,
                             const char *variant_label,
                             double codegen_ms,
                             bool is_queued,
                             bool is_cache_hit);

void record_material_compile_done(uint32_t session_uid,
                                  const char *raw_id_name,
                                  uint64_t pass_key,
                                  const char *variant_label,
                                  double worker_compile_ms,
                                  double wall_ms,
                                  bool success,
                                  const char *error);

void record_pso_compile(const char *shader_name, double pso_ms);

EngineCompileSnapshot snapshot_engine();
std::vector<MaterialCompileRecord> snapshot_materials();

void clear_engine_history();
void clear_material_history();

}  // namespace blender::gpu::compile_telemetry
