/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spoutliner
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "BKE_main.hh"
#include "BKE_scene_runtime.hh"

#include "BLI_hash_c.hh"
#include "BLI_listbase.hh"
#include "BLI_timecode.hh"
#include "BLT_translation.hh"

#include "DNA_material_types.h"
#include "DNA_outliner_types.h"
#include "DNA_scene_types.h"
#include "DNA_space_types.h"

#include "GPU_compile_telemetry.hh"
#include "GPU_material.hh"

#include "../outliner_intern.hh"
#include "tree_display.hh"
#include "tree_element_label.hh"

namespace blender::ed::outliner {

namespace {

std::string fmt_ms(const double value, const int precision = 2)
{
  std::ostringstream s;
  s << std::fixed << std::setprecision(precision) << value;
  return s.str();
}

std::string fmt_duration(const double ms)
{
  if (ms >= 1000.0) {
    return fmt_ms(ms * 0.001, 2) + " s";
  }
  return fmt_ms(ms, 1) + " ms";
}

std::string fmt_pct(const double part, const double total)
{
  if (total <= 0.001) {
    return "";
  }
  const double pct = std::min(100.0, (part / total) * 100.0);
  std::ostringstream s;
  s << std::fixed << std::setprecision(1) << pct << "%";
  return s.str();
}

struct PerfTreeItem {
  std::string key;
  std::string label;
  bool default_open = false;
  std::vector<std::unique_ptr<PerfTreeItem>> children;

  PerfTreeItem(std::string key, std::string label, bool default_open = false)
      : key(std::move(key)), label(std::move(label)), default_open(default_open)
  {
  }

  PerfTreeItem &add(std::string child_key, std::string child_label, bool open = false)
  {
    children.push_back(
        std::make_unique<PerfTreeItem>(std::move(child_key), std::move(child_label), open));
    return *children.back();
  }
};

void collect_keys(const PerfTreeItem &item, std::vector<std::string> &r_keys)
{
  r_keys.push_back(item.key);
  for (const auto &child : item.children) {
    collect_keys(*child, r_keys);
  }
}

struct PerformanceTreeBuilder {
  AbstractTreeDisplay &tree_display;
  ID &owner_id;
  std::unordered_map<std::string, short> key_indices;

  PerformanceTreeBuilder(AbstractTreeDisplay &tree_display,
                         ID &owner_id,
                         std::vector<std::string> persistent_keys)
      : tree_display(tree_display), owner_id(owner_id)
  {
    std::sort(persistent_keys.begin(), persistent_keys.end());
    persistent_keys.erase(
        std::unique(persistent_keys.begin(), persistent_keys.end()), persistent_keys.end());
    std::unordered_set<short> used_indices;
    for (const std::string &key : persistent_keys) {
      short index = short((BLI_hash_string(key.c_str()) % 30000u) + 1u);
      while (used_indices.find(index) != used_indices.end()) {
        index = (index >= 30000) ? 1 : short(index + 1);
      }
      used_indices.insert(index);
      key_indices.emplace(key, index);
    }
  }

  short stable_index(const std::string &key) const
  {
    const auto it = key_indices.find(key);
    return (it != key_indices.end()) ? it->second : 0;
  }

