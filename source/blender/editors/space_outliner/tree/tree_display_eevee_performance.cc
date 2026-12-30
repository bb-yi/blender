/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spoutliner
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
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
  short fixed_index = 0;
  std::vector<std::unique_ptr<PerfTreeItem>> children;

  PerfTreeItem(std::string key,
               std::string label,
               bool default_open = false,
               short fixed_index = 0)
      : key(std::move(key)),
        label(std::move(label)),
        default_open(default_open),
        fixed_index(fixed_index)
  {
  }

  PerfTreeItem &add(std::string child_key,
                    std::string child_label,
                    bool open = false,
                    short child_fixed_index = 0)
  {
    children.push_back(std::make_unique<PerfTreeItem>(
        std::move(child_key), std::move(child_label), open, child_fixed_index));
    return *children.back();
  }
};

void collect_dynamic_keys(const PerfTreeItem &item, std::vector<std::string> &r_keys)
{
  if (item.fixed_index == 0) {
    r_keys.push_back(item.key);
  }
  for (const auto &child : item.children) {
    collect_dynamic_keys(*child, r_keys);
  }
}

struct PerformanceTreeBuilder {
  AbstractTreeDisplay &tree_display;
  ID &owner_id;
  std::unordered_map<std::string, short> key_indices;
  std::unordered_set<short> used_indices;

  PerformanceTreeBuilder(AbstractTreeDisplay &tree_display,
                         ID &owner_id,
                         std::vector<std::string> dynamic_keys,
                         std::unordered_set<short> reserved_indices)
      : tree_display(tree_display), owner_id(owner_id), used_indices(std::move(reserved_indices))
  {
    std::sort(dynamic_keys.begin(), dynamic_keys.end());
    dynamic_keys.erase(std::unique(dynamic_keys.begin(), dynamic_keys.end()), dynamic_keys.end());
    for (const std::string &key : dynamic_keys) {
      short index = short(20000 + (BLI_hash_string(key.c_str()) % 10000u));
      uint32_t attempts = 0;
      while (attempts < 10001u && used_indices.find(index) != used_indices.end()) {
        index = (index >= 30000) ? 20000 : short(index + 1);
        ++attempts;
      }
      if (attempts < 10001u) {
        used_indices.insert(index);
        key_indices.emplace(key, index);
      }
    }
  }

  short stable_index(const PerfTreeItem &item) const
  {
    if (item.fixed_index > 0) {
      return item.fixed_index;
    }
    const auto it = key_indices.find(item.key);
    return (it != key_indices.end()) ? it->second : 0;
  }

