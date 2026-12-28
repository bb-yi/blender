/* SPDX-FileCopyrightText: 2026 Angelo Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <string>

#include "BLI_path_utils.hh"
#include "BLI_system.hh"

#include "BKE_modifier_memory_guard.hh" /* own include */

namespace blender::bke {

static constexpr double FAST_PATH_VERTS = 250'000.0;
static constexpr double FAST_PATH_CORNERS = 1'000'000.0;
static constexpr double MAX_SAFE_CORNERS = double(std::numeric_limits<int32_t>::max()) * 0.75;
static constexpr double MAX_SAFE_VERTS = double(std::numeric_limits<int32_t>::max()) * 0.5;
static constexpr double RESERVE_PHYSICAL_SHARE = 0.12;
static constexpr double RESERVE_MIN_BYTES = 1024.0 * 1024.0 * 1024.0;
static constexpr double ASSUMED_FREE_BYTES = 4.0 * 1024.0 * 1024.0 * 1024.0;

/** Concurrent in-flight bytes reserved across depsgraph worker threads. */
static std::atomic<int64_t> g_reserved_bytes{0};

/**
 * Active Apply/Convert scope shared across TBB worker threads spawned during modifier/GN
 * evaluation (fast-checked via atomic counter so normal viewport eval takes zero locks).
 */
static std::atomic<int> g_apply_guard_depth{0};
static std::mutex g_apply_guard_mutex;
static std::string *g_apply_guard_error = nullptr;

/** Active final-render scope so render-mode guard skips fail the render with a clear report. */
static std::atomic<int> g_render_guard_depth{0};
static std::mutex g_render_guard_mutex;
static std::string *g_render_guard_error = nullptr;

ModifierMemoryGuardReservation::~ModifierMemoryGuardReservation()
{
  if (bytes_ > 0) {
    g_reserved_bytes.fetch_sub(bytes_, std::memory_order_acq_rel);
  }
}

ModifierMemoryGuardReservation &ModifierMemoryGuardReservation::operator=(
    ModifierMemoryGuardReservation &&other) noexcept
{
  if (this != &other) {
    if (bytes_ > 0) {
      g_reserved_bytes.fetch_sub(bytes_, std::memory_order_acq_rel);
    }
    bytes_ = other.bytes_;
    other.bytes_ = 0;
  }
  return *this;
}

ModifierMemoryGuardApplyScope::ModifierMemoryGuardApplyScope()
{
  std::scoped_lock lock(g_apply_guard_mutex);
  prev_ = g_apply_guard_error;
  g_apply_guard_error = &error;
  g_apply_guard_depth.fetch_add(1, std::memory_order_release);
}

ModifierMemoryGuardApplyScope::~ModifierMemoryGuardApplyScope()
{
  std::scoped_lock lock(g_apply_guard_mutex);
  g_apply_guard_error = prev_;
  g_apply_guard_depth.fetch_sub(1, std::memory_order_release);
}

ModifierMemoryGuardRenderScope::ModifierMemoryGuardRenderScope()
{
  std::scoped_lock lock(g_render_guard_mutex);
  prev_ = g_render_guard_error;
  g_render_guard_error = &error;
  g_render_guard_depth.fetch_add(1, std::memory_order_release);
}

ModifierMemoryGuardRenderScope::~ModifierMemoryGuardRenderScope()
{
  std::scoped_lock lock(g_render_guard_mutex);
  g_render_guard_error = prev_;
  g_render_guard_depth.fetch_sub(1, std::memory_order_release);
}

void modifier_memory_guard_record_refusal(const std::string &error_message)
{
  if (g_apply_guard_depth.load(std::memory_order_acquire) <= 0 || error_message.empty()) {
    return;
  }
  std::scoped_lock lock(g_apply_guard_mutex);
  if (g_apply_guard_error != nullptr && g_apply_guard_error->empty()) {
    *g_apply_guard_error = error_message;
  }
}

void modifier_memory_guard_log_render_skip(const char *object_name,
                                           const char *modifier_name,
                                           const std::string &error_message)
{
  const char *oname = (object_name && object_name[0]) ? object_name : "<object>";
  const char *mname = (modifier_name && modifier_name[0]) ? modifier_name : "<modifier>";
  std::fprintf(stderr, "BLENDER RENDER ERROR [%s / %s]: %s\n", oname, mname, error_message.c_str());
  std::fflush(stderr);
  if (g_render_guard_depth.load(std::memory_order_acquire) > 0 && !error_message.empty()) {
    std::scoped_lock lock(g_render_guard_mutex);
    if (g_render_guard_error != nullptr && g_render_guard_error->empty()) {
      *g_render_guard_error = std::string(oname) + " / " + mname + ": " + error_message;
    }
  }
}

struct EnvConfig {
  bool disabled = false;
  double max_verts_override = 0.0;
};

static const EnvConfig &cached_env_config()
{
  static EnvConfig cfg;
  static std::once_flag once;
  std::call_once(once, []() {
    if (const char *v = BLI_getenv("BLENDER_DISABLE_MODIFIER_GUARD")) {
      cfg.disabled = (v[0] == '1' && v[1] == '\0');
    }
    if (const char *v = BLI_getenv("BLENDER_MODIFIER_GUARD_MAX_VERTS")) {
      if (v[0] != '\0') {
        const double parsed = std::strtod(v, nullptr);
        if (std::isfinite(parsed) && parsed > 0.0) {
          cfg.max_verts_override = parsed;
        }
      }
    }
  });
  return cfg;
}

static double available_memory_budget_bytes()
{
  size_t avail_ex = 0;
  const bool have_avail = BLI_system_memory_available_bytes_ex(&avail_ex);
  const size_t phys_u = BLI_system_memory_physical_bytes();
  double avail = have_avail ? double(avail_ex) : ASSUMED_FREE_BYTES;
  const double reserve = std::max(RESERVE_MIN_BYTES,
                                  (phys_u > 0 ? double(phys_u) : avail) * RESERVE_PHYSICAL_SHARE);
  double budget = std::max(0.0, avail - reserve);

  return budget;
}

static std::string format_count_short(double count)
{
  if (!std::isfinite(count) || count < 0.0) {
    return "overflow";
  }
  char buf[64];
  if (count >= 1e9) {
    std::snprintf(buf, sizeof(buf), "%.1fB", count / 1e9);
  }
  else if (count >= 1e6) {
    std::snprintf(buf, sizeof(buf), "%.1fM", count / 1e6);
  }
  else if (count >= 1e3) {
    std::snprintf(buf, sizeof(buf), "%.1fK", count / 1e3);
  }
  else {
    std::snprintf(buf, sizeof(buf), "%.0f", count);
  }
  return std::string(buf);
}

static std::string format_bytes_short(double bytes)
{
  if (!std::isfinite(bytes)) {
    return "overflow";
  }
  char buf[64];
  const double gib = 1024.0 * 1024.0 * 1024.0;
  const double mib = 1024.0 * 1024.0;
  if (bytes >= gib) {
    std::snprintf(buf, sizeof(buf), "%.1f GiB", bytes / gib);
  }
  else {
    std::snprintf(buf, sizeof(buf), "%.0f MiB", std::max(0.0, bytes / mib));
  }
  return std::string(buf);
}

ModifierMemoryGuardResult modifier_memory_guard_check(const char *op_label,
                                                      double estimated_verts,
                                                      double estimated_corners,
                                                      double bytes_per_vert,
                                                      double bytes_per_corner)
{
  ModifierMemoryGuardResult res;
  const EnvConfig &env = cached_env_config();
  if (env.disabled) {
    return res;
  }

  const char *label = (op_label && op_label[0]) ? op_label : "Modifier";

  /* Validate finiteness BEFORE clamping so NaN / Inf can never silently pass via std::max. */
  if (!std::isfinite(estimated_verts) || !std::isfinite(estimated_corners) ||
      !std::isfinite(bytes_per_vert) || !std::isfinite(bytes_per_corner))
  {
    res.fits = false;
    res.error_message = std::string(label) +
                        " skipped (memory guard): non-finite geometry estimate. Lower level or count.";
    modifier_memory_guard_record_refusal(res.error_message);
    return res;
  }

  res.estimated_verts = std::max(0.0, estimated_verts);
  res.estimated_corners = std::max(0.0, estimated_corners);

  if (env.max_verts_override <= 0.0 && res.estimated_verts < FAST_PATH_VERTS &&
      res.estimated_corners < FAST_PATH_CORNERS)
  {
    return res;
  }

  res.estimated_bytes = res.estimated_verts * std::max(1.0, bytes_per_vert) +
                        res.estimated_corners * std::max(1.0, bytes_per_corner);

  if (env.max_verts_override > 0.0 && res.estimated_verts > env.max_verts_override) {
    res.fits = false;
    res.error_message = std::string(label) + " skipped (memory guard): estimated " +
                        format_count_short(res.estimated_verts) + " verts exceeds configured cap (" +
                        format_count_short(env.max_verts_override) +
                        "). Lower level/count or enable Simplify.";
    modifier_memory_guard_record_refusal(res.error_message);
    return res;
  }

  if (!std::isfinite(res.estimated_bytes) || res.estimated_corners > MAX_SAFE_CORNERS ||
      res.estimated_verts > MAX_SAFE_VERTS)
  {
    res.fits = false;
    res.error_message = std::string(label) + " skipped (memory guard): estimated " +
                        format_count_short(res.estimated_verts) +
                        " verts exceeds Blender's 32-bit mesh limit. Lower level or count.";
    modifier_memory_guard_record_refusal(res.error_message);
    return res;
  }

  res.budget_bytes = available_memory_budget_bytes();
  const int64_t req_bytes = std::max<int64_t>(
      1, int64_t(std::min(res.estimated_bytes, double(std::numeric_limits<int64_t>::max() / 2))));
  const int64_t ceiling = int64_t(
      std::min(res.budget_bytes, double(std::numeric_limits<int64_t>::max() / 2)));

  int64_t cur = g_reserved_bytes.load(std::memory_order_acquire);
  while (true) {
    if (req_bytes > ceiling - cur) {
      res.fits = false;
      res.error_message = std::string(label) + " skipped (memory guard): estimated " +
                          format_count_short(res.estimated_verts) + " verts (~" +
                          format_bytes_short(res.estimated_bytes) +
                          ") exceeds available memory (" +
                          format_bytes_short(std::max(0.0, double(ceiling - cur))) +
                          "). Lower level/count or enable Simplify.";
      modifier_memory_guard_record_refusal(res.error_message);
      return res;
    }
    if (g_reserved_bytes.compare_exchange_weak(
            cur, cur + req_bytes, std::memory_order_acq_rel, std::memory_order_acquire))
    {
      res.reservation = ModifierMemoryGuardReservation(req_bytes);
      return res;
    }
  }
}

ModifierMemoryGuardResult modifier_memory_guard_subdiv(const char *op_label,
                                                       int64_t base_verts,
                                                       int64_t base_corners,
                                                       int level,
                                                       double bytes_per_vert)
{
  if (level <= 0 || base_verts <= 0) {
    return {};
  }
  const int clamped = std::min(level, 16);
  const double factor = std::pow(4.0, double(clamped));
  const double est_corners = double(std::max<int64_t>(base_corners, base_verts * 3)) * factor;
  const double est_verts = std::max(double(base_verts) * factor, est_corners * 0.25);
  return modifier_memory_guard_check(op_label, est_verts, est_corners, bytes_per_vert, 36.0);
}

}  // namespace blender::bke
