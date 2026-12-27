/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "GPU_compile_telemetry.hh"

#include "BLI_time.hh"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace blender::gpu::compile_telemetry {

namespace {

constexpr double kWaveGapSeconds = 0.6;
constexpr double kStandaloneNoiseMs = 0.5;
constexpr size_t kMaxWaves = 32;
constexpr size_t kMaxEventsPerWave = 16;

using IntervalList = std::vector<std::pair<double, double>>;

void merge_interval(IntervalList &intervals, const double start_sec, const double now)
{
  intervals.emplace_back(start_sec, now);
  if (intervals.size() <= 1) {
    return;
  }
  std::sort(intervals.begin(), intervals.end());
  size_t write_idx = 0;
  for (size_t i = 1; i < intervals.size(); i++) {
    if (intervals[i].first <= intervals[write_idx].second) {
      intervals[write_idx].second = std::max(intervals[write_idx].second, intervals[i].second);
    }
    else {
      write_idx++;
      intervals[write_idx] = intervals[i];
    }
  }
  intervals.resize(write_idx + 1);
}

double union_busy_ms(const IntervalList &intervals)
{
  double total_sec = 0.0;
  for (const auto &iv : intervals) {
    total_sec += std::max(0.0, iv.second - iv.first);
  }
  return total_sec * 1000.0;
}

std::string escape_shader_identifier(const std::string_view raw)
{
  std::string out;
  const size_t max_len = std::min<size_t>(raw.size(), 63);
  out.reserve(max_len);
  for (size_t i = 0; i < max_len; i++) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    out.push_back(std::isalnum(c) ? char(c) : '_');
  }
  return out;
}

struct RegistryState {
  std::mutex mutex;
  uint64_t next_seq = 1;
  uint64_t next_wave_id = 1;
  double total_engine_ms = 0.0;
  int total_engine_events = 0;
  std::array<double, kCategoryCount> category_ms{};
  std::array<int, kCategoryCount> category_counts{};
  std::vector<EngineCompileWave> waves; /* Chronological order; reversed on snapshot. */
  std::vector<IntervalList> wave_intervals;

  std::unordered_map<std::string, MaterialCompileRecord> materials_by_raw_name;

  std::atomic<int> active_pending = 0;
  double active_wave_start_sec = 0.0;
};

RegistryState &registry()
{
  static RegistryState instance;
  return instance;
}