  TreeElement &emit(ListBaseT<TreeElement> &list,
                    TreeElement *parent,
                    const PerfTreeItem &item)
  {
    TreeElement *te = tree_display.add_element<TreeElementLabel>(
        {.lb = &list, .parent = parent, .index = stable_index(item.key), .owner_id = &owner_id},
        item.label.c_str());
    if (item.default_open) {
      TreeStoreElem *tselem = TREESTORE(te);
      if (tselem != nullptr && !tselem->used) {
        tselem->flag &= ~TSE_CLOSED;
      }
    }
    for (const auto &child : item.children) {
      emit(te->subtree, te, *child);
    }
    return *te;
  }
};

const bke::SceneEeveePerformanceNode *find_node_by_label(
    const bke::SceneEeveePerformanceNode &node, const char *label)
{
  if (node.label == label) {
    return &node;
  }
  for (const bke::SceneEeveePerformanceNode &child : node.children) {
    if (const bke::SceneEeveePerformanceNode *hit = find_node_by_label(child, label)) {
      return hit;
    }
  }
  return nullptr;
}

std::string format_sample_progress(const bke::SceneEeveePerformanceSnapshot &snapshot)
{
  if (snapshot.sample_count >= 0xFFFFFFu) {
    return std::to_string(snapshot.sample_index) + "/" + IFACE_("Cont.");
  }
  return std::to_string(std::min(uint64_t(snapshot.sample_index), snapshot.sample_count)) + "/" +
         std::to_string(snapshot.sample_count);
}

/* Strictly single-domain node formatter: GPU rows show ONLY GPU ms (+ %), NEVER CPU ms. */
void append_eevee_gpu_children(PerfTreeItem &parent,
                               const bke::SceneEeveePerformanceNode &node,
                               const std::string &key_prefix,
                               const double total_gpu_ms,
                               const bool sort_by_time,
                               const double sample_divisor,
                               const bool use_average)
{
  std::vector<const bke::SceneEeveePerformanceNode *> children;
  children.reserve(node.children.size());
  for (const auto &c : node.children) {
    if (c.gpu_calls > 0) {
      children.push_back(&c);
    }
  }
  auto pick_gpu = [use_average](const bke::SceneEeveePerformanceNode &n) {
    return (use_average && n.average_gpu_ms > 0.0) ? n.average_gpu_ms : n.gpu_ms;
  };
  if (sort_by_time) {
    std::stable_sort(children.begin(),
                     children.end(),
                     [&](const bke::SceneEeveePerformanceNode *a,
                         const bke::SceneEeveePerformanceNode *b) {
                       return pick_gpu(*a) > pick_gpu(*b);
                     });
  }
  for (const bke::SceneEeveePerformanceNode *child : children) {
    const double raw_val = pick_gpu(*child);
    const double val = raw_val / sample_divisor;
    const char *unit = (sample_divisor > 1.0) ? "ms/s" : "ms";
    std::ostringstream lbl;
    lbl << std::left << std::setw(26) << child->label << "  GPU " << std::right << std::setw(6)
        << fmt_ms(val) << " " << unit;
    if (total_gpu_ms > 0.001) {
      lbl << "  (" << fmt_pct(raw_val, total_gpu_ms) << ")";
    }
    const std::string child_key = key_prefix + "/" + child->id;
    PerfTreeItem &item = parent.add(child_key, lbl.str(), false);
    append_eevee_gpu_children(
        item, *child, key_prefix, total_gpu_ms, sort_by_time, sample_divisor, use_average);
  }
}

void append_cpu_children(PerfTreeItem &parent,
                         const bke::SceneEeveePerformanceNode &node,
                         const std::string &key_prefix,
                         const bool sort_by_time,
                         const double sample_divisor,
                         const bool use_average)
{
  std::vector<const bke::SceneEeveePerformanceNode *> children;
  children.reserve(node.children.size());
  for (const auto &c : node.children) {
    if (c.calls > 0 || c.active) {
      children.push_back(&c);
    }
  }
  auto pick_cpu = [use_average](const bke::SceneEeveePerformanceNode &n) {
    return (use_average && n.average_ms > 0.0) ? n.average_ms : n.current_ms;
  };
  if (sort_by_time) {
    std::stable_sort(children.begin(),
                     children.end(),
                     [&](const bke::SceneEeveePerformanceNode *a,
                         const bke::SceneEeveePerformanceNode *b) {
                       return pick_cpu(*a) > pick_cpu(*b);
                     });
  }
  for (const bke::SceneEeveePerformanceNode *child : children) {
    const double val = pick_cpu(*child) / sample_divisor;
    const char *unit = (sample_divisor > 1.0) ? "ms/s" : "ms";
    std::ostringstream lbl;
    lbl << std::left << std::setw(26) << child->label << "  CPU " << std::right << std::setw(6)
        << fmt_ms(val) << " " << unit;
    const std::string child_key = key_prefix + "/" + child->id;
    PerfTreeItem &item = parent.add(child_key, lbl.str(), false);
    append_cpu_children(item, *child, key_prefix, sort_by_time, sample_divisor, use_average);
  }
}

std::unique_ptr<PerfTreeItem> build_viewport_runtime_item(
    const bke::SceneEeveePerformanceSnapshot &snap,
    const std::string &key_prefix,
    const bool sort_by_time,
    const bool is_nav_hold)
{
  const bke::ViewportFrameTiming &ft = snap.frame_timing;
  const bool has_gpu = ft.has_cross_engine_gpu || snap.has_gpu_timings;
  const double total_gpu = ft.has_cross_engine_gpu ? ft.total_viewport_gpu_ms : snap.total_gpu_ms;
  const double eevee_gpu = (ft.has_cross_engine_gpu && ft.eevee_gpu_ms > 0.0) ? ft.eevee_gpu_ms :
                                                                                snap.total_gpu_ms;

  std::ostringstream title;
  title << IFACE_("Viewport") << " " << snap.resolution_x << "x" << snap.resolution_y << "  |  ";
  if (ft.avg_frame_interval_ms > 0.01) {
    title << IFACE_("Frame") << " " << fmt_ms(ft.avg_frame_interval_ms, 1) << " ms ("
          << fmt_ms(ft.real_fps, 1) << " FPS, P95 " << fmt_ms(ft.p95_frame_interval_ms, 1) << ")";
  }
  else if (has_gpu) {
    title << IFACE_("Frame") << " ~" << fmt_ms(total_gpu, 1) << " ms (GPU)";
  }
  else {
    title << IFACE_("Frame") << " ~" << fmt_ms(snap.total_cpu_ms, 1) << " ms (CPU)";
  }
  title << "  |  ";
  if (ft.has_hand_latency) {
    title << IFACE_("Hand") << " " << fmt_ms(ft.hand_latency_ms, 0) << " ms (Q"
          << ft.in_flight_frames << ")";
  }
  else {
    title << IFACE_("Hand Idle") << " (Q" << ft.in_flight_frames << ")";
  }
  if (!ft.bottleneck.empty()) {
    title << "  |  [" << ft.bottleneck << "]";
  }
  if (is_nav_hold) {
    title << "  [" << IFACE_("Nav Hold") << "]";
  }
  else if (ft.is_navigating) {
    title << "  [" << IFACE_("Nav") << "]";
  }

  auto root = std::make_unique<PerfTreeItem>(key_prefix, title.str(), true);

  /* 1. Input & Operators (CPU) */
  root->add(key_prefix + "/s1-input",
            std::string(IFACE_("1. Input & Operators")) + "  |  CPU " +
                fmt_ms(ft.input_ops_ms) + " ms",
            false);

  /* 2. Scene Update (CPU) */
  const double scene_update_ms = ft.depsgraph_eval_ms + ft.python_handlers_ms;
  PerfTreeItem &s2 = root->add(
      key_prefix + "/s2-scene",
      std::string(IFACE_("2. Scene Update")) + "  |  CPU " + fmt_ms(scene_update_ms) + " ms",
      scene_update_ms >= 2.0);
  s2.add(key_prefix + "/s2-eval",
         std::string(IFACE_("Depsgraph Eval")) + "  |  CPU " + fmt_ms(ft.depsgraph_eval_ms) +
             " ms",
         false);
  {
    std::string cb_label = std::string(IFACE_("Python Handlers")) + "  |  CPU " +
                           fmt_ms(ft.python_handlers_ms) + " ms";
    if (ft.python_handler_count > 0) {
      cb_label += "  (" + std::to_string(ft.python_handler_count) + " " + IFACE_("calls") + ")";
    }
    s2.add(key_prefix + "/s2-addons", cb_label, false);
  }

  /* 3. Draw Sync & Prep (CPU) */
  PerfTreeItem &s3 = root->add(
      key_prefix + "/s3-sync",
      std::string(IFACE_("3. Draw Sync & Prep")) + "  |  CPU " + fmt_ms(snap.draw_sync_ms) + " ms",
      snap.draw_sync_ms >= 4.0);
  if (const bke::SceneEeveePerformanceNode *sync_node = find_node_by_label(snap.root,
                                                                            "Draw.Sync.Shared"))
  {
    append_cpu_children(s3, *sync_node, key_prefix + "/s3", sort_by_time, 1.0, true);
  }

  /* 4. Viewport GPU (GPU-only! ZERO CPU column.) */
  if (has_gpu) {
    PerfTreeItem &s4 = root->add(
        key_prefix + "/s4-gpu",
        std::string(IFACE_("4. Viewport GPU")) + "  |  GPU " + fmt_ms(total_gpu) + " ms  (100%)",
        true);

    std::ostringstream eevee_lbl;
    eevee_lbl << "EEVEE  |  GPU " << fmt_ms(eevee_gpu) << " ms";
    if (total_gpu > 0.001) {
      eevee_lbl << "  (" << fmt_pct(eevee_gpu, total_gpu) << ")";
    }
    PerfTreeItem &eevee_item = s4.add(key_prefix + "/s4-eevee", eevee_lbl.str(), true);
    if (const bke::SceneEeveePerformanceNode *mv = find_node_by_label(snap.root, "MainView")) {
      append_eevee_gpu_children(
          eevee_item, *mv, key_prefix + "/s4-mv", total_gpu, sort_by_time, 1.0, true);
    }

    if (ft.has_cross_engine_gpu) {
      if (ft.overlay_gpu_ms > 0.0001) {
        s4.add(key_prefix + "/s4-overlay",
               std::string(IFACE_("Overlay (Wireframe/Gizmo)")) + "  |  GPU " +
                   fmt_ms(ft.overlay_gpu_ms) + " ms  (" + fmt_pct(ft.overlay_gpu_ms, total_gpu) +
                   ")",
               false);
      }
      if (ft.compositor_gpu_ms > 0.0001) {
        s4.add(key_prefix + "/s4-compositor",
               std::string(IFACE_("Viewport Compositor")) + "  |  GPU " +
                   fmt_ms(ft.compositor_gpu_ms) + " ms  (" +
                   fmt_pct(ft.compositor_gpu_ms, total_gpu) + ")",
               false);
      }
      if (ft.gpencil_gpu_ms > 0.0001) {
        s4.add(key_prefix + "/s4-gpencil",
               std::string(IFACE_("Grease Pencil")) + "  |  GPU " + fmt_ms(ft.gpencil_gpu_ms) +
                   " ms  (" + fmt_pct(ft.gpencil_gpu_ms, total_gpu) + ")",
               false);
      }
    }
  }
  else {
    root->add(key_prefix + "/s4-gpu",
              std::string(IFACE_("4. Viewport GPU")) + "  |  " +
                  IFACE_("N/A (Enable Vulkan GPU Timings)"),
              false);
  }

  /* 5. Other Editors & UI (CPU) */
  root->add(key_prefix + "/s5-ui",
            std::string(IFACE_("5. Other Editors & UI")) + "  |  CPU " +
                fmt_ms(ft.other_ui_cpu_ms) + " ms",
            false);

  /* 6. Vulkan Queue & Present */
  if (ft.has_swapchain_stats) {
    const double wait_ms = ft.fence_wait_ms + ft.acquire_wait_ms;
    PerfTreeItem &s6 = root->add(
        key_prefix + "/s6-queue",
        std::string(IFACE_("6. Vulkan Queue & Present")) + "  |  WAIT " + fmt_ms(wait_ms) +
            " ms  (" + IFACE_("In-Flight") + ": " + std::to_string(ft.in_flight_frames) + "/" +
            std::to_string(ft.swapchain_image_count) + ")",
        wait_ms >= 5.0);
    s6.add(key_prefix + "/s6-fence",
           std::string(IFACE_("Fence Wait")) + "  |  WAIT " + fmt_ms(ft.fence_wait_ms) + " ms",
           false);
    s6.add(key_prefix + "/s6-acquire",
           std::string(IFACE_("Swapchain Acquire")) + "  |  WAIT " + fmt_ms(ft.acquire_wait_ms) +
               " ms",
           false);
    s6.add(key_prefix + "/s6-present",
           std::string(IFACE_("Present Call")) + "  |  CPU " + fmt_ms(ft.present_call_ms) + " ms",
           false);
    if (ft.has_hand_latency) {
      s6.add(key_prefix + "/s6-hand",
             std::string(IFACE_("Input -> GPU Done")) + "  |  LAT " +
                 fmt_ms(ft.hand_latency_ms, 1) + " ms",
             false);
    }
  }

  /* Compact last compile wave summary */
  const gpu::compile_telemetry::EngineCompileSnapshot comp =
      gpu::compile_telemetry::snapshot_engine();
  if (comp.active_pending_count > 0) {
    root->add(key_prefix + "/compile-hint",
              std::string(IFACE_("Compiling")) + ": " +
                  std::to_string(comp.active_pending_count) + " " + IFACE_("queued") + " (" +
                  fmt_ms(comp.active_wave_wall_ms, 0) + " ms)  [" + IFACE_("See Compile tab") +
                  "]",
              false);
  }
  else if (!comp.waves.empty()) {
    const auto &w = comp.waves.front();
    root->add(key_prefix + "/compile-hint",
              std::string(IFACE_("Last Compile")) + ": " + w.primary_label + "  " +
                  fmt_ms(w.wall_ms, 0) + " ms (" + std::to_string(w.event_count) + " " +
                  IFACE_("items") + ")  [" + IFACE_("See Compile tab") + "]",
              false);
  }

  /* Collapsed concise Diagnostics */
  PerfTreeItem &diag = root->add(key_prefix + "/diag", IFACE_("Diagnostics"), false);
  diag.add(key_prefix + "/diag-samples",
           std::string(IFACE_("Samples")) + ": " + format_sample_progress(snap) + " (" +
               snap.status + ")  " + IFACE_("Frame") + " " + std::to_string(snap.frame),
           false);
  if (!snap.pt_backend.empty()) {
    std::string pt = std::string(IFACE_("Path Tracing")) + ": " + snap.pt_backend;
    if (!snap.pt_denoiser.empty()) {
      pt += " | " + snap.pt_denoiser;
    }
    if (!snap.pt_res_scale.empty()) {
      pt += " | " + std::string(IFACE_("Scale")) + " " + snap.pt_res_scale;
    }
    if (snap.pt_spp > 1) {
      pt += " | " + std::to_string(snap.pt_spp) + " SPP";
    }
    diag.add(key_prefix + "/diag-pt", pt, false);
  }
  if (snap.has_gpu_timings) {
    diag.add(key_prefix + "/diag-gpu-mode",
             std::string(IFACE_("GPU Timing Mode")) + ": " +
                 (snap.gpu_timings_strict ? IFACE_("Strict Barriers") :
                                            IFACE_("Async Non-Blocking")),
             false);
  }

  return root;
}

std::unique_ptr<PerfTreeItem> build_final_render_item(
    const bke::SceneEeveePerformanceSnapshotSet &snapshots,
    const bool sort_by_time,
    const bool per_sample)
{
  if (snapshots.final_renders.empty()) {
    return nullptr;
  }
  const bke::EeveeFrameTiming &t = snapshots.final_timing;
  std::string title = IFACE_("Final Render");
  if (t.render_ms >= 0.0) {
    char render_time[32];
    BLI_timecode_string_from_time_simple(render_time, sizeof(render_time), t.render_ms / 1000.0);
    title += std::string("  |  ") + IFACE_("Frame") + " " +
             std::to_string(snapshots.final_frame_number) + "  |  " + IFACE_("RenderTime") + " " +
             render_time;
  }
  auto root = std::make_unique<PerfTreeItem>("final", title, false);

  for (const auto &snap : snapshots.final_renders) {
    const std::string key = "final/" + snap->view_layer_name + "/" +
                            (snap->render_view_name.empty() ? "default" : snap->render_view_name);
    const double div = (per_sample && snap->sample_index > 1) ? double(snap->sample_index) : 1.0;
    const char *unit = (per_sample && snap->sample_index > 1) ? "ms/s" : "ms";

    std::ostringstream lbl;
    lbl << (snap->view_layer_name.empty() ? "ViewLayer" : snap->view_layer_name);
    if (!snap->render_view_name.empty()) {
      lbl << " / " << snap->render_view_name;
    }
    if (snap->has_gpu_timings) {
      lbl << "  |  GPU " << fmt_ms(snap->total_gpu_ms / div) << " " << unit;
    }
    else {
      lbl << "  |  CPU " << fmt_ms(snap->total_cpu_ms / div) << " " << unit;
    }
    lbl << "  (" << format_sample_progress(*snap) << ")";
    PerfTreeItem &layer = root->add(key, lbl.str(), snapshots.final_renders.size() == 1);
    if (snap->has_gpu_timings) {
      append_eevee_gpu_children(layer, snap->root, key, snap->total_gpu_ms, sort_by_time, div, false);
    }
    else {
      append_cpu_children(layer, snap->root, key, sort_by_time, div, false);
    }
  }
  return root;
}

std::vector<std::unique_ptr<PerfTreeItem>> build_compile_tab(const bool /*sort_by_time*/)
{
  std::vector<std::unique_ptr<PerfTreeItem>> items;
  const gpu::compile_telemetry::EngineCompileSnapshot comp =
      gpu::compile_telemetry::snapshot_engine();

  std::ostringstream summary;
  summary << IFACE_("Engine Compile Total") << ": " << fmt_duration(comp.total_compile_ms)
          << "  (" << comp.total_event_count << " " << IFACE_("events") << ", "
          << comp.waves.size() << " " << IFACE_("waves") << ")";
  if (comp.active_pending_count > 0) {
    summary << "  [" << IFACE_("Compiling") << ": " << comp.active_pending_count << " "
            << IFACE_("queued") << ", " << fmt_duration(comp.active_wave_wall_ms) << "]";
  }
  items.push_back(std::make_unique<PerfTreeItem>("compile/summary", summary.str(), true));

  /* By Category (always slowest-first so the real culprit stays on top). */
  auto by_cat = std::make_unique<PerfTreeItem>("compile/categories", IFACE_("By Category"), true);
  struct CatRow {
    int idx;
    double ms;
    int count;
  };
  std::vector<CatRow> rows;
  for (int i = 0; i < gpu::compile_telemetry::kCategoryCount; i++) {
    if (comp.category_counts[i] > 0) {
      rows.push_back({i, comp.category_ms[i], comp.category_counts[i]});
    }
  }
  std::sort(rows.begin(), rows.end(), [](const CatRow &a, const CatRow &b) {
    return a.ms > b.ms;
  });
  if (rows.empty()) {
    by_cat->add("compile/cat-empty",
                IFACE_("No engine shader/pipeline compilation recorded yet."),
                false);
  }
  else {
    for (const CatRow &r : rows) {
      const char *name = gpu::compile_telemetry::category_label(
          gpu::compile_telemetry::CompileCategory(r.idx));
      std::ostringstream lbl;
      lbl << IFACE_(name) << "  |  " << fmt_duration(r.ms) << "  ("
          << fmt_pct(r.ms, comp.total_compile_ms) << ")  x" << r.count;
      by_cat->add("compile/cat-" + std::to_string(r.idx), lbl.str(), false);
    }
  }
  items.push_back(std::move(by_cat));

  /* Compile Waves (recent first; hide < 1 ms noise waves). */
  std::vector<const gpu::compile_telemetry::EngineCompileWave *> visible_waves;
  for (const auto &w : comp.waves) {
    if (w.wall_ms >= 1.0 || w.sum_compile_ms >= 1.0) {
      visible_waves.push_back(&w);
    }
  }
  auto waves_root = std::make_unique<PerfTreeItem>(
      "compile/waves",
      std::string(IFACE_("Compile Waves (Recent First)")) + " (" +
          std::to_string(visible_waves.size()) + ")",
      true);
  for (size_t wi = 0; wi < visible_waves.size(); wi++) {
    const auto &w = *visible_waves[wi];
    const std::string wkey = "compile/wave-" + std::to_string(w.wave_id);
    std::ostringstream wlbl;
    wlbl << IFACE_("Wave") << " #" << w.wave_id << ": " << w.primary_label << "  |  "
         << fmt_duration(w.wall_ms);
    if (w.sum_compile_ms > w.wall_ms * 1.15) {
      wlbl << "  (" << IFACE_("MT Sum") << " " << fmt_duration(w.sum_compile_ms) << ", "
           << w.event_count << " " << IFACE_("items") << ")";
    }
    else {
      wlbl << "  (" << w.event_count << " " << IFACE_("items") << ")";
    }
    PerfTreeItem &witem = waves_root->add(wkey, wlbl.str(), wi == 0);

    for (const auto &ev : w.top_events) {
      std::ostringstream elbl;
      elbl << ev.kind << "  |  " << ev.name << "  |  " << fmt_duration(ev.compile_ms);
      if (ev.is_async) {
        elbl << "  [" << IFACE_("async") << "]";
      }
      witem.add(wkey + "/ev-" + std::to_string(ev.seq), elbl.str(), false);
    }
  }
  items.push_back(std::move(waves_root));

  return items;
}

std::vector<std::unique_ptr<PerfTreeItem>> build_materials_tab(Main *bmain, const bool /*sort_by_time*/)
{
  std::vector<gpu::compile_telemetry::MaterialCompileRecord> mats =
      gpu::compile_telemetry::snapshot_materials();

  std::unordered_set<std::string> seen;
  for (const auto &m : mats) {
    seen.insert(m.raw_id_name);
  }

  /* Merge any compiled materials from bmain that pre-dated history tracking or after Clear. */
  if (bmain != nullptr) {
    for (Material &ma : bmain->materials) {
      const std::string raw_name(ma.id.name);
      if (seen.find(raw_name) != seen.end()) {
        continue;
      }
      bool has_gpu = false;
      bool any_queued = false;
      bool any_failed = false;
      double total_s = 0.0;
      for (LinkData &link : ma.gpumaterial) {
        GPUMaterial *gm = static_cast<GPUMaterial *>(link.data);
        if (!gm) {
          continue;
        }
        has_gpu = true;
        const GPUMaterialStatus st = GPU_material_status(gm);
        if (st == GPU_MAT_QUEUED) {
          any_queued = true;
        }
        else if (st == GPU_MAT_FAILED) {
          any_failed = true;
        }
        total_s = std::max(total_s, GPU_material_compilation_time(gm));
      }
      if (!has_gpu) {
        continue;
      }
      gpu::compile_telemetry::MaterialCompileRecord rec;
      rec.session_uid = ma.id.session_uid;
      rec.raw_id_name = raw_name;
      rec.material_name = (raw_name.size() > 2) ? raw_name.substr(2) : raw_name;
      rec.status = any_queued ? "Queued" : (any_failed ? "Failed" : "Ready");
      rec.total_worker_compile_ms = total_s * 1000.0;
      rec.total_compile_ms = rec.total_worker_compile_ms;
      rec.max_wall_ms = rec.total_worker_compile_ms;
      rec.variant_count = 1;
      mats.push_back(std::move(rec));
    }
  }

  std::sort(mats.begin(), mats.end(), [](const auto &a, const auto &b) {
    if (a.total_compile_ms != b.total_compile_ms) {
      return a.total_compile_ms > b.total_compile_ms;
    }
    return a.material_name < b.material_name;
  });

  int ready_count = 0;
  int queued_count = 0;
  int failed_count = 0;
  double total_ms = 0.0;
  for (const auto &m : mats) {
    total_ms += m.total_compile_ms;
    if (m.status == "Queued") {
      queued_count++;
    }
    else if (m.status == "Failed") {
      failed_count++;
    }
    else {
      ready_count++;
    }
  }

  std::vector<std::unique_ptr<PerfTreeItem>> items;
  std::ostringstream sum;
  sum << IFACE_("Materials") << ": " << ready_count << " " << IFACE_("ready");
  if (queued_count > 0) {
    sum << ", " << queued_count << " " << IFACE_("compiling");
  }
  if (failed_count > 0) {
    sum << ", " << failed_count << " " << IFACE_("failed");
  }
  sum << "  |  " << IFACE_("Total Compile") << ": " << fmt_ms(total_ms, 1) << " ms";
  items.push_back(std::make_unique<PerfTreeItem>("materials/summary", sum.str(), true));

  if (mats.empty()) {
    items.push_back(std::make_unique<PerfTreeItem>(
        "materials/empty", IFACE_("No material shader compilations recorded yet."), false));
    return items;
  }

  for (const auto &m : mats) {
    std::ostringstream lbl;
    lbl << m.material_name << "  |  " << IFACE_("Compile") << " " << fmt_ms(m.total_compile_ms, 1)
        << " ms  (CG " << fmt_ms(m.total_codegen_ms, 1) << " + Shd "
        << fmt_ms(m.total_worker_compile_ms, 1) << " + PSO " << fmt_ms(m.total_pso_ms, 1)
        << ")  |  " << IFACE_("Wall") << " " << fmt_ms(m.max_wall_ms, 0) << " ms  |  "
        << m.variant_count << " " << IFACE_("pass") << "  [" << IFACE_(m.status.c_str()) << "]";
    const std::string mkey = "materials/item-" + m.raw_id_name;
    auto mitem = std::make_unique<PerfTreeItem>(mkey, lbl.str(), false);
    for (size_t pi = 0; pi < m.passes.size(); pi++) {
      const auto &p = m.passes[pi];
      std::ostringstream plbl;
      plbl << p.pass_label << "  |  CG " << fmt_ms(p.codegen_ms, 1) << " + Shd "
           << fmt_ms(p.worker_compile_ms, 1) << " + PSO " << fmt_ms(p.pso_ms, 1) << " ms  |  "
           << IFACE_("Wall") << " " << fmt_ms(p.wall_ms, 0) << " ms  ["
           << IFACE_(p.status.c_str()) << "]";
      if (p.is_cache_hit) {
        plbl << " [" << IFACE_("hit") << "]";
      }
      PerfTreeItem &pitem = mitem->add(mkey + "/p-" + std::to_string(pi), plbl.str(), false);
      if (!p.error.empty()) {
        pitem.add(mkey + "/p-" + std::to_string(pi) + "/err",
                  std::string(IFACE_("Error")) + ": " + p.error,
                  false);
      }
    }
    items.push_back(std::move(mitem));
  }
  return items;
}

}  // namespace

TreeDisplayEeveePerformance::TreeDisplayEeveePerformance(SpaceOutliner &space_outliner)
    : AbstractTreeDisplay(space_outliner)
{
}

ListBaseT<TreeElement> TreeDisplayEeveePerformance::build_tree(const TreeSourceData &source_data)
{
  ListBaseT<TreeElement> tree = {nullptr};
  Scene &scene = *source_data.scene;
  const bool sort_by_time = (scene.eevee.flag & SCE_EEVEE_PERFORMANCE_PROFILER_SORT_BY_TIME) != 0;
  const bool per_sample = (scene.eevee.performance_profiler_viewport_pause & 8) != 0;
  const bool nav_hold = (scene.eevee.performance_profiler_viewport_pause & 16) != 0;

  std::vector<std::unique_ptr<PerfTreeItem>> roots;
  if (space_outliner_.eevee_performance_view == 1) {
    roots = build_compile_tab(sort_by_time);
  }
  else if (space_outliner_.eevee_performance_view == 2) {
    roots = build_materials_tab(source_data.bmain, sort_by_time);
  }
  else {
    const bke::SceneEeveePerformanceRuntime *runtime =
        (scene.runtime != nullptr) ? &scene.runtime->eevee_performance : nullptr;
    const std::shared_ptr<const bke::SceneEeveePerformanceSnapshotSet> snapshots =
        runtime ? runtime->snapshot_for_timeline_frame(scene.r.cfra) : nullptr;
    const std::shared_ptr<const bke::SceneEeveePerformanceSnapshot> nav_snap =
        (runtime && nav_hold) ? runtime->nav_snapshot_get() : nullptr;

    if (nav_snap) {
      roots.push_back(build_viewport_runtime_item(*nav_snap, "vp-nav", sort_by_time, true));
    }
    else if (snapshots && !snapshots->viewport_sources.empty()) {
      std::vector<const bke::SceneEeveePerformanceViewportSource *> ordered;
      for (const auto &s : snapshots->viewport_sources) {
        if (s.latest) {
          ordered.push_back(&s);
        }
      }
      std::sort(ordered.begin(), ordered.end(), [](const auto *a, const auto *b) {
        const bool a_closed = a->closed || a->lifetime.expired();
        const bool b_closed = b->closed || b->lifetime.expired();
        return (a_closed != b_closed) ? !a_closed : a->source_id > b->source_id;
      });
      if (!ordered.empty()) {
        for (const auto *src : ordered) {
          if (src->closed || src->lifetime.expired()) {
            continue;
          }
          roots.push_back(build_viewport_runtime_item(
              *src->latest, "vp-" + std::to_string(src->source_id), sort_by_time, false));
        }
        if (roots.empty()) {
          roots.push_back(build_viewport_runtime_item(
              *ordered.front()->latest,
              "vp-" + std::to_string(ordered.front()->source_id),
              sort_by_time,
              false));
        }
      }
    }

    if (roots.empty()) {
      roots.push_back(std::make_unique<PerfTreeItem>(
          "vp-empty",
          IFACE_("Viewport: Enable Profiler and redraw a 3D Viewport to capture real timings."),
          true));
    }

    if (snapshots) {
      if (auto final_item = build_final_render_item(*snapshots, sort_by_time, per_sample)) {
        roots.push_back(std::move(final_item));
      }
    }
  }

  std::vector<std::string> persistent_keys;
  for (const auto &r : roots) {
    collect_keys(*r, persistent_keys);
  }
  PerformanceTreeBuilder builder{*this, scene.id, std::move(persistent_keys)};
  for (const auto &r : roots) {
    builder.emit(tree, nullptr, *r);
  }
  return tree;
}

}  // namespace blender::ed::outliner
