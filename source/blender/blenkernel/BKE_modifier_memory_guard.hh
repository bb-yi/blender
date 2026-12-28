/* SPDX-FileCopyrightText: 2026 Angelo Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Cross-platform (macOS, Windows, Linux) pre-allocation memory guard for modifiers and Geometry
 * Nodes that can multiply mesh geometry exponentially (Subsurf, Multires, Octree Remesh, Array,
 * Bevel, Solidify, Subdivide Mesh, Subdivision Surface, Realize Instances).
 */

#pragma once

#include <cstdint>
#include <string>

namespace blender::bke {

/**
 * RAII reservation of estimated peak bytes while a guarded modifier or Geometry Node evaluates.
 * Prevents multiple objects evaluated concurrently by the depsgraph from collectively exhausting
 * available memory. Automatically releases on scope exit.
 */
class ModifierMemoryGuardReservation {
 private:
  int64_t bytes_ = 0;

 public:
  ModifierMemoryGuardReservation() = default;
  explicit ModifierMemoryGuardReservation(int64_t bytes) : bytes_(bytes) {}
  ~ModifierMemoryGuardReservation();

  ModifierMemoryGuardReservation(const ModifierMemoryGuardReservation &) = delete;
  ModifierMemoryGuardReservation &operator=(const ModifierMemoryGuardReservation &) = delete;

  ModifierMemoryGuardReservation(ModifierMemoryGuardReservation &&other) noexcept
      : bytes_(other.bytes_)
  {
    other.bytes_ = 0;
  }
  ModifierMemoryGuardReservation &operator=(ModifierMemoryGuardReservation &&other) noexcept;
};

struct ModifierMemoryGuardResult {
  bool fits = true;
  double estimated_verts = 0.0;
  double estimated_corners = 0.0;
  double estimated_bytes = 0.0;
  double budget_bytes = 0.0;
  std::string error_message;
  ModifierMemoryGuardReservation reservation;
};

/**
 * Stack-scoped receiver for guard refusals during ``MOD_APPLY_TO_ORIGINAL`` (Apply Modifier) and
 * ``Convert to Mesh``. Thread-safe across TBB worker threads spawned during Geometry Nodes
 * evaluation so refused modifiers are never silently discarded.
 */
class ModifierMemoryGuardApplyScope {
 private:
  std::string *prev_ = nullptr;

 public:
  std::string error;

  ModifierMemoryGuardApplyScope();
  ~ModifierMemoryGuardApplyScope();

  ModifierMemoryGuardApplyScope(const ModifierMemoryGuardApplyScope &) = delete;
  ModifierMemoryGuardApplyScope &operator=(const ModifierMemoryGuardApplyScope &) = delete;
};

/**
 * Stack-scoped receiver for guard refusals during final render evaluation (``RE_engine_render``).
 * Thread-safe across depsgraph worker threads so renders fail with a report instead of silently
 * outputting un-subdivided geometry.
 */
class ModifierMemoryGuardRenderScope {
 private:
  std::string *prev_ = nullptr;

 public:
  std::string error;

  ModifierMemoryGuardRenderScope();
  ~ModifierMemoryGuardRenderScope();

  ModifierMemoryGuardRenderScope(const ModifierMemoryGuardRenderScope &) = delete;
  ModifierMemoryGuardRenderScope &operator=(const ModifierMemoryGuardRenderScope &) = delete;
};

/** Record a refusal message on the active ``ModifierMemoryGuardApplyScope`` (thread-safe). */
void modifier_memory_guard_record_refusal(const std::string &error_message);

/**
 * Log a visible diagnostic to stderr and record on the active ``ModifierMemoryGuardRenderScope``
 * when a guard skips a modifier or Geometry Node during final render evaluation.
 */
void modifier_memory_guard_log_render_skip(const char *object_name,
                                           const char *modifier_name,
                                           const std::string &error_message);

/**
 * Check whether an estimated geometry allocation fits safely inside available host memory,
 * concurrent depsgraph reservations, and 32-bit mesh index limits. Fast-paths tiny allocations
 * (<250K verts, <1M corners) with zero syscalls unless ``BLENDER_MODIFIER_GUARD_MAX_VERTS`` is set.
 * Keep the returned result alive until the guarded allocation completes so its reservation holds.
 */
ModifierMemoryGuardResult modifier_memory_guard_check(const char *op_label,
                                                      double estimated_verts,
                                                      double estimated_corners,
                                                      double bytes_per_vert = 160.0,
                                                      double bytes_per_corner = 40.0);

/** Helper for exponential 4^level subdivision checks (Subsurf, Multires, GN Subdivide). */
ModifierMemoryGuardResult modifier_memory_guard_subdiv(const char *op_label,
                                                       int64_t base_verts,
                                                       int64_t base_corners,
                                                       int level,
                                                       double bytes_per_vert = 180.0);

}  // namespace blender::bke