std::string to_lower_copy(const char *text)
{
  if (text == nullptr) {
    return "";
  }
  std::string out(text);
  for (char &ch : out) {
    ch = char(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::string strip_id_prefix(const char *raw_id_name)
{
  if (raw_id_name == nullptr || raw_id_name[0] == '\0') {
    return "<Unknown>";
  }
  const std::string_view sv(raw_id_name);
  if (sv.size() > 2 &&
      ((sv[0] == 'M' && sv[1] == 'A') || (sv[0] == 'W' && sv[1] == 'O') ||
       (sv[0] == 'L' && sv[1] == 'A')))
  {
    return std::string(sv.substr(2));
  }
  return std::string(sv);
}

void recompute_material_totals(MaterialCompileRecord &rec)
{
  double cg = 0.0;
  double wk = 0.0;
  double pso = 0.0;
  double max_wall = 0.0;
  bool any_queued = false;
  bool any_failed = false;
  bool any_ready = false;

  for (const MaterialPassCompileRecord &p : rec.passes) {
    cg += p.codegen_ms;
    wk += p.worker_compile_ms;
    pso += p.pso_ms;
    max_wall = std::max(max_wall, p.wall_ms);
    if (p.status == "Queued") {
      any_queued = true;
    }
    else if (p.status == "Failed") {
      any_failed = true;
    }
    else if (p.status == "Ready") {
      any_ready = true;
    }
  }

  rec.total_codegen_ms = cg;
  rec.total_worker_compile_ms = wk;
  rec.total_pso_ms = pso;
  rec.total_compile_ms = cg + wk + pso;
  rec.max_wall_ms = max_wall;
  rec.variant_count = int(rec.passes.size());
  if (any_queued) {
    rec.status = "Queued";
  }
  else if (any_failed) {
    rec.status = "Failed";
  }
  else if (any_ready) {
    rec.status = "Ready";
  }
  else {
    rec.status = "Pending";
  }
}

MaterialPassCompileRecord &ensure_material_pass(MaterialCompileRecord &rec,
                                                const uint64_t pass_key,
                                                const char *variant_label)
{
  const std::string label = (variant_label && variant_label[0] != '\0') ? variant_label :
                                                                          "Surface";
  for (MaterialPassCompileRecord &p : rec.passes) {
    if (pass_key != 0 && p.pass_key == pass_key) {
      if (p.pass_label.empty() || p.pass_label == "Surface") {
        p.pass_label = label;
      }
      return p;
    }
    if (pass_key == 0 && p.pass_label == label) {
      return p;
    }
  }
  MaterialPassCompileRecord created;
  created.pass_key = pass_key;
  created.pass_label = label;
  created.status = "Queued";
  rec.passes.push_back(std::move(created));
  return rec.passes.back();
}

void update_wave_primary_label(EngineCompileWave &wave)
{
  int best_cat = int(CompileCategory::OtherEngine);
  double best_ms = -1.0;
  for (int i = 0; i < kCategoryCount; i++) {
    if (wave.category_ms[i] > best_ms) {
      best_ms = wave.category_ms[i];
      best_cat = i;
    }
  }
  wave.primary_label = category_label(CompileCategory(best_cat));
}

}  // namespace

const char *category_label(const CompileCategory category)
{
  switch (category) {
    case CompileCategory::EEVEECore:
      return "EEVEE Core";
    case CompileCategory::Raytracing:
      return "Raytracing";
    case CompileCategory::PathTracing:
      return "Path Tracing";
    case CompileCategory::Shadows:
      return "Shadows";
    case CompileCategory::Volume:
      return "Volume";
    case CompileCategory::PostFX:
      return "PostFX";
    case CompileCategory::NPR:
      return "NPR";
    case CompileCategory::Overlay:
      return "Overlay";
    case CompileCategory::Compositor:
      return "Compositor";
    case CompileCategory::VulkanPSO:
      return "Vulkan PSO (Driver)";
    case CompileCategory::OtherEngine:
      return "Other Engine";
    case CompileCategory::Count:
      break;
  }
  return "Other Engine";
}

bool is_material_shader_name(const char *name)
{
  if (name == nullptr || name[0] == '\0') {
    return false;
  }
  const std::string_view sv(name);
  if (sv == "GPU_material_from_callbacks") {
    return true;
  }
  if (sv.size() > 2 &&
      ((sv[0] == 'M' && sv[1] == 'A') || (sv[0] == 'W' && sv[1] == 'O') ||
       (sv[0] == 'L' && sv[1] == 'A')))
  {
    return true;
  }
  return false;
}

CompileCategory classify_name(const char *name, const char *kind)
{
  const std::string lower = to_lower_copy(name);
  if (lower.find("eevee_pt_") != std::string::npos ||
      lower.find("pt_raygen") != std::string::npos ||
      lower.find("pt_sharc") != std::string::npos ||
      lower.find("pt_regir") != std::string::npos ||
      lower.find("pathtracing") != std::string::npos)
  {
    return CompileCategory::PathTracing;
  }
  if (lower.find("eevee_ray_") != std::string::npos ||
      lower.find("eevee_horizon_") != std::string::npos ||
      lower.find("raytrace") != std::string::npos ||
      lower.find("hwrt") != std::string::npos)
  {
    return CompileCategory::Raytracing;
  }
  if (lower.find("eevee_shadow_") != std::string::npos ||
      lower.find("shadow_") != std::string::npos)
  {
    return CompileCategory::Shadows;
  }
  if (lower.find("eevee_volume_") != std::string::npos ||
      lower.find("froxel") != std::string::npos)
  {
    return CompileCategory::Volume;
  }
  if (lower.find("eevee_dof_") != std::string::npos ||
      lower.find("depth_of_field") != std::string::npos ||
      lower.find("motion_blur") != std::string::npos ||
      lower.find("ambient_occlusion") != std::string::npos ||
      lower.find("gtao") != std::string::npos ||
      lower.find("subsurface") != std::string::npos ||
      lower.find("dlss") != std::string::npos ||
      lower.find("eevee_film_") != std::string::npos)
  {
    return CompileCategory::PostFX;
  }
  if (lower.find("eevee_npr_") != std::string::npos ||
      lower.find("eevee_filter_") != std::string::npos ||
      lower.find("outline") != std::string::npos)
  {
    return CompileCategory::NPR;
  }
  if (lower.find("eevee_") != std::string::npos) {
    return CompileCategory::EEVEECore;
  }
  if (lower.find("overlay_") != std::string::npos) {
    return CompileCategory::Overlay;
  }
  if (lower.find("compositor_") != std::string::npos) {
    return CompileCategory::Compositor;
  }
  if (kind != nullptr && std::strcmp(kind, "PSO") == 0) {
    return CompileCategory::VulkanPSO;
  }
  return CompileCategory::OtherEngine;
}

void active_compile_begin()
{
  RegistryState &st = registry();
  const int prev = st.active_pending.fetch_add(1, std::memory_order_acq_rel);
  if (prev == 0) {
    std::lock_guard lock(st.mutex);
    if (st.active_pending.load(std::memory_order_acquire) > 0 && st.active_wave_start_sec == 0.0) {
      st.active_wave_start_sec = BLI_time_now_seconds();
    }
  }
}

void active_compile_end()
{
  RegistryState &st = registry();
  const int cur = st.active_pending.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (cur <= 0) {
    if (cur < 0) {
      st.active_pending.store(0, std::memory_order_release);
    }
    std::lock_guard lock(st.mutex);
    if (st.active_pending.load(std::memory_order_acquire) == 0) {
      st.active_wave_start_sec = 0.0;
    }
  }
}

void active_compile_summary(int &r_pending_shaders, double &r_current_wave_wall_ms)
{
  RegistryState &st = registry();
  r_pending_shaders = std::max(0, st.active_pending.load(std::memory_order_acquire));
  if (r_pending_shaders > 0) {
    std::lock_guard lock(st.mutex);
    r_current_wave_wall_ms = (st.active_wave_start_sec > 0.0) ?
                                 std::max(0.0,
                                          (BLI_time_now_seconds() - st.active_wave_start_sec) *
                                              1000.0) :
                                 0.0;
  }
  else {
    r_current_wave_wall_ms = 0.0;
  }
}

void record_engine_compile(const char *name,
                           const char *kind,
                           const double compile_ms,
                           const bool is_async,
                           const std::optional<CompileCategory> explicit_cat)
{
  if (compile_ms < 0.0) {
    return;
  }
  const double now = BLI_time_now_seconds();
  const CompileCategory cat = explicit_cat.has_value() ? *explicit_cat : classify_name(name, kind);
  const int cat_idx = int(cat);

  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);

  const uint64_t seq = st.next_seq++;
  st.total_engine_ms += compile_ms;
  st.total_engine_events += 1;
  st.category_ms[cat_idx] += compile_ms;
  st.category_counts[cat_idx] += 1;

  const double start_sec = std::max(0.0, now - (compile_ms * 0.001));
  const bool attach_to_existing =
      !st.waves.empty() && (start_sec - st.waves.back().end_sec) <= kWaveGapSeconds;
  if (!attach_to_existing && compile_ms < kStandaloneNoiseMs) {
    /* Still counted in category/total counters above, just don't spawn a 0 ms noise wave. */
    return;
  }
  if (!attach_to_existing) {
    EngineCompileWave wave;
    wave.wave_id = st.next_wave_id++;
    wave.start_sec = start_sec;
    wave.end_sec = now;
    wave.wall_ms = compile_ms;
    st.waves.push_back(std::move(wave));
    st.wave_intervals.emplace_back();
    if (st.waves.size() > kMaxWaves) {
      st.waves.erase(st.waves.begin());
      st.wave_intervals.erase(st.wave_intervals.begin());
    }
  }

  EngineCompileWave &wave = st.waves.back();
  IntervalList &intervals = st.wave_intervals.back();
  merge_interval(intervals, start_sec, now);
  wave.start_sec = std::min(wave.start_sec, start_sec);
  wave.end_sec = std::max(wave.end_sec, now);
  wave.sum_compile_ms += compile_ms;
  wave.wall_ms = std::min(wave.sum_compile_ms, union_busy_ms(intervals));
  wave.event_count += 1;
  wave.category_ms[cat_idx] += compile_ms;
  wave.category_counts[cat_idx] += 1;
  update_wave_primary_label(wave);

  EngineCompileEvent ev;
  ev.seq = seq;
  ev.timestamp_sec = now;
  ev.category = cat;
  ev.kind = kind ? kind : "Shader";
  ev.name = (name && name[0] != '\0') ? name : "<unnamed>";
  ev.compile_ms = compile_ms;
  ev.is_async = is_async;

  wave.top_events.push_back(std::move(ev));
  std::sort(wave.top_events.begin(),
            wave.top_events.end(),
            [](const EngineCompileEvent &a, const EngineCompileEvent &b) {
              return a.compile_ms > b.compile_ms;
            });
  if (wave.top_events.size() > kMaxEventsPerWave) {
    wave.top_events.resize(kMaxEventsPerWave);
  }
}

void record_material_codegen(const uint32_t session_uid,
                             const char *raw_id_name,
                             const uint64_t pass_key,
                             const char *variant_label,
                             const double codegen_ms,
                             const bool is_queued,
                             const bool is_cache_hit)
{
  const std::string key = (raw_id_name && raw_id_name[0] != '\0') ? raw_id_name : "<Unknown>";
  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);

  MaterialCompileRecord &rec = st.materials_by_raw_name[key];
  if (rec.raw_id_name.empty()) {
    rec.raw_id_name = key;
    rec.material_name = strip_id_prefix(key.c_str());
  }
  if (session_uid != 0) {
    rec.session_uid = session_uid;
  }
  rec.last_seq = st.next_seq++;

  MaterialPassCompileRecord &pass = ensure_material_pass(rec, pass_key, variant_label);
  pass.codegen_ms += std::max(0.0, codegen_ms);
  pass.is_cache_hit = is_cache_hit;
  if (is_queued) {
    pass.status = "Queued";
  }
  recompute_material_totals(rec);
}