  TreeElement &emit(ListBaseT<TreeElement> &list,
                    TreeElement *parent,
                    const PerfTreeItem &item)
  {
    TreeElement *te = tree_display.add_element<TreeElementLabel>(
        {.lb = &list, .parent = parent, .index = stable_index(item), .owner_id = &owner_id},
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

void collect_reserved_indices(const PerfTreeItem &item, std::unordered_set<short> &r_reserved)
{
  if (item.fixed_index > 0) {
    r_reserved.insert(item.fixed_index);
  }
  for (const auto &child : item.children) {
    collect_reserved_indices(*child, r_reserved);
  }
}

/* Fixed, non-overlapping TreeStoreElem ID offsets for each viewport slot (0..7) and sections. */
enum FixedVpOffset : short {
  VP_ROOT = 0,
  VP_S1_INPUT = 1,
  VP_S2_SCENE = 2,
  VP_S2_EVAL = 3,
  VP_S2_ADDONS = 4,
  VP_S3_SYNC = 5,
  VP_S3_ENGINE_SETUP = 10,
  VP_S3_ENGINE_INIT = 11,
  VP_S3_MANAGER_BEGIN = 12,
  VP_S3_ENGINE_BEGIN = 13,
  VP_S3_MODULES_BEGIN = 14,
  VP_S3_OBJECT_ITER = 15,
  VP_S3_DUPLI_EXTRACT = 16,
  VP_S3_DELAYED_EXTRACT = 17,
  VP_S3_EXTRACT_WAIT = 18,
  VP_S3_CURVES_UPDATE = 19,
  VP_S3_ENGINE_END = 20,
  VP_S3_MANAGER_END = 21,
  VP_S4_GPU = 30,
  VP_S4_EEVEE = 31,
  VP_S4_BG = 32,
  VP_S4_VOL_PREPASS = 33,
  VP_S4_DEFERRED = 34,
  VP_S4_DEF_OPAQUE = 35,
  VP_S4_DEF_PREPASS = 36,
  VP_S4_DEF_HIZ = 37,
  VP_S4_DEF_PROBE = 38,
  VP_S4_DEF_SHADOW = 39,
  VP_S4_DEF_GBUF = 40,
  VP_S4_DEF_HWSHADOW = 41,
  VP_S4_DEF_PT = 42,
  VP_S4_PT_SURFACE_EVAL = 43,
  VP_S4_PT_LIGHT_SHADERS = 44,
  VP_S4_PT_CAUSTICS = 45,
  VP_S4_PT_GBUF_UNPACK = 46,
  VP_S4_PT_REGIR = 47,
  VP_S4_PT_NEEAT = 48,
  VP_S4_PT_SHARC_TRAIN = 49,
  VP_S4_PT_SHARC_RESOLVE = 50,
  VP_S4_PT_TRACE = 51,
  VP_S4_PT_RPTE = 52,
  VP_S4_PT_DENOISE_DLSS = 53,
  VP_S4_PT_DENOISE_NRD = 54,
  VP_S4_PT_DENOISE_OIDN3 = 74,
  VP_S4_PT_RESOLVE_COMP = 55,
  VP_S4_PT_COMPOSITE = 56,
  VP_S4_PT_REFRACT_LAYER = 57,
  VP_S4_DEF_RAYTRACE = 58,
  VP_S4_DEF_EVAL_LIGHT = 59,
  VP_S4_DEF_SSS = 60,
  VP_S4_DEF_COMBINE = 61,
  VP_S4_DEF_SHADOW_FILTER = 62,
  VP_S4_DEF_NPR = 63,
  VP_S4_DEF_REFRACT = 64,
  VP_S4_VOL_COMPUTE = 65,
  VP_S4_VOL_RESOLVE = 66,
  VP_S4_AO = 67,
  VP_S4_FORWARD = 68,
  VP_S4_DOF = 69,
  VP_S4_MOTION_BLUR = 70,
  VP_S4_FILM_ACCUM = 71,
  VP_S4_POST_DLSS_SR = 72,
  VP_S4_POST_DLSS5 = 73,
  VP_S4_OVERLAY = 80,
  VP_S4_COMPOSITOR = 81,
  VP_S4_GPENCIL = 82,
  VP_S5_UI = 90,
  VP_S6_QUEUE = 95,
  VP_S6_FENCE = 96,
  VP_S6_ACQUIRE = 97,
  VP_S6_PRESENT = 98,
  VP_S6_HAND = 99,
  VP_COMPILE_HINT = 105,
  VP_DIAG = 110,
  VP_DIAG_SAMPLES = 111,
  VP_DIAG_PT = 112,
  VP_DIAG_GPU_MODE = 113,
};

constexpr short vp_fixed_id(const int slot_index, const FixedVpOffset offset)
{
  return short(100 + slot_index * 1000 + int(offset));
}

constexpr short fr_fixed_id(const int layer_index, const FixedVpOffset offset)
{
  return (layer_index >= 0 && layer_index < 50) ?
             short(12000 + layer_index * 150 + int(offset)) :
             short(0);
}

constexpr short kFinalRenderRootId = 9000;
constexpr short kFinalRenderEmptyId = 9001;
constexpr short kCompileSummaryId = 10001;
constexpr short kCompileCategoriesId = 10002;
constexpr short kCompileCatEmptyId = 10003;
constexpr short kCompileWavesId = 10010;
constexpr short kMaterialsSummaryId = 11001;
constexpr short kMaterialsEmptyId = 11002;

struct StageSpec {
  const char *label;
  const char *alt_label;
  FixedVpOffset offset;
};

const bke::SceneEeveePerformanceNode *find_child_matching(
    const bke::SceneEeveePerformanceNode *parent, const char *label, const char *alt_label = nullptr)
{
  if (parent == nullptr) {
    return nullptr;
  }
  for (const auto &c : parent->children) {
    if (c.label == label || (alt_label != nullptr && c.label == alt_label)) {
      return &c;
    }
  }
  return nullptr;
}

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

std::string fmt_gpu_row_label(const char *display_label,
                              const bke::SceneEeveePerformanceNode *node,
                              const double total_gpu_ms,
                              const bool has_gpu_data,
                              const double sample_divisor = 1.0,
                              const bool use_average = true)
{
  std::ostringstream lbl;
  lbl << std::left << std::setw(26) << display_label << "  GPU ";
  if (!has_gpu_data || node == nullptr || node->gpu_calls <= 0) {
    lbl << "    --";
    return lbl.str();
  }
  const double raw_val = (use_average && node->average_gpu_ms > 0.0) ? node->average_gpu_ms :
                                                                       node->gpu_ms;
  const double val = raw_val / sample_divisor;
  const char *unit = (sample_divisor > 1.0) ? "ms/s" : "ms";
  lbl << std::right << std::setw(6) << fmt_ms(val) << " " << unit;
  if (total_gpu_ms > 0.001) {
    lbl << "  (" << fmt_pct(raw_val, total_gpu_ms) << ")";
  }
  return lbl.str();
}

std::string fmt_cpu_row_label(const char *display_label,
                              const bke::SceneEeveePerformanceNode *node,
                              const bool has_data,
                              const double sample_divisor = 1.0,
                              const bool use_average = true)
{
  std::ostringstream lbl;
  lbl << std::left << std::setw(26) << display_label << "  CPU ";
  if (!has_data || node == nullptr || (node->calls <= 0 && !node->active)) {
    lbl << "    --";
    return lbl.str();
  }
  const double raw_val = (use_average && node->average_ms > 0.0) ? node->average_ms :
                                                                   node->current_ms;
  const double val = raw_val / sample_divisor;
  const char *unit = (sample_divisor > 1.0) ? "ms/s" : "ms";
  lbl << std::right << std::setw(6) << fmt_ms(val) << " " << unit;
  return lbl.str();
}

bool node_has_gpu_descendant(const bke::SceneEeveePerformanceNode &node)
{
  if (node.gpu_calls > 0) {
    return true;
  }
  for (const auto &c : node.children) {
    if (node_has_gpu_descendant(c)) {
      return true;
    }
  }
  return false;
}

void sort_children_with_placeholders(std::vector<std::unique_ptr<PerfTreeItem>> &children,
                                     const std::vector<double> &sort_keys,
                                     const bool sort_by_time)
{
  if (!sort_by_time || children.size() != sort_keys.size() || children.size() <= 1) {
    return;
  }
  std::vector<size_t> order(children.size());
  for (size_t i = 0; i < order.size(); i++) {
    order[i] = i;
  }
  std::stable_sort(order.begin(), order.end(), [&](const size_t a, const size_t b) {
    return sort_keys[a] > sort_keys[b];
  });
  std::vector<std::unique_ptr<PerfTreeItem>> sorted;
  sorted.reserve(children.size());
  for (const size_t idx : order) {
    sorted.push_back(std::move(children[idx]));
  }
  children = std::move(sorted);
}

/* Strictly single-domain node formatter: GPU rows show ONLY GPU ms (+ %), NEVER CPU ms.
 * Transparently descends through CPU-only wrapper nodes (e.g. SampleWork) so nested GPU scopes
 * are never pruned. */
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
  std::function<void(const bke::SceneEeveePerformanceNode &)> collect =
      [&](const bke::SceneEeveePerformanceNode &cur) {
        for (const auto &c : cur.children) {
          if (c.gpu_calls > 0) {
            children.push_back(&c);
          }
          else if (node_has_gpu_descendant(c)) {
            collect(c);
          }
        }
      };
  collect(node);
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

void build_eevee_main_view_gpu_subtree(PerfTreeItem &eevee_item,
                                       const bke::SceneEeveePerformanceNode *mv,
                                       const std::string &key_prefix,
                                       const double total_gpu,
                                       const bool has_gpu,
                                       const bool sort_by_time,
                                       const double sample_divisor,
                                       const bool use_average,
                                       const std::function<short(FixedVpOffset)> &id_fn)
{
  auto gpu_sort_val = [&](const bke::SceneEeveePerformanceNode *n) -> double {
    if (!has_gpu || n == nullptr || n->gpu_calls <= 0) {
      return -1.0;
    }
    return (use_average && n->average_gpu_ms > 0.0) ? n->average_gpu_ms : n->gpu_ms;
  };

  auto append_extra_gpu_children = [&](PerfTreeItem &parent_item,
                                       const bke::SceneEeveePerformanceNode *parent_node,
                                       const std::unordered_set<std::string> &known_labels,
                                       const std::string &extra_prefix,
                                       std::vector<double> &sort_keys) {
    if (!has_gpu || parent_node == nullptr) {
      return;
    }
    for (const auto &c : parent_node->children) {
      if (c.gpu_calls > 0 && known_labels.find(c.label) == known_labels.end()) {
        const double raw_val = (use_average && c.average_gpu_ms > 0.0) ? c.average_gpu_ms :
                                                                         c.gpu_ms;
        parent_item.add(extra_prefix + "/" + c.label,
                        fmt_gpu_row_label(
                            c.label.c_str(), &c, total_gpu, true, sample_divisor, use_average),
                        false,
                        0);
        sort_keys.push_back(raw_val);
      }
    }
  };

  auto build_pt_children = [&](PerfTreeItem &pt_item,
                               const bke::SceneEeveePerformanceNode *pt_node) {
    static constexpr std::array<StageSpec, 16> kPtChildren = {{
        {"PT.SurfaceEval", nullptr, VP_S4_PT_SURFACE_EVAL},
        {"PT.LightShaders", nullptr, VP_S4_PT_LIGHT_SHADERS},
        {"PT.Caustics", nullptr, VP_S4_PT_CAUSTICS},
        {"PT.GBufferUnpack", nullptr, VP_S4_PT_GBUF_UNPACK},
        {"PT.ReGIR", nullptr, VP_S4_PT_REGIR},
        {"PT.NEEAT", nullptr, VP_S4_PT_NEEAT},
        {"PT.SHaRC.Train", nullptr, VP_S4_PT_SHARC_TRAIN},
        {"PT.SHaRC.Resolve", nullptr, VP_S4_PT_SHARC_RESOLVE},
        {"PT.Trace", nullptr, VP_S4_PT_TRACE},
        {"PT.RPTE", nullptr, VP_S4_PT_RPTE},
        {"PT.Denoise.DLSS_RR", nullptr, VP_S4_PT_DENOISE_DLSS},
        {"PT.Denoise.NRD", nullptr, VP_S4_PT_DENOISE_NRD},
        {"PT.Denoise.OIDN3", nullptr, VP_S4_PT_DENOISE_OIDN3},
        {"PT.ResolveComponents", nullptr, VP_S4_PT_RESOLVE_COMP},
        {"PT.Composite", nullptr, VP_S4_PT_COMPOSITE},
        {"PT.RefractionLayer", nullptr, VP_S4_PT_REFRACT_LAYER},
    }};
    std::unordered_set<std::string> known_pt;
    std::vector<double> sort_keys;
    for (const StageSpec &spec : kPtChildren) {
      known_pt.insert(spec.label);
      const auto *n = find_child_matching(pt_node, spec.label, spec.alt_label);
      pt_item.add(
          key_prefix + "/s4-pt/" + spec.label,
          fmt_gpu_row_label(spec.label, n, total_gpu, has_gpu, sample_divisor, use_average),
          false,
          id_fn(spec.offset));
      sort_keys.push_back(gpu_sort_val(n));
    }
    append_extra_gpu_children(pt_item, pt_node, known_pt, key_prefix + "/s4-pt/dyn", sort_keys);
    sort_children_with_placeholders(pt_item.children, sort_keys, sort_by_time);
  };

  const bke::SceneEeveePerformanceNode *def_node = find_child_matching(mv, "Deferred");
  const bke::SceneEeveePerformanceNode *opq_node =
      find_child_matching(def_node, "Deferred.Opaque");
  const bke::SceneEeveePerformanceNode *ref_node =
      find_child_matching(def_node, "Deferred.Refract");

  std::unordered_set<std::string> known_mv = {
      "Background",
      "Volume.Prepass",
      "Deferred",
      "Volume.Compute",
      "Volume.Resolve",
      "AmbientOcclusion",
      "Forward",
      "DepthOfField",
      "MotionBlur",
      "Film.Accumulate",
      "Post.DLSS_SR",
      "Post.DLSS5",
  };
  std::vector<double> mv_sort_keys;
  auto add_mv_leaf = [&](const char *label, const FixedVpOffset off) {
    const auto *n = find_child_matching(mv, label);
    eevee_item.add(key_prefix + "/s4-mv/" + label,
                   fmt_gpu_row_label(label, n, total_gpu, has_gpu, sample_divisor, use_average),
                   false,
                   id_fn(off));
    mv_sort_keys.push_back(gpu_sort_val(n));
  };

  add_mv_leaf("Background", VP_S4_BG);
  add_mv_leaf("Volume.Prepass", VP_S4_VOL_PREPASS);

  PerfTreeItem &def_item = eevee_item.add(
      key_prefix + "/s4-mv/Deferred",
      fmt_gpu_row_label("Deferred", def_node, total_gpu, has_gpu, sample_divisor, use_average),
      false,
      id_fn(VP_S4_DEFERRED));
  mv_sort_keys.push_back(gpu_sort_val(def_node));
  {
    std::vector<double> def_sort_keys;
    PerfTreeItem &opq_item = def_item.add(
        key_prefix + "/s4-def/Deferred.Opaque",
        fmt_gpu_row_label(
            "Deferred.Opaque", opq_node, total_gpu, has_gpu, sample_divisor, use_average),
        false,
        id_fn(VP_S4_DEF_OPAQUE));
    def_sort_keys.push_back(gpu_sort_val(opq_node));
    {
      static constexpr std::array<StageSpec, 6> kOpqBefore = {{
          {"Deferred.Prepass", nullptr, VP_S4_DEF_PREPASS},
          {"Deferred.HiZUpdate", nullptr, VP_S4_DEF_HIZ},
          {"Deferred.ProbeSetup", nullptr, VP_S4_DEF_PROBE},
          {"Deferred.ShadowSetup", nullptr, VP_S4_DEF_SHADOW},
          {"Deferred.GBufferPass", nullptr, VP_S4_DEF_GBUF},
          {"Deferred.HardwareShadows", nullptr, VP_S4_DEF_HWSHADOW},
      }};
      static constexpr std::array<StageSpec, 6> kOpqAfter = {{
          {"Deferred.Raytrace", nullptr, VP_S4_DEF_RAYTRACE},
          {"Deferred.EvalLight", nullptr, VP_S4_DEF_EVAL_LIGHT},
          {"Deferred.Subsurface", nullptr, VP_S4_DEF_SSS},
          {"Deferred.Combine", nullptr, VP_S4_DEF_COMBINE},
          {"Deferred.ShadowFilter", nullptr, VP_S4_DEF_SHADOW_FILTER},
          {"Deferred.NPR", nullptr, VP_S4_DEF_NPR},
      }};
      std::unordered_set<std::string> known_opq = {
          "Deferred.PathTracing",
          "Deferred.PathTracing: Opaque",
      };
      std::vector<double> opq_sort_keys;
      for (const StageSpec &spec : kOpqBefore) {
        known_opq.insert(spec.label);
        const auto *n = find_child_matching(opq_node, spec.label, spec.alt_label);
        opq_item.add(
            key_prefix + "/s4-opq/" + spec.label,
            fmt_gpu_row_label(spec.label, n, total_gpu, has_gpu, sample_divisor, use_average),
            false,
            id_fn(spec.offset));
        opq_sort_keys.push_back(gpu_sort_val(n));
      }
      const auto *pt_node = find_child_matching(
          opq_node, "Deferred.PathTracing", "Deferred.PathTracing: Opaque");
      PerfTreeItem &pt_item = opq_item.add(
          key_prefix + "/s4-opq/Deferred.PathTracing",
          fmt_gpu_row_label(
              "Deferred.PathTracing", pt_node, total_gpu, has_gpu, sample_divisor, use_average),
          false,
          id_fn(VP_S4_DEF_PT));
      opq_sort_keys.push_back(gpu_sort_val(pt_node));
      build_pt_children(pt_item, pt_node);

      for (const StageSpec &spec : kOpqAfter) {
        known_opq.insert(spec.label);
        const auto *n = find_child_matching(opq_node, spec.label, spec.alt_label);
        opq_item.add(
            key_prefix + "/s4-opq/" + spec.label,
            fmt_gpu_row_label(spec.label, n, total_gpu, has_gpu, sample_divisor, use_average),
            false,
            id_fn(spec.offset));
        opq_sort_keys.push_back(gpu_sort_val(n));
      }
      append_extra_gpu_children(
          opq_item, opq_node, known_opq, key_prefix + "/s4-opq/dyn", opq_sort_keys);
      sort_children_with_placeholders(opq_item.children, opq_sort_keys, sort_by_time);
    }

    PerfTreeItem &ref_item = def_item.add(
        key_prefix + "/s4-def/Deferred.Refract",
        fmt_gpu_row_label(
            "Deferred.Refract", ref_node, total_gpu, has_gpu, sample_divisor, use_average),
        false,
        id_fn(VP_S4_DEF_REFRACT));
    def_sort_keys.push_back(gpu_sort_val(ref_node));
    if (ref_node != nullptr) {
      std::vector<double> ref_sort_keys;
      append_extra_gpu_children(
          ref_item, ref_node, {}, key_prefix + "/s4-ref/dyn", ref_sort_keys);
      sort_children_with_placeholders(ref_item.children, ref_sort_keys, sort_by_time);
    }

    std::unordered_set<std::string> known_def = {"Deferred.Opaque", "Deferred.Refract"};
    append_extra_gpu_children(
        def_item, def_node, known_def, key_prefix + "/s4-def/dyn", def_sort_keys);
    sort_children_with_placeholders(def_item.children, def_sort_keys, sort_by_time);
  }

  add_mv_leaf("Volume.Compute", VP_S4_VOL_COMPUTE);
  add_mv_leaf("Volume.Resolve", VP_S4_VOL_RESOLVE);
  add_mv_leaf("AmbientOcclusion", VP_S4_AO);
  add_mv_leaf("Forward", VP_S4_FORWARD);
  add_mv_leaf("DepthOfField", VP_S4_DOF);
  add_mv_leaf("MotionBlur", VP_S4_MOTION_BLUR);
  add_mv_leaf("Film.Accumulate", VP_S4_FILM_ACCUM);
  add_mv_leaf("Post.DLSS_SR", VP_S4_POST_DLSS_SR);
  add_mv_leaf("Post.DLSS5", VP_S4_POST_DLSS5);
  append_extra_gpu_children(eevee_item, mv, known_mv, key_prefix + "/s4-mv/dyn", mv_sort_keys);
  sort_children_with_placeholders(eevee_item.children, mv_sort_keys, sort_by_time);
}

void add_compile_hint_row(PerfTreeItem &root,
                          const std::string &key_prefix,
                          const short fixed_id)
{
  const gpu::compile_telemetry::EngineCompileSnapshot comp =
      gpu::compile_telemetry::snapshot_engine();
  if (comp.active_pending_count > 0) {
    root.add(key_prefix + "/compile-hint",
             std::string(IFACE_("Compiling")) + ": " +
                 std::to_string(comp.active_pending_count) + " " + IFACE_("queued") + " (" +
                 fmt_ms(comp.active_wave_wall_ms, 0) + " ms)  [" + IFACE_("See Compile tab") +
                 "]",
             false,
             fixed_id);
  }
  else if (!comp.waves.empty()) {
    const auto &w = comp.waves.front();
    root.add(key_prefix + "/compile-hint",
             std::string(IFACE_("Last Compile")) + ": " + w.primary_label + "  " +
                 fmt_ms(w.wall_ms, 0) + " ms (" + std::to_string(w.event_count) + " " +
                 IFACE_("items") + ")  [" + IFACE_("See Compile tab") + "]",
             false,
             fixed_id);
  }
  else {
    root.add(key_prefix + "/compile-hint",
             std::string(IFACE_("Last Compile")) + ": --  [" + IFACE_("See Compile tab") + "]",
             false,
             fixed_id);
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
    const bke::SceneEeveePerformanceSnapshot *snap,
    const int slot_index,
    const bool sort_by_time,
    const bool is_nav_hold)
{
  const std::string key_prefix = "vp-" + std::to_string(slot_index);
  const bool has_snap = (snap != nullptr);
  const bke::ViewportFrameTiming empty_ft{};
  const bke::ViewportFrameTiming &ft = has_snap ? snap->frame_timing : empty_ft;
  const bool has_gpu = has_snap && (ft.has_cross_engine_gpu || snap->has_gpu_timings);
  const double total_gpu = !has_snap ? 0.0 :
                           (ft.has_cross_engine_gpu ? ft.total_viewport_gpu_ms :
                                                      snap->total_gpu_ms);
  const double eevee_gpu = !has_snap ? 0.0 :
                           ((ft.has_cross_engine_gpu && ft.eevee_gpu_ms > 0.0) ? ft.eevee_gpu_ms :
                                                                                 snap->total_gpu_ms);

  std::ostringstream title;
  if (!has_snap) {
    title << IFACE_("Viewport") << " --  |  " << IFACE_("Samples") << " --  |  "
          << IFACE_("Frame") << " --  |  " << IFACE_("Hand") << " --  |  [" << IFACE_("Inactive")
          << "]";
  }
  else {
    title << IFACE_("Viewport") << " " << snap->resolution_x << "x" << snap->resolution_y
          << "  |  " << IFACE_("Samples") << " " << format_sample_progress(*snap) << "  |  ";
    if (ft.avg_frame_interval_ms > 0.01) {
      title << IFACE_("Frame") << " " << fmt_ms(ft.avg_frame_interval_ms, 1) << " ms ("
            << fmt_ms(ft.real_fps, 1) << " FPS, P95 " << fmt_ms(ft.p95_frame_interval_ms, 1)
            << ")";
    }
    else if (has_gpu) {
      title << IFACE_("Frame") << " ~" << fmt_ms(total_gpu, 1) << " ms (GPU)";
    }
    else {
      title << IFACE_("Frame") << " ~" << fmt_ms(snap->total_cpu_ms, 1) << " ms (CPU)";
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
  }

  auto root = std::make_unique<PerfTreeItem>(
      key_prefix, title.str(), true, vp_fixed_id(slot_index, VP_ROOT));

  /* 1. Input & Operators (CPU) */
  root->add(key_prefix + "/s1-input",
            std::string(IFACE_("1. Input & Operators")) + "  |  CPU " +
                (has_snap ? (fmt_ms(ft.input_ops_ms) + " ms") : "--"),
            false,
            vp_fixed_id(slot_index, VP_S1_INPUT));

  /* 2. Scene Update (CPU) — constant default_open=false so user toggle state never flips. */
  const double scene_update_ms = ft.depsgraph_eval_ms + ft.python_handlers_ms;
  PerfTreeItem &s2 = root->add(
      key_prefix + "/s2-scene",
      std::string(IFACE_("2. Scene Update")) + "  |  CPU " +
          (has_snap ? (fmt_ms(scene_update_ms) + " ms") : "--"),
      false,
      vp_fixed_id(slot_index, VP_S2_SCENE));
  s2.add(key_prefix + "/s2-eval",
         std::string(IFACE_("Depsgraph Eval")) + "  |  CPU " +
             (has_snap ? (fmt_ms(ft.depsgraph_eval_ms) + " ms") : "--"),
         false,
         vp_fixed_id(slot_index, VP_S2_EVAL));
  {
    std::string cb_label = std::string(IFACE_("Python Handlers")) + "  |  CPU " +
                           (has_snap ? (fmt_ms(ft.python_handlers_ms) + " ms") : "--");
    if (has_snap && ft.python_handler_count > 0) {
      cb_label += "  (" + std::to_string(ft.python_handler_count) + " " + IFACE_("calls") + ")";
    }
    s2.add(key_prefix + "/s2-addons", cb_label, false, vp_fixed_id(slot_index, VP_S2_ADDONS));
  }

  /* 3. Draw Sync & Prep (CPU) — fixed canonical child rows. */
  PerfTreeItem &s3 = root->add(
      key_prefix + "/s3-sync",
      std::string(IFACE_("3. Draw Sync & Prep")) + "  |  CPU " +
          (has_snap ? (fmt_ms(snap->draw_sync_ms) + " ms") : "--"),
      false,
      vp_fixed_id(slot_index, VP_S3_SYNC));
  const bke::SceneEeveePerformanceNode *sync_node =
      has_snap ? find_node_by_label(snap->root, "Draw.Sync.Shared") : nullptr;
  {
    static constexpr std::array<StageSpec, 12> kSyncChildren = {{
        {"Draw.Sync.EngineSetup", nullptr, VP_S3_ENGINE_SETUP},
        {"Draw.Sync.EngineInit", nullptr, VP_S3_ENGINE_INIT},
        {"Draw.Sync.ManagerBegin", nullptr, VP_S3_MANAGER_BEGIN},
        {"Draw.Sync.EngineBegin", nullptr, VP_S3_ENGINE_BEGIN},
        {"Draw.Sync.ModulesBegin", nullptr, VP_S3_MODULES_BEGIN},
        {"Draw.Sync.ObjectIteration", nullptr, VP_S3_OBJECT_ITER},
        {"Draw.Sync.DupliExtraction", nullptr, VP_S3_DUPLI_EXTRACT},
        {"Draw.Sync.DelayedExtraction", nullptr, VP_S3_DELAYED_EXTRACT},
        {"Draw.Sync.ExtractionWait", nullptr, VP_S3_EXTRACT_WAIT},
        {"Draw.Sync.CurvesUpdate", nullptr, VP_S3_CURVES_UPDATE},
        {"Draw.Sync.EngineEnd", nullptr, VP_S3_ENGINE_END},
        {"Draw.Sync.ManagerEnd", nullptr, VP_S3_MANAGER_END},
    }};
    std::unordered_set<std::string> known_sync;
    std::vector<double> sort_keys;
    for (const StageSpec &spec : kSyncChildren) {
      known_sync.insert(spec.label);
      const auto *n = find_child_matching(sync_node, spec.label, spec.alt_label);
      const bool active = has_snap && n != nullptr && (n->calls > 0 || n->active);
      const double v = active ? ((n->average_ms > 0.0) ? n->average_ms : n->current_ms) : -1.0;
      s3.add(key_prefix + "/s3/" + spec.label,
             fmt_cpu_row_label(spec.label, n, has_snap),
             false,
             vp_fixed_id(slot_index, spec.offset));
      sort_keys.push_back(v);
    }
    if (sync_node != nullptr) {
      for (const auto &c : sync_node->children) {
        if ((c.calls > 0 || c.active) && known_sync.find(c.label) == known_sync.end()) {
          const double v = (c.average_ms > 0.0) ? c.average_ms : c.current_ms;
          s3.add(key_prefix + "/s3/dyn/" + c.label,
                 fmt_cpu_row_label(c.label.c_str(), &c, true),
                 false,
                 0);
          sort_keys.push_back(v);
        }
      }
    }
    sort_children_with_placeholders(s3.children, sort_keys, sort_by_time);
  }

  /* 4. Viewport GPU (GPU-only! ZERO CPU column.) */
  PerfTreeItem &s4 = root->add(
      key_prefix + "/s4-gpu",
      std::string(IFACE_("4. Viewport GPU")) + "  |  GPU " +
          (has_gpu ? (fmt_ms(total_gpu) + " ms  (100%)") : "--"),
      true,
      vp_fixed_id(slot_index, VP_S4_GPU));

  std::ostringstream eevee_lbl;
  eevee_lbl << "EEVEE  |  GPU ";
  if (has_gpu) {
    eevee_lbl << fmt_ms(eevee_gpu) << " ms";
    if (total_gpu > 0.001) {
      eevee_lbl << "  (" << fmt_pct(eevee_gpu, total_gpu) << ")";
    }
  }
  else {
    eevee_lbl << "--";
  }
  PerfTreeItem &eevee_item = s4.add(
      key_prefix + "/s4-eevee", eevee_lbl.str(), true, vp_fixed_id(slot_index, VP_S4_EEVEE));

  const bke::SceneEeveePerformanceNode *mv =
      has_snap ? find_node_by_label(snap->root, "MainView") : nullptr;
  build_eevee_main_view_gpu_subtree(
      eevee_item,
      mv,
      key_prefix,
      total_gpu,
      has_gpu,
      sort_by_time,
      1.0,
      true,
      [slot_index](const FixedVpOffset off) { return vp_fixed_id(slot_index, off); });

  /* Fixed cross-engine GPU rows (always visible with -- when absent). */
  auto add_cross_gpu_row = [&](const char *label,
                               const FixedVpOffset off,
                               const double ms) {
    const bool valid = has_snap && ft.has_cross_engine_gpu && ms > 0.0001;
    std::string text = std::string(IFACE_(label)) + "  |  GPU ";
    if (valid) {
      text += fmt_ms(ms) + " ms  (" + fmt_pct(ms, total_gpu) + ")";
    }
    else {
      text += "--";
    }
    s4.add(key_prefix + "/s4-cross-" + std::to_string(int(off)),
           text,
           false,
           vp_fixed_id(slot_index, off));
  };
  add_cross_gpu_row("Overlay (Wireframe/Gizmo)", VP_S4_OVERLAY, ft.overlay_gpu_ms);
  add_cross_gpu_row("Viewport Compositor", VP_S4_COMPOSITOR, ft.compositor_gpu_ms);
  add_cross_gpu_row("Grease Pencil", VP_S4_GPENCIL, ft.gpencil_gpu_ms);

  /* 5. Other Editors & UI (CPU) */
  root->add(key_prefix + "/s5-ui",
            std::string(IFACE_("5. Other Editors & UI")) + "  |  CPU " +
                (has_snap ? (fmt_ms(ft.other_ui_cpu_ms) + " ms") : "--"),
            false,
            vp_fixed_id(slot_index, VP_S5_UI));

  /* 6. Vulkan Queue & Present (always present, default_open=false). */
  const bool has_sw = has_snap && ft.has_swapchain_stats;
  const double wait_ms = ft.fence_wait_ms + ft.acquire_wait_ms;
  std::string s6_lbl = std::string(IFACE_("6. Vulkan Queue & Present")) + "  |  WAIT ";
  if (has_sw) {
    s6_lbl += fmt_ms(wait_ms) + " ms  (" + IFACE_("In-Flight") + ": " +
              std::to_string(ft.in_flight_frames) + "/" +
              std::to_string(ft.swapchain_image_count) + ")";
  }
  else {
    s6_lbl += "--";
  }
  PerfTreeItem &s6 = root->add(
      key_prefix + "/s6-queue", s6_lbl, false, vp_fixed_id(slot_index, VP_S6_QUEUE));
  s6.add(key_prefix + "/s6-fence",
         std::string(IFACE_("Fence Wait")) + "  |  WAIT " +
             (has_sw ? (fmt_ms(ft.fence_wait_ms) + " ms") : "--"),
         false,
         vp_fixed_id(slot_index, VP_S6_FENCE));
  s6.add(key_prefix + "/s6-acquire",
         std::string(IFACE_("Swapchain Acquire")) + "  |  WAIT " +
             (has_sw ? (fmt_ms(ft.acquire_wait_ms) + " ms") : "--"),
         false,
         vp_fixed_id(slot_index, VP_S6_ACQUIRE));
  s6.add(key_prefix + "/s6-present",
         std::string(IFACE_("Present Call")) + "  |  CPU " +
             (has_sw ? (fmt_ms(ft.present_call_ms) + " ms") : "--"),
         false,
         vp_fixed_id(slot_index, VP_S6_PRESENT));
  s6.add(key_prefix + "/s6-hand",
         std::string(IFACE_("Input -> GPU Done")) + "  |  LAT " +
             ((has_sw && ft.has_hand_latency) ? (fmt_ms(ft.hand_latency_ms, 1) + " ms") : "--"),
         false,
         vp_fixed_id(slot_index, VP_S6_HAND));

  /* Compact last compile wave summary (always present on fixed ID). */
  add_compile_hint_row(*root, key_prefix, vp_fixed_id(slot_index, VP_COMPILE_HINT));

  /* Collapsed fixed Diagnostics */
  PerfTreeItem &diag = root->add(
      key_prefix + "/diag", IFACE_("Diagnostics"), false, vp_fixed_id(slot_index, VP_DIAG));
  diag.add(key_prefix + "/diag-samples",
           has_snap ? (std::string(IFACE_("Samples")) + ": " + format_sample_progress(*snap) +
                       " (" + snap->status + ")  " + IFACE_("Frame") + " " +
                       std::to_string(snap->frame)) :
                      (std::string(IFACE_("Samples")) + ": --"),
           false,
           vp_fixed_id(slot_index, VP_DIAG_SAMPLES));
  {
    std::string pt = std::string(IFACE_("Path Tracing")) + ": --";
    if (has_snap && !snap->pt_backend.empty()) {
      pt = std::string(IFACE_("Path Tracing")) + ": " + snap->pt_backend;
      if (!snap->pt_denoiser.empty()) {
        pt += " | " + snap->pt_denoiser;
      }
      if (!snap->pt_res_scale.empty()) {
        pt += " | " + std::string(IFACE_("Scale")) + " " + snap->pt_res_scale;
      }
      if (snap->pt_spp > 1) {
        pt += " | " + std::to_string(snap->pt_spp) + " SPP";
      }
    }
    diag.add(key_prefix + "/diag-pt", pt, false, vp_fixed_id(slot_index, VP_DIAG_PT));
  }
  diag.add(key_prefix + "/diag-gpu-mode",
           (has_snap && snap->has_gpu_timings) ?
               (std::string(IFACE_("GPU Timing Mode")) + ": " +
                (snap->gpu_timings_strict ? IFACE_("Strict Barriers") :
                                            IFACE_("Async Non-Blocking"))) :
               (std::string(IFACE_("GPU Timing Mode")) + ": --"),
           false,
           vp_fixed_id(slot_index, VP_DIAG_GPU_MODE));

  return root;
}

std::unique_ptr<PerfTreeItem> build_final_render_item(
    const bke::SceneEeveePerformanceSnapshotSet *snapshots,
    const bool sort_by_time,
    const bool per_sample)
{
  if (snapshots == nullptr || snapshots->final_renders.empty()) {
    auto root = std::make_unique<PerfTreeItem>(
        "final", std::string(IFACE_("Final Render")) + "  |  --", false, kFinalRenderRootId);
    root->add("final/empty",
              IFACE_("No final render captured yet."),
              false,
              kFinalRenderEmptyId);
    return root;
  }
  const bke::EeveeFrameTiming &t = snapshots->final_timing;
  std::string title = IFACE_("Final Render");
  if (t.render_ms >= 0.0) {
    char render_time[32];
    BLI_timecode_string_from_time_simple(render_time, sizeof(render_time), t.render_ms / 1000.0);
    title += std::string("  |  ") + IFACE_("Frame") + " " +
             std::to_string(snapshots->final_frame_number) + "  |  " + IFACE_("RenderTime") + " " +
             render_time;
  }
  auto root = std::make_unique<PerfTreeItem>("final", title, true, kFinalRenderRootId);

  int layer_index = 0;
  for (const auto &snap : snapshots->final_renders) {
    const std::string key = "final/" + snap->view_layer_name + "/" +
                            (snap->render_view_name.empty() ? "default" : snap->render_view_name);
    const double div = (per_sample && snap->sample_index > 1) ? double(snap->sample_index) : 1.0;
    const char *unit = (per_sample && snap->sample_index > 1) ? "ms/s" : "ms";
    auto id_fn = [layer_index](const FixedVpOffset off) { return fr_fixed_id(layer_index, off); };

    std::ostringstream lbl;
    lbl << (snap->view_layer_name.empty() ? "ViewLayer" : snap->view_layer_name);
    if (!snap->render_view_name.empty()) {
      lbl << " / " << snap->render_view_name;
    }
    lbl << " " << snap->resolution_x << "x" << snap->resolution_y << "  |  " << IFACE_("Samples")
        << " " << format_sample_progress(*snap);
    if (snap->has_gpu_timings) {
      lbl << "  |  GPU " << fmt_ms(snap->total_gpu_ms / div) << " " << unit;
    }
    else {
      lbl << "  |  CPU " << fmt_ms(snap->total_cpu_ms / div) << " " << unit;
    }
    PerfTreeItem &layer = root->add(
        key, lbl.str(), snapshots->final_renders.size() == 1, id_fn(VP_ROOT));

    /* 1. Render Pipeline & Prep (CPU) */
    const double prep_ms = (t.preparation_ms >= 0.0) ? t.preparation_ms : 0.0;
    const double eng_deps = t.engine_stages[int(bke::EeveeEngineStage::Depsgraph)];
    const double eng_setup = t.engine_stages[int(bke::EeveeEngineStage::ResultSetup)];
    const double eng_draw = t.engine_stages[int(bke::EeveeEngineStage::DrawSetup)];
    const double s1_total = prep_ms + eng_deps + eng_setup + eng_draw + snap->instance_init_ms;
    PerfTreeItem &s1 = layer.add(
        key + "/s1-prep",
        std::string(IFACE_("1. Render Pipeline & Prep")) + "  |  CPU " + fmt_ms(s1_total) +
            " ms",
        false,
        id_fn(VP_S1_INPUT));
    auto add_cpu_leaf = [&](PerfTreeItem &parent,
                            const std::string &ckey,
                            const char *label,
                            const double ms,
                            const bool valid,
                            const FixedVpOffset off) {
      parent.add(ckey,
                 std::string(IFACE_(label)) + "  |  CPU " +
                     (valid ? (fmt_ms(ms) + " ms") : "--"),
                 false,
                 id_fn(off));
    };
    add_cpu_leaf(s1, key + "/s1-prep-time", "Preparation", t.preparation_ms, t.preparation_ms >= 0.0, VP_S2_EVAL);
    add_cpu_leaf(s1, key + "/s1-depsgraph", "Engine.Depsgraph", eng_deps, eng_deps > 0.0, VP_S2_ADDONS);
    add_cpu_leaf(s1, key + "/s1-result-setup", "Engine.ResultSetup", eng_setup, eng_setup > 0.0, VP_S3_ENGINE_SETUP);
    add_cpu_leaf(s1, key + "/s1-draw-setup", "Engine.DrawSetup", eng_draw, eng_draw > 0.0, VP_S3_ENGINE_BEGIN);
    add_cpu_leaf(s1, key + "/s1-inst-init", "Instance Init", snap->instance_init_ms, snap->instance_init_ms > 0.0, VP_S3_ENGINE_INIT);

    /* 2. Scene Sync (CPU) */
    const bke::SceneEeveePerformanceNode *sync_begin = find_node_by_label(snap->root, "Sync.Begin");
    const bke::SceneEeveePerformanceNode *sync_objs = find_node_by_label(snap->root, "Sync.Objects");
    const bke::SceneEeveePerformanceNode *sync_end = find_node_by_label(snap->root, "Sync.End");
    const double sync_total = (sync_begin ? sync_begin->current_ms : 0.0) +
                              (sync_objs ? sync_objs->current_ms : 0.0) +
                              (sync_end ? sync_end->current_ms : 0.0);
    PerfTreeItem &s2 = layer.add(
        key + "/s2-sync",
        std::string(IFACE_("2. Scene Sync")) + "  |  CPU " + fmt_ms(sync_total / div) + " " +
            unit,
        false,
        id_fn(VP_S3_SYNC));
    auto add_sync_group = [&](const char *label,
                              const bke::SceneEeveePerformanceNode *node,
                              const FixedVpOffset off) {
      PerfTreeItem &item = s2.add(key + "/s2/" + label,
                                  fmt_cpu_row_label(label, node, node != nullptr, div, false),
                                  false,
                                  id_fn(off));
      if (node != nullptr) {
        append_cpu_children(item, *node, key + "/s2/" + label, sort_by_time, div, false);
      }
    };
    add_sync_group("Sync.Begin", sync_begin, VP_S3_MANAGER_BEGIN);
    add_sync_group("Sync.Objects", sync_objs, VP_S3_OBJECT_ITER);
    add_sync_group("Sync.End", sync_end, VP_S3_ENGINE_END);

    /* 3. Render GPU (canonical MainView -> Deferred -> Deferred.PathTracing -> PT.* subtree) */
    const bool has_gpu = snap->has_gpu_timings;
    std::ostringstream s3_lbl;
    s3_lbl << IFACE_("3. Render GPU") << "  |  ";
    if (has_gpu) {
      s3_lbl << "GPU " << fmt_ms(snap->total_gpu_ms / div) << " " << unit << "  (100%)";
    }
    else {
      s3_lbl << "CPU " << fmt_ms(snap->total_cpu_ms / div) << " " << unit;
    }
    PerfTreeItem &s3 = layer.add(key + "/s3-gpu", s3_lbl.str(), true, id_fn(VP_S4_GPU));
    std::ostringstream eevee_lbl;
    eevee_lbl << "EEVEE  |  ";
    if (has_gpu) {
      eevee_lbl << "GPU " << fmt_ms(snap->total_gpu_ms / div) << " " << unit;
      if (snap->total_gpu_ms > 0.001) {
        eevee_lbl << "  (100.0%)";
      }
    }
    else {
      eevee_lbl << "CPU " << fmt_ms(snap->total_cpu_ms / div) << " " << unit;
    }
    PerfTreeItem &eevee_item = s3.add(key + "/s3-eevee", eevee_lbl.str(), true, id_fn(VP_S4_EEVEE));
    if (has_gpu) {
      const bke::SceneEeveePerformanceNode *mv = find_node_by_label(snap->root, "MainView");
      build_eevee_main_view_gpu_subtree(eevee_item,
                                        mv,
                                        key,
                                        snap->total_gpu_ms,
                                        true,
                                        sort_by_time,
                                        div,
                                        false,
                                        id_fn);
    }
    else {
      append_cpu_children(eevee_item, snap->root, key + "/cpu", sort_by_time, div, false);
    }

    /* 4. Readback & Merge (CPU) */
    const bke::SceneEeveePerformanceNode *read_node = find_node_by_label(snap->root, "ReadResult");
    const double readback_ms = read_node ? read_node->current_ms : 0.0;
    const double eng_merge = t.engine_stages[int(bke::EeveeEngineStage::ResultMerge)];
    const double eng_cleanup = t.engine_stages[int(bke::EeveeEngineStage::Cleanup)];
    const double s4_total = readback_ms + eng_merge + eng_cleanup;
    PerfTreeItem &s4 = layer.add(
        key + "/s4-readback",
        std::string(IFACE_("4. Readback & Merge")) + "  |  CPU " + fmt_ms(s4_total) + " ms",
        false,
        id_fn(VP_S5_UI));
    {
      std::ostringstream rb_lbl;
      rb_lbl << IFACE_("Pass Readback") << "  |  CPU ";
      if (read_node != nullptr) {
        rb_lbl << fmt_ms(readback_ms) << " ms";
      }
      else {
        rb_lbl << "--";
      }
      if (snap->readback_count > 0) {
        const double mb = double(snap->readback_bytes) / (1024.0 * 1024.0);
        rb_lbl << "  (" << snap->readback_count << " " << IFACE_("passes") << ", "
               << fmt_ms(mb, 1) << " MB)";
      }
      PerfTreeItem &rb_item = s4.add(
          key + "/s4-read-passes", rb_lbl.str(), false, id_fn(VP_S6_FENCE));
      if (read_node != nullptr) {
        append_cpu_children(rb_item, *read_node, key + "/s4-read", sort_by_time, 1.0, false);
      }
    }
    add_cpu_leaf(s4, key + "/s4-merge", "Engine.ResultMerge", eng_merge, eng_merge > 0.0, VP_S6_ACQUIRE);
    add_cpu_leaf(s4, key + "/s4-cleanup", "Engine.Cleanup", eng_cleanup, eng_cleanup > 0.0, VP_S6_PRESENT);

    /* 5. Compositor & Output (CPU) */
    const double save_ms = (t.save_ms >= 0.0) ? t.save_ms : 0.0;
    const double s5_total = t.compositor_ms + t.output_nodes_ms + save_ms;
    PerfTreeItem &s5 = layer.add(
        key + "/s5-output",
        std::string(IFACE_("5. Compositor & Output")) + "  |  CPU " + fmt_ms(s5_total) + " ms",
        false,
        id_fn(VP_S6_QUEUE));
    add_cpu_leaf(s5, key + "/s5-comp", "Compositor", t.compositor_ms, t.compositor_ms > 0.0, VP_S4_COMPOSITOR);
    add_cpu_leaf(s5, key + "/s5-out-nodes", "File Output Nodes", t.output_nodes_ms, t.output_nodes_ms > 0.0, VP_S4_OVERLAY);
    add_cpu_leaf(s5, key + "/s5-save", "Image Save", t.save_ms, t.save_ms >= 0.0, VP_S6_HAND);

    /* Last Compile summary */
    add_compile_hint_row(layer, key, id_fn(VP_COMPILE_HINT));

    /* Diagnostics */
    PerfTreeItem &diag = layer.add(
        key + "/diag", IFACE_("Diagnostics"), false, id_fn(VP_DIAG));
    diag.add(key + "/diag-samples",
             std::string(IFACE_("Samples")) + ": " + format_sample_progress(*snap) + " (" +
                 snap->status + ")  " + IFACE_("Frame") + " " + std::to_string(snap->frame),
             false,
             id_fn(VP_DIAG_SAMPLES));
    {
      std::string pt = std::string(IFACE_("Path Tracing")) + ": --";
      if (!snap->pt_backend.empty()) {
        pt = std::string(IFACE_("Path Tracing")) + ": " + snap->pt_backend;
        if (!snap->pt_denoiser.empty()) {
          pt += " | " + snap->pt_denoiser;
        }
        if (!snap->pt_res_scale.empty()) {
          pt += " | " + std::string(IFACE_("Scale")) + " " + snap->pt_res_scale;
        }
        if (snap->pt_spp > 1) {
          pt += " | " + std::to_string(snap->pt_spp) + " SPP";
        }
      }
      diag.add(key + "/diag-pt", pt, false, id_fn(VP_DIAG_PT));
    }
    diag.add(key + "/diag-gpu-mode",
             snap->has_gpu_timings ?
                 (std::string(IFACE_("GPU Timing Mode")) + ": " +
                  (snap->gpu_timings_strict ? IFACE_("Strict Barriers") :
                                              IFACE_("Async Non-Blocking"))) :
                 (std::string(IFACE_("GPU Timing Mode")) + ": --"),
             false,
             id_fn(VP_DIAG_GPU_MODE));
    if (snap->readback_count > 0) {
      const double mb = double(snap->readback_bytes) / (1024.0 * 1024.0);
      std::ostringstream rd;
      rd << IFACE_("Readback") << ": " << snap->readback_count << " " << IFACE_("passes")
         << " (" << fmt_ms(mb, 1) << " MB)";
      diag.add(key + "/diag-readback", rd.str(), false, 0);
    }

    layer_index++;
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
  items.push_back(
      std::make_unique<PerfTreeItem>("compile/summary", summary.str(), true, kCompileSummaryId));

  /* By Category (always slowest-first so the real culprit stays on top). */
  auto by_cat = std::make_unique<PerfTreeItem>(
      "compile/categories", IFACE_("By Category"), true, kCompileCategoriesId);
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
                false,
                kCompileCatEmptyId);
  }
  else {
    for (const CatRow &r : rows) {
      const char *name = gpu::compile_telemetry::category_label(
          gpu::compile_telemetry::CompileCategory(r.idx));
      std::ostringstream lbl;
      lbl << IFACE_(name) << "  |  " << fmt_duration(r.ms) << "  ("
          << fmt_pct(r.ms, comp.total_compile_ms) << ")  x" << r.count;
      by_cat->add("compile/cat-" + std::to_string(r.idx),
                  lbl.str(),
                  false,
                  short(10100 + r.idx));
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
      true,
      kCompileWavesId);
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
  items.push_back(
      std::make_unique<PerfTreeItem>("materials/summary", sum.str(), true, kMaterialsSummaryId));

  if (mats.empty()) {
    items.push_back(std::make_unique<PerfTreeItem>(
        "materials/empty",
        IFACE_("No material shader compilations recorded yet."),
        false,
        kMaterialsEmptyId));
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
      roots.push_back(build_viewport_runtime_item(nav_snap.get(), 0, sort_by_time, true));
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
        int slot_index = 0;
        for (const auto *src : ordered) {
          if (src->closed || src->lifetime.expired()) {
            continue;
          }
          if (slot_index >= 8) {
            break;
          }
          roots.push_back(
              build_viewport_runtime_item(src->latest.get(), slot_index, sort_by_time, false));
          slot_index++;
        }
        if (roots.empty()) {
          /* Keep the most recent closed viewport snapshot visible in fixed slot 0. */
          roots.push_back(build_viewport_runtime_item(
              ordered.front()->latest.get(), 0, sort_by_time, false));
        }
      }
    }

    if (roots.empty()) {
      /* Always show the complete fixed Runtime skeleton with placeholders when inactive. */
      roots.push_back(build_viewport_runtime_item(nullptr, 0, sort_by_time, false));
    }

    roots.push_back(build_final_render_item(snapshots.get(), sort_by_time, per_sample));
  }

  std::unordered_set<short> reserved_indices;
  std::vector<std::string> dynamic_keys;
  for (const auto &r : roots) {
    collect_reserved_indices(*r, reserved_indices);
    collect_dynamic_keys(*r, dynamic_keys);
  }
  PerformanceTreeBuilder builder{
      *this, scene.id, std::move(dynamic_keys), std::move(reserved_indices)};
  for (const auto &r : roots) {
    builder.emit(tree, nullptr, *r);
  }
  return tree;
}

}  // namespace blender::ed::outliner