void record_material_compile_done(const uint32_t session_uid,
                                  const char *raw_id_name,
                                  const uint64_t pass_key,
                                  const char *variant_label,
                                  const double worker_compile_ms,
                                  const double wall_ms,
                                  const bool success,
                                  const char *error)
{
  const std::string key = (raw_id_name && raw_id_name[0] != '\0') ? raw_id_name : "<Unknown>";
  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);

  MaterialCompileRecord &rec = st.materials_by_raw_name[key];
  if (rec.raw_id_name.empty()) {
    rec.raw_id_name = key;
    rec.material_name = strip_id_prefix(key.c_str());
  }
  if (session_uid != 0) {
    rec.session_uid = session_uid;
  }
  rec.last_seq = st.next_seq++;

  MaterialPassCompileRecord &pass = ensure_material_pass(rec, pass_key, variant_label);
  pass.worker_compile_ms = std::max(pass.worker_compile_ms, worker_compile_ms);
  pass.wall_ms = std::max(pass.wall_ms, wall_ms);
  pass.status = success ? "Ready" : "Failed";
  if (!success && error != nullptr && error[0] != '\0') {
    pass.error = error;
  }
  recompute_material_totals(rec);
}

void record_pso_compile(const char *shader_name, const double pso_ms)
{
  if (pso_ms <= 0.0) {
    return;
  }
  if (is_material_shader_name(shader_name)) {
    const std::string key(shader_name);
    RegistryState &st = registry();
    std::lock_guard lock(st.mutex);

    auto it = st.materials_by_raw_name.find(key);
    if (it == st.materials_by_raw_name.end()) {
      /* Prefix or escaped-identifier match: Shader::Shader escapes non-alnum chars to '_'
       * (and truncates to 63 chars) and Vulkan debug labels may append suffixes. */
      for (auto entry_it = st.materials_by_raw_name.begin();
           entry_it != st.materials_by_raw_name.end();
           ++entry_it)
      {
        if (key.rfind(entry_it->first, 0) == 0 ||
            key.rfind(escape_shader_identifier(entry_it->first), 0) == 0)
        {
          it = entry_it;
          break;
        }
      }
    }
    if (it != st.materials_by_raw_name.end()) {
      MaterialCompileRecord &rec = it->second;
      rec.last_seq = st.next_seq++;
      MaterialPassCompileRecord &pass = ensure_material_pass(rec, 0, "PSO");
      pass.pso_ms += pso_ms;
      pass.status = "Ready";
      recompute_material_totals(rec);
      return;
    }
  }
  record_engine_compile(shader_name, "PSO", pso_ms, false);
}

EngineCompileSnapshot snapshot_engine()
{
  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);

  EngineCompileSnapshot snap;
  snap.total_compile_ms = st.total_engine_ms;
  snap.total_event_count = st.total_engine_events;
  snap.active_pending_count = std::max(0, st.active_pending.load(std::memory_order_relaxed));
  snap.active_wave_wall_ms = (snap.active_pending_count > 0 && st.active_wave_start_sec > 0.0) ?
                                 std::max(0.0,
                                          (BLI_time_now_seconds() - st.active_wave_start_sec) *
                                              1000.0) :
                                 0.0;
  snap.category_ms = st.category_ms;
  snap.category_counts = st.category_counts;
  snap.waves.assign(st.waves.rbegin(), st.waves.rend());
  return snap;
}

std::vector<MaterialCompileRecord> snapshot_materials()
{
  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);

  std::vector<MaterialCompileRecord> out;
  out.reserve(st.materials_by_raw_name.size());
  for (const auto &kv : st.materials_by_raw_name) {
    out.push_back(kv.second);
  }
  return out;
}

void clear_engine_history()
{
  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);
  st.total_engine_ms = 0.0;
  st.total_engine_events = 0;
  st.category_ms = {};
  st.category_counts = {};
  st.waves.clear();
  st.wave_intervals.clear();
}

void clear_material_history()
{
  RegistryState &st = registry();
  std::lock_guard lock(st.mutex);
  st.materials_by_raw_name.clear();
}

}  // namespace blender::gpu::compile_telemetry
