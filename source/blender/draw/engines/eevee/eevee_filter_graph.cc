/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"

#include <cmath>
#include <cstring>
#include <optional>

#include "BLI_array.hh"
#include "BLI_hash_c.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_string.hh"
#include "BLI_vector.hh"

#include "BKE_collection.hh"
#include "BKE_cryptomatte.hh"
#include "BKE_image.hh"
#include "BKE_image_gpu.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_zones.hh"

#include "IMB_colormanagement.hh"
#include "NOD_filter_graph.hh"

#include "GPU_capabilities.hh"
#include "GPU_framebuffer.hh"
#include "GPU_material.hh"
#include "GPU_pass.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "GPU_timestamps.hh"

#include "eevee_filter_graph.hh"
#include "eevee_filter_values.hh"
#include "eevee_instance.hh"
#include "eevee_shader.hh"

#include "CLG_log.h"
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>

namespace blender::eevee {

static constexpr uint32_t FILTER_TEX_HANDLE_NULL = TEX_HANDLE_NULL;
static constexpr gpu::TextureFormat formats[] = {
    gpu::TextureFormat::SFLOAT_16_16_16_16,
    gpu::TextureFormat::SFLOAT_16,
    gpu::TextureFormat::SFLOAT_32,
    gpu::TextureFormat::SFLOAT_16_16,
    gpu::TextureFormat::SFLOAT_32_32,
    gpu::TextureFormat::SFLOAT_32_32_32_32,
};
static constexpr uint32_t FILTER_TEX_HANDLE_RP_COLOR = TEX_HANDLE_RP_COLOR;
static constexpr uint32_t FILTER_TEX_HANDLE_RP_VALUE = TEX_HANDLE_RP_VALUE;
static constexpr uint32_t FILTER_TEX_HANDLE_SCENE = TEX_HANDLE_SCENE;
static constexpr uint32_t FILTER_TEX_HANDLE_FILTER_GRAPH_INPUT = TEX_HANDLE_FILTER_GRAPH_INPUT;
static constexpr uint32_t FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE = TEX_HANDLE_FILTER_GRAPH_TEXTURE;

static int filter_graph_scene_alpha_mode(const int index)
{
  if (index == 0) {
    return FILTER_GRAPH_ALPHA_MODE_TRANSMITTANCE;
  }
  if (index == 1) {
    return FILTER_GRAPH_ALPHA_MODE_DEPTH;
  }
  return FILTER_GRAPH_ALPHA_MODE_OPACITY;
}

struct FilterGraphImageHandle {
  uint32_t type = FILTER_TEX_HANDLE_NULL;
  int index = 0;
  gpu::Texture *texture = nullptr;
  int layer = 0;
  int alpha_mode = FILTER_GRAPH_ALPHA_MODE_OPACITY;
  int source_kind = FILTER_GRAPH_SOURCE_COLOR;
  int2 extent = int2(0);
  gpu::TextureFormat format = gpu::TextureFormat::SFLOAT_16_16_16_16;

  static FilterGraphImageHandle null()
  {
    return {};
  }

  static FilterGraphImageHandle scene(const int index,
                                      const int2 extent,
                                      const gpu::TextureFormat format)
  {
    const int source_kind = (index == 0) ? FILTER_GRAPH_SOURCE_COLOR :
                            (index == 1) ? FILTER_GRAPH_SOURCE_DEPTH :
                                           FILTER_GRAPH_SOURCE_DATA;
    return {FILTER_TEX_HANDLE_SCENE,
            index,
            nullptr,
            0,
            filter_graph_scene_alpha_mode(index),
            source_kind,
            extent,
            format};
  }

  static FilterGraphImageHandle render_pass_color(const int index,
                                                  const int2 extent,
                                                  const gpu::TextureFormat format)
  {
    return {FILTER_TEX_HANDLE_RP_COLOR,
            index,
            nullptr,
            0,
            FILTER_GRAPH_ALPHA_MODE_OPACITY,
            FILTER_GRAPH_SOURCE_COLOR,
            extent,
            format};
  }

  static FilterGraphImageHandle render_pass_value(const int index,
                                                  const int2 extent,
                                                  const gpu::TextureFormat format)
  {
    return {FILTER_TEX_HANDLE_RP_VALUE,
            index,
            nullptr,
            0,
            FILTER_GRAPH_ALPHA_MODE_OPACITY,
            FILTER_GRAPH_SOURCE_VALUE,
            extent,
            format};
  }

  static FilterGraphImageHandle graph_texture(
      gpu::Texture *texture,
      const int layer = 0,
      const int source_kind = FILTER_GRAPH_SOURCE_INTERMEDIATE,
      const int alpha_mode = FILTER_GRAPH_ALPHA_MODE_OPACITY)
  {
    const int2 texture_extent = texture != nullptr ?
                                    int2(GPU_texture_width(texture), GPU_texture_height(texture)) :
                                    int2(0);
    const gpu::TextureFormat texture_format = texture != nullptr ?
                                                  GPU_texture_format(texture) :
                                                  gpu::TextureFormat::SFLOAT_16_16_16_16;
    return {FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE,
            0,
            texture,
            layer,
            alpha_mode,
            source_kind,
            texture_extent,
            texture_format};
  }

  bool is_texture() const
  {
    return type == FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE && texture != nullptr;
  }

  /* Used only while checking repeat feedback, before the first GPU allocation. */
  static FilterGraphImageHandle descriptor(const int2 size, const gpu::TextureFormat format)
  {
    FilterGraphImageHandle result;
    result.type = FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE;
    result.extent = size;
    result.format = format;
    return result;
  }
};

struct FilterGraphTextureInput {
  gpu::Texture *texture = nullptr;
  int layer = 0;
  int2 extent = int2(0);
};

static std::optional<int2> filter_graph_scaled_extent(const int2 base, const float scale)
{
  const double x = std::ceil(double(base.x) * double(scale));
  const double y = std::ceil(double(base.y) * double(scale));
  const int limit = GPU_max_texture_size();
  if (!std::isfinite(x) || !std::isfinite(y) || scale <= 0.0f || x > limit || y > limit) {
    return std::nullopt;
  }
  return int2(int(std::max(1.0, x)), int(std::max(1.0, y)));
}

static int filter_graph_resample_mode_for_source(const int source_kind)
{
  return ELEM(source_kind, FILTER_GRAPH_SOURCE_COLOR, FILTER_GRAPH_SOURCE_INTERMEDIATE) ?
             FILTER_GRAPH_RESAMPLE_LINEAR :
             FILTER_GRAPH_RESAMPLE_NEAREST;
}

static bool filter_graph_extent_matches(const int2 a, const int2 b)
{
  return a.x == b.x && a.y == b.y;
}

static const bNodeLink *filter_graph_socket_used_link(const bNodeSocket &socket)
{
  for (const bNodeLink *link : socket.directly_linked_links()) {
    if (link->is_used() && link->fromnode != nullptr && link->fromsock != nullptr) {
      return link;
    }
  }
  return nullptr;
}

static const bNodeSocket *filter_graph_internal_input_for_output(const bNode &node,
                                                                 const bNodeSocket &output_socket)
{
  for (const bNodeInternalLink &internal_link : node.internal_links()) {
    if (internal_link.out == &output_socket && internal_link.in != nullptr) {
      return internal_link.in;
    }
  }
  return nullptr;
}

static const bNode *filter_graph_stage_output_node_get(const bNodeTree &ntree,
                                                       const SceneEEVEEFilterExecutionStage stage)
{
  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy != EEVEE_FILTER_GRAPH_NODE_STAGE_OUTPUT || node->is_muted() ||
        node->custom1 != stage || !(node->flag & NODE_DO_OUTPUT))
    {
      continue;
    }
    return node;
  }
  return nullptr;
}

bool filter_graph_input_counts_valid(const NodeEeveeFilterGraphFilterMaterial &storage)
{
  int images = 0;
  for (const int i : IndexRange(storage.items_num)) {
    images += storage.items[i].socket_type() == SOCK_IMAGE;
  }
  return images <= FILTER_GRAPH_INPUT_MAX && storage.items_num - images <= FILTER_GRAPH_INPUT_MAX;
}

/* Each invocation owns a distinct socket namespace. A boundary step forwards one live
 * socket, never a whole group, so an unused output cannot schedule its upstream branch. */
struct FilterGraphPlan {
  struct Scope {
    int index = 0;
    Scope *parent = nullptr;
    const bNode *caller = nullptr;
    Map<const bNode *, std::unique_ptr<Scope>> children;
    Set<const bNode *> visiting;
    Set<const bNode *> visited;
    Set<const bNodeSocket *> forwarded;
  } root;

  struct Step {
    const bNode *node;
    int scope;
    const bNodeSocket *output = nullptr;
    const bNodeSocket *input = nullptr;
    int input_scope = 0;
  };
  Vector<Step> order;
  int scope_count = 1;

  bool collect_input(Scope &scope, const bNodeSocket *input)
  {
    const bNodeLink *link = input ? filter_graph_socket_used_link(*input) : nullptr;
    if (!link) {
      return true;
    }
    const bNode &node = *link->fromnode;
    if (!node.is_group_input() && !node.is_group()) {
      return collect_node(scope, node);
    }

    const bNodeSocket &output = *link->fromsock;
    if (scope.forwarded.contains(&output)) {
      return true;
    }
    if (!scope.visiting.add(&node)) {
      return false;
    }
    Scope *source = &scope;
    const bNodeSocket *socket = nullptr;
    if (node.is_group_input()) {
      if (!scope.caller) {
        return false;
      }
      source = scope.parent;
      socket = scope.caller->input_by_identifier(output.identifier_ustr());
    }
    else if (node.is_muted()) {
      socket = output.internal_link_input();
    }
    else {
      const auto *tree = reinterpret_cast<const bNodeTree *>(node.id);
      if (!tree || tree->type != NTREE_EEVEE_FILTER_GRAPH || ID_MISSING(&tree->id)) {
        return false;
      }
      auto &child = scope.children.lookup_or_add_default(&node);
      if (!child) {
        for (const Scope *s = &scope; s; s = s->parent) {
          if (s->caller && s->caller->id == node.id) {
            return false;
          }
        }
        tree->ensure_topology_cache();
        if (!tree->group_output_node() || !tree->zones()) {
          return false;
        }
        child = std::make_unique<Scope>();
        child->index = scope_count++;
        child->parent = &scope;
        child->caller = &node;
      }
      source = child.get();
      socket = tree->group_output_node()->input_by_identifier(output.identifier_ustr());
    }
    if (!socket || !collect_input(*source, socket)) {
      return false;
    }
    scope.visiting.remove(&node);
    scope.forwarded.add(&output);
    order.append({&node, scope.index, &output, socket, source->index});
    return true;
  }

  bool collect_node(Scope &scope, const bNode &node)
  {
    if (scope.visited.contains(&node)) {
      return true;
    }
    if (!scope.visiting.add(&node)) {
      return false;
    }
    if (node.is_muted()) {
      for (const bNodeInternalLink &internal_link : node.internal_links()) {
        if (!collect_input(scope, internal_link.in)) {
          return false;
        }
      }
    }
    else if (node.is_reroute()) {
      if (!collect_input(scope, node.inputs.first())) {
        return false;
      }
    }
    else if (node.type_legacy == EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL) {
      const NodeEeveeFilterGraphFilterMaterial *storage =
          static_cast<const NodeEeveeFilterGraphFilterMaterial *>(node.storage);
      if (storage == nullptr) {
        return false;
      }
      for (const int i : IndexRange(storage->items_num)) {
        const std::string identifier = "Image_" + std::to_string(storage->items[i].identifier);
        if (!collect_input(scope, node.input_by_identifier(UString(identifier)))) {
          return false;
        }
      }
    }
    else if (node.type_legacy == GEO_NODE_REPEAT_OUTPUT) {
      const bke::bNodeTreeZones *zones = node.owner_tree().zones();
      const auto *zone = zones ? zones->get_zone_by_node(node.identifier) : nullptr;
      if (!zone || !zone->input_node() || zone->parent_zone) {
        return false;
      }
      /* Hoist read-only border inputs so each repeat body is a contiguous range. */
      for (const bNodeLink *link : zone->border_links) {
        if (!collect_input(scope, link->tosock)) {
          return false;
        }
      }
      if (!collect_node(scope, *zone->input_node())) {
        return false;
      }
      for (const bNodeSocket *input : node.input_sockets()) {
        if (!collect_input(scope, input)) {
          return false;
        }
      }
    }
    else if (node.type_legacy == GEO_NODE_REPEAT_INPUT || node.typeinfo->build_multi_function ||
             nodes::filter_graph_operation(node) != nodes::FilterGraphOperation::None ||
             ELEM(node.type_legacy,
                  SH_NODE_RGB,
                  GEO_NODE_INPUT_SCENE_TIME,
                  GEO_NODE_SWITCH,
                  SH_NODE_FILTER_OBJECT_MASK) ||
             STR_ELEM(node.idname,
                      "EeveeFilterGraphNodeMaskToSDF",
                      "EeveeFilterGraphNodeImageInfo",
                      "EeveeFilterGraphNodeRenderResolution",
                      "EeveeFilterGraphNodeCreateImage",
                      "EeveeFilterGraphNodeResize",
                      "EeveeFilterGraphNodeImageTexture"))
    {
      for (const bNodeSocket *input : node.input_sockets()) {
        if (input->is_available() && !collect_input(scope, input)) {
          return false;
        }
      }
    }
    else if (!ELEM(node.type_legacy,
                   EEVEE_FILTER_GRAPH_NODE_SCENE_COLOR,
                   EEVEE_FILTER_GRAPH_NODE_AOV_INPUT,
                   EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT))
    {
      return false;
    }
    scope.visiting.remove(&node);
    scope.visited.add(&node);
    order.append({&node, scope.index});
    return true;
  }

  bool build(const bNodeTree &tree, const SceneEEVEEFilterExecutionStage stage)
  {
    const bNode *output = filter_graph_stage_output_node_get(tree, stage);
    if (output && !collect_input(root, output->input_by_identifier("Image"_ustr))) {
      return false;
    }
    /* AOV outputs are independent sinks in the same stage. */
    for (const bNode *node : tree.all_nodes()) {
      if (node->type_legacy != EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT || node->is_muted() ||
          node->custom1 != stage)
      {
        continue;
      }
      for (const bNodeSocket *socket : node->input_sockets()) {
        if (!collect_input(root, socket)) {
          return false;
        }
      }
      order.append({node, 0});
    }
    return true;
  }
};

static bool filter_graph_has_aov_output(const bNodeTree &ntree,
                                        const SceneEEVEEFilterExecutionStage stage)
{
  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT && !node->is_muted() &&
        node->custom1 == stage)
    {
      return true;
    }
  }
  return false;
}

bool filter_graph_stage_dependency_order_get(const bNodeTree &filter_graph,
                                             const SceneEEVEEFilterExecutionStage stage,
                                             Vector<const bNode *> &r_order)
{
  FilterGraphPlan plan;
  if (!plan.build(filter_graph, stage)) {
    return false;
  }
  for (const FilterGraphPlan::Step &step : plan.order) {
    if (!step.output) {
      r_order.append(step.node);
    }
  }
  return true;
}

/** The two boundary nodes share identifiers but their state sockets have different offsets.
 * Snapshot the complete feedback vector before publishing any item for the next iteration. */
class FilterRepeatState {
  const bNode *begin_ = nullptr;
  const bNode *end_ = nullptr;
  int64_t start_ = 0;
  int iteration_ = 0;
  int count_ = 0;
  bool checking_ = false;

  struct Item {
    FilterGraphImageHandle image;
    const void *value = nullptr;
  };
  Vector<Item> state_;

 public:
  bool active() const
  {
    return iteration_ < count_;
  }

  bool checking() const
  {
    return checking_;
  }

  int64_t start_index() const
  {
    return start_;
  }

  void begin(const bNode &input, const bNode &output, const int64_t start, const int count)
  {
    begin_ = &input;
    end_ = &output;
    start_ = start;
    count_ = count;
    iteration_ = 0;
    checking_ = count > 0;
    const auto &storage = *static_cast<const NodeGeometryRepeatOutput *>(output.storage);
    state_.clear();
    state_.resize(storage.items_num);
  }

  bool transfer(const bool initial,
                Map<const bNodeSocket *, FilterGraphImageHandle> &images,
                FilterValues &values)
  {
    if (!initial && !checking_) {
      iteration_++;
    }
    for (const int i : state_.index_range()) {
      const bNodeSocket &socket = initial ? begin_->input_socket(i + 1) : end_->input_socket(i);
      Item &item = state_[i];
      if (socket.type == SOCK_IMAGE) {
        const bNodeLink *link = filter_graph_socket_used_link(socket);
        const auto *image = link ? images.lookup_ptr(link->fromsock) : nullptr;
        if (!image || image->type == FILTER_TEX_HANDLE_NULL) {
          return false;
        }
        if (!initial && (!filter_graph_extent_matches(item.image.extent, image->extent) ||
                         image->format != item.image.format))
        {
          return false;
        }
        if (initial || !checking_) {
          item.image = *image;
        }
      }
      else if (initial || !checking_) {
        item.value = values.read(socket);
        if (!item.value) {
          return false;
        }
      }
    }
    if (!initial && checking_) {
      checking_ = false;
      return true;
    }
    checking_ = active();
    if (active()) {
      values.set_iteration(begin_->output_socket(0), iteration_);
    }
    for (const int i : state_.index_range()) {
      const bNodeSocket &socket = active() ? begin_->output_socket(i + 1) : end_->output_socket(i);
      if (socket.type == SOCK_IMAGE) {
        images.add_overwrite(&socket, state_[i].image);
      }
      else {
        values.set(socket, state_[i].value);
      }
    }
    return true;
  }
};

bool FilterMaterialModule::has_stage_entries(SceneEEVEEFilterExecutionStage stage) const
{
  if (inst_.scene->eevee.filter_graph != nullptr) {
    const bNodeTree *filter_graph = inst_.scene->eevee.filter_graph;
    for (const bNode *node : filter_graph->all_nodes()) {
      if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_STAGE_OUTPUT && !node->is_muted() &&
          node->custom1 == stage && (node->flag & NODE_DO_OUTPUT))
      {
        return true;
      }
    }
    /* AOV outputs produce compositor data instead of a stage image. */
    if (filter_graph_has_aov_output(*filter_graph, stage)) {
      return true;
    }
    return false;
  }
  return false;
}

static FilterGraphImageHandle filter_graph_scene_output_handle(
    const bNodeSocket &socket, const int2 extent, const gpu::TextureFormat stage_format)
{
  if (STREQ(socket.identifier, "Color Image")) {
    return FilterGraphImageHandle::scene(0, extent, stage_format);
  }
  if (STREQ(socket.identifier, "Depth Image")) {
    return FilterGraphImageHandle::scene(1, extent, gpu::TextureFormat::SFLOAT_16_16_16_16);
  }
  if (STREQ(socket.identifier, "Normal Image")) {
    return FilterGraphImageHandle::scene(2, extent, gpu::TextureFormat::SFLOAT_16_16_16_16);
  }
  if (STREQ(socket.identifier, "Position Image")) {
    return FilterGraphImageHandle::scene(4, extent, gpu::TextureFormat::SFLOAT_16_16_16_16);
  }
  return FilterGraphImageHandle::null();
}

static FilterGraphImageHandle filter_graph_aov_output_handle(const bNode &node,
                                                             const bNodeSocket &socket,
                                                             const RenderBuffersInfoData &data,
                                                             const int2 extent,
                                                             const gpu::TextureFormat color_format,
                                                             const gpu::TextureFormat value_format)
{
  const NodeEeveeFilterGraphAOVInput *storage = static_cast<const NodeEeveeFilterGraphAOVInput *>(
      node.storage);
  if (storage == nullptr) {
    return FilterGraphImageHandle::null();
  }
  if (STREQ(socket.identifier, "Color")) {
    const int aov_index = filter_graph_aov_index_get(data, storage->name, false);
    return (aov_index >= 0) ? FilterGraphImageHandle::render_pass_color(
                                  data.color_len + aov_index, extent, color_format) :
                              FilterGraphImageHandle::null();
  }
  if (STREQ(socket.identifier, "Value")) {
    const int aov_index = filter_graph_aov_index_get(data, storage->name, true);
    return (aov_index >= 0) ? FilterGraphImageHandle::render_pass_value(
                                  data.value_len + aov_index, extent, value_format) :
                              FilterGraphImageHandle::null();
  }
  return FilterGraphImageHandle::null();
}

gpu::Texture *FilterMaterialModule::render_stage(draw::View &view,
                                                 gpu::Texture *input_tx,
                                                 int2 extent,
                                                 SceneEEVEEFilterExecutionStage stage)
{
  if (input_tx == nullptr || !has_stage_entries(stage)) {
    return input_tx;
  }

  const gpu::TextureFormat stage_format = GPU_texture_format(input_tx);
  Texture &stage_tx = (input_tx == ping_tx_.gpu_texture()) ? pong_tx_ : ping_tx_;
  const GPUSamplerState nearest_sampler = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_sampler = {GPU_SAMPLER_FILTERING_LINEAR};
  reset_graph_texture_pool(extent, stage);
  GraphTexturePool &pool = graph_texture_pools_[active_graph_texture_pool_];
  std::unique_ptr<gpu::TimestampPool> queries;
  struct Interval {
    int node_id;
    int start;
    int end;
  };
  Vector<Interval> intervals;
  int start = -1;
  if (pool.profiling) {
    queries = gpu::TimestampPool::create();
    start = queries ? queries->timestamp_write() : -1;
  }

  auto black_graph_output = [&]() -> gpu::Texture * {
    graph_black_tx_.ensure_2d(stage_format, extent, GPU_TEXTURE_USAGE_GENERAL);
    const float clear_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    GPU_texture_clear(graph_black_tx_, GPU_DATA_FLOAT, clear_color);
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
    return graph_black_tx_;
  };

  struct FilterGraphInputCacheEntry {
    Vector<FilterGraphTextureInput> texture_inputs;
    int2 target_extent = int2(0);
    Texture *texture = nullptr;
  };

  Vector<FilterGraphInputCacheEntry> graph_input_cache;
  Texture *empty_inputs = nullptr;

  auto graph_input_cache_match = [](const FilterGraphInputCacheEntry &entry,
                                    const Vector<FilterGraphTextureInput> &texture_inputs,
                                    const int2 target_extent) -> bool {
    if (!filter_graph_extent_matches(entry.target_extent, target_extent) ||
        entry.texture_inputs.size() != texture_inputs.size())
    {
      return false;
    }
    for (const int i : texture_inputs.index_range()) {
      const FilterGraphTextureInput &a = entry.texture_inputs[i];
      const FilterGraphTextureInput &b = texture_inputs[i];
      if (a.texture != b.texture || a.layer != b.layer || a.extent != b.extent) {
        return false;
      }
    }
    return true;
  };

  std::array<gpu::Texture *, 4> direct_inputs{};
  auto prepare_filter_graph_inputs = [&](const Vector<FilterGraphImageHandle> &inputs,
                                         const int2 target_extent,
                                         const bool direct = false) -> Texture * {
    direct_inputs.fill(nullptr);
    /* Resolve shaders accept a single array and its layer. Bind that array directly. */
    if (!direct && inputs.size() == 1 && inputs[0].is_texture()) {
      const FilterGraphImageHandle &input = inputs[0];
      for (const GraphTexturePoolEntry &entry : pool.entries) {
        if (entry.texture->gpu_texture() == input.texture) {
          auto &handle = filter_graph_input_buf_[0];
          handle.type = input.type;
          handle.index = input.layer;
          handle.source_kind = input.source_kind;
          handle.alpha_mode = input.alpha_mode;
          filter_graph_input_buf_.push_update();
          return entry.texture.get();
        }
      }
    }
    if (direct) {
      /* Prefer binding native grids. Extra inputs share a padded array, preserving source texels.
       */
      for (const bool native : {true, false}) {
        for (const FilterGraphImageHandle &input : inputs) {
          if (!input.is_texture() ||
              native == filter_graph_extent_matches(input.extent, target_extent))
          {
            continue;
          }
          if (std::ranges::find(direct_inputs, input.texture) != direct_inputs.end()) {
            continue;
          }
          auto slot = std::ranges::find(direct_inputs, nullptr);
          if (slot != direct_inputs.end()) {
            *slot = input.texture;
          }
        }
      }
    }
    Vector<FilterGraphTextureInput> texture_inputs;
    int2 packed_extent(1);
    bool full_precision = false;
    for (FilterGraphInputHandleData &handle : filter_graph_input_buf_) {
      handle.type = FILTER_TEX_HANDLE_NULL;
      handle.index = 0;
      handle.alpha_mode = FILTER_GRAPH_ALPHA_MODE_OPACITY;
      handle.source_kind = FILTER_GRAPH_SOURCE_COLOR;
    }
    for (const int i : inputs.index_range()) {
      if (i >= FILTER_GRAPH_INPUT_MAX) {
        break;
      }
      const FilterGraphImageHandle &input = inputs[i];
      if (input.is_texture()) {
        filter_graph_input_buf_[i].type = FILTER_TEX_HANDLE_FILTER_GRAPH_TEXTURE;
        filter_graph_input_buf_[i].index = texture_inputs.size();
        filter_graph_input_buf_[i].alpha_mode = input.alpha_mode;
        filter_graph_input_buf_[i].source_kind = input.source_kind;
        const auto slot = std::ranges::find(direct_inputs, input.texture);
        if (slot != direct_inputs.end()) {
          const int binding = int(slot - direct_inputs.begin());
          filter_graph_input_buf_[i].index = -1 - binding -
                                             int(direct_inputs.size()) * input.layer;
        }
        else {
          filter_graph_input_buf_[texture_inputs.size()].packed_extent = input.extent;
          packed_extent = math::max(packed_extent, input.extent);
          full_precision |= ELEM(input.format,
                                 gpu::TextureFormat::SFLOAT_32,
                                 gpu::TextureFormat::SFLOAT_32_32,
                                 gpu::TextureFormat::SFLOAT_32_32_32_32);
          texture_inputs.append({input.texture, input.layer, input.extent});
        }
      }
      else if (input.type != FILTER_TEX_HANDLE_FILTER_GRAPH_INPUT) {
        filter_graph_input_buf_[i].type = input.type;
        filter_graph_input_buf_[i].index = input.index;
        filter_graph_input_buf_[i].alpha_mode = input.alpha_mode;
        filter_graph_input_buf_[i].source_kind = input.source_kind;
      }
    }

    const int layer_count = math::max(1, int(texture_inputs.size()));
    if (layer_count > GPU_max_texture_layers()) {
      inst_.info_append_i18n("Error: Filter Graph exceeds the GPU texture array layer limit");
      return nullptr;
    }
    Texture *graph_input_tx = texture_inputs.is_empty() ? empty_inputs : nullptr;
    bool graph_input_cached = false;
    if (!texture_inputs.is_empty()) {
      for (const FilterGraphInputCacheEntry &entry : graph_input_cache) {
        if (graph_input_cache_match(entry, texture_inputs, packed_extent)) {
          graph_input_tx = entry.texture;
          graph_input_cached = true;
          break;
        }
      }
    }
    if (graph_input_tx == nullptr) {
      graph_input_tx = acquire_graph_texture("FilterMaterial.GraphInput",
                                             full_precision ?
                                                 gpu::TextureFormat::SFLOAT_32_32_32_32 :
                                                 gpu::TextureFormat::SFLOAT_16_16_16_16,
                                             packed_extent,
                                             layer_count);
    }
    if (texture_inputs.is_empty()) {
      empty_inputs = graph_input_tx;
    }
    else if (!graph_input_cached) {
      graph_input_tx->ensure_layer_views();
      while (graph_input_fbs_.size() < texture_inputs.size()) {
        graph_input_fbs_.append(std::make_unique<Framebuffer>("FilterMaterial.GraphInputCopy"));
      }
      gpu::Shader *copy_shader = inst_.shaders.static_shader_get(FILTER_GRAPH_INPUT_COPY);
      if (copy_shader == nullptr) {
        filter_graph_input_buf_.push_update();
        return nullptr;
      }
      for (const int layer : texture_inputs.index_range()) {
        graph_input_fbs_[layer]->ensure(
            GPU_ATTACHMENT_NONE,
            GPU_ATTACHMENT_TEXTURE_LAYER(graph_input_tx->layer_view(layer), 0));

        PassSimple pass("FilterMaterial.GraphInputCopy");
        pass.init();
        pass.state_set(DRW_STATE_WRITE_COLOR);
        pass.framebuffer_set(&*graph_input_fbs_[layer]);
        pass.shader_set(copy_shader);
        pass.bind_texture("input_tx", texture_inputs[layer].texture, nearest_sampler);
        pass.push_constant("input_layer", texture_inputs[layer].layer);
        pass.push_constant("target_extent", texture_inputs[layer].extent);
        pass.push_constant("resample_mode", FILTER_GRAPH_RESAMPLE_NEAREST);
        pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
        pool.copies++;
        pool.dispatches++;
        inst_.manager->submit(pass);
      }
      GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
      graph_input_cache.append({texture_inputs, packed_extent, graph_input_tx});
    }
    filter_graph_input_buf_.push_update();
    return graph_input_tx;
  };

  struct FilterGraphResampleCacheEntry {
    FilterGraphImageHandle source;
    int2 target_extent = int2(0);
    int resample_mode = FILTER_GRAPH_RESAMPLE_NEAREST;
    Texture *texture = nullptr;
  };

  Vector<FilterGraphResampleCacheEntry> graph_resample_cache;

  auto same_resample_source = [](const FilterGraphImageHandle &a,
                                 const FilterGraphImageHandle &b) -> bool {
    return a.type == b.type && a.index == b.index && a.texture == b.texture &&
           a.layer == b.layer && a.alpha_mode == b.alpha_mode && a.source_kind == b.source_kind &&
           filter_graph_extent_matches(a.extent, b.extent);
  };

  auto resample_filter_graph_handle =
      [&](const FilterGraphImageHandle &source,
          const int2 target_extent,
          const bool require_texture = false) -> FilterGraphImageHandle {
    if (source.type == FILTER_TEX_HANDLE_NULL) {
      return source;
    }
    if (filter_graph_extent_matches(source.extent, target_extent) &&
        (!require_texture || source.is_texture()))
    {
      return source;
    }

    const int resample_mode = filter_graph_resample_mode_for_source(source.source_kind);
    for (const FilterGraphResampleCacheEntry &entry : graph_resample_cache) {
      if (entry.resample_mode == resample_mode &&
          filter_graph_extent_matches(entry.target_extent, target_extent) &&
          same_resample_source(entry.source, source))
      {
        return FilterGraphImageHandle::graph_texture(
            entry.texture->gpu_texture(), 0, source.source_kind, source.alpha_mode);
      }
    }

    pool.resamples++;
    pool.dispatches++;
    Texture *target_tx = acquire_graph_texture(
        "FilterMaterial.GraphResample",
        source.is_texture() ? source.format : gpu::TextureFormat::SFLOAT_16_16_16_16,
        target_extent,
        1);
    target_tx->ensure_layer_views();
    framebuffer_.ensure(GPU_ATTACHMENT_NONE,
                        GPU_ATTACHMENT_TEXTURE_LAYER(target_tx->layer_view(0), 0));

    if (source.is_texture()) {
      gpu::Shader *copy_shader = inst_.shaders.static_shader_get(FILTER_GRAPH_INPUT_COPY);
      if (copy_shader == nullptr) {
        return FilterGraphImageHandle::null();
      }

      const GPUSamplerState sampler = (resample_mode == FILTER_GRAPH_RESAMPLE_LINEAR) ?
                                          linear_sampler :
                                          nearest_sampler;
      PassSimple pass("FilterMaterial.GraphResample.Texture");
      pass.init();
      pass.state_set(DRW_STATE_WRITE_COLOR);
      pass.framebuffer_set(&framebuffer_);
      pass.shader_set(copy_shader);
      pass.bind_texture("input_tx", source.texture, sampler);
      pass.push_constant("input_layer", source.layer);
      pass.push_constant("target_extent", target_extent);
      pass.push_constant("resample_mode", resample_mode);
      pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      inst_.manager->submit(pass);
    }
    else {
      gpu::Shader *resolve_shader = inst_.shaders.static_shader_get(FILTER_GRAPH_RESOLVE);
      if (resolve_shader == nullptr) {
        return FilterGraphImageHandle::null();
      }

      Vector<FilterGraphImageHandle> resolve_inputs;
      resolve_inputs.append(source);
      Texture *graph_input_tx = prepare_filter_graph_inputs(resolve_inputs, target_extent);
      if (graph_input_tx == nullptr) {
        return FilterGraphImageHandle::null();
      }

      PassSimple pass("FilterMaterial.GraphResample.Native");
      pass.init();
      pass.state_set(DRW_STATE_WRITE_COLOR);
      pass.framebuffer_set(&framebuffer_);
      pass.shader_set(resolve_shader);
      const GPUSamplerState sampler = (resample_mode == FILTER_GRAPH_RESAMPLE_LINEAR) ?
                                          linear_sampler :
                                          nearest_sampler;
      pass.bind_texture("scene_color_tx", &input_tx, sampler);
      pass.bind_texture("rp_color_tx", &inst_.render_buffers.rp_color_tx, sampler);
      pass.bind_texture("rp_value_tx", &inst_.render_buffers.rp_value_tx);
      pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
      pass.bind_texture("filter_graph_input_tx", graph_input_tx->gpu_texture(), sampler);
      pass.bind_ubo(FILTER_OBJECT_INFO_BUF_SLOT, &filter_object_info_buf_);
      pass.bind_ubo(FILTER_GRAPH_INPUT_BUF_SLOT, &filter_graph_input_buf_);
      pass.bind_resources(inst_.uniform_data);
      pass.push_constant("target_extent", target_extent);
      pass.push_constant("resolve_mode", FILTER_GRAPH_RESOLVE_RAW);
      pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
      pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      inst_.manager->submit(pass, view);
    }

    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);

    Texture *cached_texture = target_tx;
    graph_resample_cache.append({source, target_extent, resample_mode, cached_texture});
    return FilterGraphImageHandle::graph_texture(
        cached_texture->gpu_texture(), 0, source.source_kind, source.alpha_mode);
  };

  auto resolve_filter_graph_handle = [&](const FilterGraphImageHandle &handle) -> gpu::Texture * {
    if (handle.type == FILTER_TEX_HANDLE_NULL) {
      return black_graph_output();
    }
    if (handle.type == FILTER_TEX_HANDLE_SCENE && handle.index == 0 &&
        filter_graph_extent_matches(handle.extent, extent))
    {
      return input_tx;
    }

    gpu::Shader *resolve_shader = inst_.shaders.static_shader_get(FILTER_GRAPH_RESOLVE);
    if (resolve_shader == nullptr) {
      return black_graph_output();
    }

    const FilterGraphImageHandle resolved_handle = resample_filter_graph_handle(handle, extent);
    Vector<FilterGraphImageHandle> resolve_inputs;
    resolve_inputs.append(resolved_handle);
    Texture *graph_input_tx = prepare_filter_graph_inputs(resolve_inputs, extent);
    if (graph_input_tx == nullptr) {
      return black_graph_output();
    }
    stage_tx.ensure_2d(stage_format, extent, GPU_TEXTURE_USAGE_GENERAL);
    framebuffer_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(stage_tx));

    PassSimple pass("FilterMaterial.GraphResolve");
    pool.dispatches++;
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR);
    pass.framebuffer_set(&framebuffer_);
    pass.shader_set(resolve_shader);
    const int resample_mode = filter_graph_resample_mode_for_source(resolved_handle.source_kind);
    const GPUSamplerState sampler = (resample_mode == FILTER_GRAPH_RESAMPLE_LINEAR) ?
                                        linear_sampler :
                                        nearest_sampler;
    pass.bind_texture("scene_color_tx", &input_tx, sampler);
    pass.bind_texture("rp_color_tx", &inst_.render_buffers.rp_color_tx, sampler);
    pass.bind_texture("rp_value_tx", &inst_.render_buffers.rp_value_tx);
    pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
    pass.bind_texture("filter_graph_input_tx", graph_input_tx->gpu_texture(), sampler);
    pass.bind_ubo(FILTER_OBJECT_INFO_BUF_SLOT, &filter_object_info_buf_);
    pass.bind_ubo(FILTER_GRAPH_INPUT_BUF_SLOT, &filter_graph_input_buf_);
    pass.bind_resources(inst_.uniform_data);
    pass.push_constant("target_extent", extent);
    pass.push_constant("resolve_mode", FILTER_GRAPH_RESOLVE_STAGE_OUTPUT);
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);

    inst_.manager->submit(pass, view);
    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
    return stage_tx;
  };

  if (inst_.scene->eevee.filter_graph != nullptr) {
    bNodeTree &filter_graph = *inst_.scene->eevee.filter_graph;
    filter_graph.ensure_topology_cache();

    const bke::bNodeTreeZones *zones = filter_graph.zones();
    if (!zones) {
      inst_.info_append_i18n("Error: Invalid Filter Graph cycle or Repeat Zone connection");
      return black_graph_output();
    }
    for (const bke::bNodeTreeZone *zone : zones->zones) {
      if (zone->parent_zone || !zone->input_node_id || !zone->output_node_id) {
        inst_.info_append_i18n("Error: Filter Repeat Zones must be paired and cannot be nested");
        return black_graph_output();
      }
      for (const int id : zone->child_node_ids) {
        const bNode *child = filter_graph.node_by_id(id);
        if (ELEM(child->type_legacy,
                 EEVEE_FILTER_GRAPH_NODE_STAGE_OUTPUT,
                 EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT))
        {
          inst_.info_append_i18n("Error: Stage and AOV outputs must be outside the Repeat Zone");
          return black_graph_output();
        }
      }
    }

    const bNode *stage_output = filter_graph_stage_output_node_get(filter_graph, stage);
    const bNodeSocket *stage_input = (stage_output != nullptr) ?
                                         stage_output->input_by_identifier("Image"_ustr) :
                                         nullptr;
    const bNodeLink *stage_link = (stage_input != nullptr) ?
                                      filter_graph_socket_used_link(*stage_input) :
                                      nullptr;
    if (stage_output != nullptr && stage_link == nullptr) {
      return black_graph_output();
    }
    FilterGraphPlan plan;
    if (!plan.build(filter_graph, stage)) {
      inst_.info_append_i18n("Error: Invalid Filter Graph dependency or unsupported node");
      return black_graph_output();
    }
    const auto &order = plan.order;
    struct InstanceData {
      Map<const bNodeSocket *, FilterGraphImageHandle> images;
      FilterValues values;
      Map<const bNodeSocket *, int64_t> last_use;
      Map<const bNode *, int64_t> repeat_ends;

      FilterGraphImageHandle image_input(const bNodeSocket &input) const
      {
        const bNodeLink *link = filter_graph_socket_used_link(input);
        return link ? images.lookup_default(link->fromsock, FilterGraphImageHandle::null()) :
                      FilterGraphImageHandle::null();
      }

      void mark_use(const bNodeSocket &input, const int64_t index)
      {
        if (input.type == SOCK_IMAGE && input.is_available()) {
          if (const bNodeLink *link = filter_graph_socket_used_link(input)) {
            last_use.add_overwrite(link->fromsock, index);
          }
        }
      }
    };
    Array<InstanceData> instances(plan.scope_count);
    Map<blender::Image *, FilterGraphImageHandle> imported_images;
    bool in_repeat = false;
    for (const int64_t index : order.index_range()) {
      const auto &step = order[index];
      if (step.input) {
        instances[step.input_scope].mark_use(*step.input, index);
        continue;
      }
      InstanceData &instance = instances[step.scope];
      const bNode &node = *step.node;
      if (node.type_legacy == GEO_NODE_REPEAT_INPUT) {
        if (in_repeat) {
          inst_.info_append_i18n("Error: Filter Repeat Zones must be paired and cannot be nested");
          return black_graph_output();
        }
        in_repeat = true;
      }
      if (node.type_legacy == GEO_NODE_REPEAT_OUTPUT) {
        in_repeat = false;
        const auto *zone = node.owner_tree().zones()->get_zone_by_node(node.identifier);
        instance.repeat_ends.add_new(zone->input_node(), index);
        for (const bNodeLink *link : zone->border_links) {
          instance.last_use.add_overwrite(link->fromsock, index);
        }
      }
      if (in_repeat && node.type_legacy == EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL) {
        for (const auto &entry : entries_) {
          if (entry.graph_node == &node && entry.uses_aov_output) {
            inst_.info_append_i18n("Error: A Filter Pass in a Repeat Zone cannot write an AOV");
            return black_graph_output();
          }
        }
      }
      for (const bNodeSocket *input : node.input_sockets()) {
        instance.mark_use(*input, index);
      }
    }
    if (stage_link) {
      instances[0].last_use.add_overwrite(stage_link->fromsock, order.size());
    }

    auto release_consumed = [&](const int64_t index) {
      /* A group boundary aliases the same texture until the last consumer in any caller. */
      Set<gpu::Texture *> live;
      for (InstanceData &instance : instances) {
        instance.images.remove_if([&](const auto &item) {
          if (instance.last_use.lookup_default(item.key, -1) < index) {
            return true;
          }
          if (item.value.is_texture()) {
            live.add(item.value.texture);
          }
          return false;
        });
      }
      if (empty_inputs) {
        live.add(empty_inputs->gpu_texture());
      }
      imported_images.remove_if(
          [&](const auto &item) { return !live.contains(item.value.texture); });
      /* A pool address may identify a different image after reuse. Remove stale cache keys
       * before allowing a new allocation. */
      graph_resample_cache.remove_if([&](const FilterGraphResampleCacheEntry &entry) {
        if (entry.source.is_texture() && !live.contains(entry.source.texture)) {
          return true;
        }
        live.add(entry.texture->gpu_texture());
        return false;
      });
      graph_input_cache.remove_if([&](const FilterGraphInputCacheEntry &entry) {
        for (const FilterGraphTextureInput &source : entry.texture_inputs) {
          if (!live.contains(source.texture)) {
            return true;
          }
        }
        live.add(entry.texture->gpu_texture());
        return false;
      });
      for (GraphTexturePoolEntry &entry : graph_texture_pools_[active_graph_texture_pool_].entries)
      {
        entry.live = live.contains(entry.texture->gpu_texture());
      }
    };

    FilterRepeatState repeat;
    for (int64_t index = 0; index < order.size(); index++) {
      const auto &step = order[index];
      const bNode *node = step.node;
      InstanceData &instance = instances[step.scope];
      auto &result_by_socket = instance.images;
      auto &last_use = instance.last_use;
      FilterValues &values = instance.values;
      /* Check the whole body with descriptors first. The check also evaluates numeric
       * nodes once per iteration. The draw traversal consumes the resulting values. */
      if (!repeat.checking()) {
        release_consumed(index);
      }
      if (step.input) {
        InstanceData &source = instances[step.input_scope];
        if (step.output->type == SOCK_IMAGE) {
          result_by_socket.add_overwrite(step.output, source.image_input(*step.input));
        }
        else if (const void *value = source.values.read(*step.input)) {
          values.set(*step.output, value);
        }
        else {
          inst_.info_append_i18n("Error: Missing Filter Graph group value");
          return black_graph_output();
        }
        continue;
      }
      if (node->type_legacy == GEO_NODE_REPEAT_INPUT) {
        const int64_t end = instance.repeat_ends.lookup_default(node, -1);
        if (end <= index || repeat.active()) {
          inst_.info_append_i18n("Error: Invalid link leaving Filter Repeat Zone");
          return black_graph_output();
        }
        const auto *count = static_cast<const int *>(values.read(node->input_socket(0)));
        if (!count || *count < 0 || *count > 1024) {
          inst_.info_append_i18n("Error: Filter Repeat iterations must be between 0 and 1024");
          return black_graph_output();
        }
        repeat.begin(*node, *order[end].node, index, *count);
        if (!repeat.transfer(true, result_by_socket, values)) {
          inst_.info_append_i18n("Error: Missing initial state in Filter Repeat Zone");
          return black_graph_output();
        }
        if (*count == 0) {
          index = end;
        }
        continue;
      }
      if (node->type_legacy == GEO_NODE_REPEAT_OUTPUT) {
        if (!repeat.active() || !repeat.transfer(false, result_by_socket, values)) {
          inst_.info_append_i18n(
              "Error: Repeat '{}' feedback must match the initial image size and format",
              node->name);
          return black_graph_output();
        }
        if (repeat.active()) {
          index = repeat.start_index();
        }
        continue;
      }
      if (!node->is_muted() && node->type_legacy == SH_NODE_FILTER_OBJECT_MASK) {
        Vector<Object *> objects;
        if (node->custom1 == SHD_FILTER_MASK_COLLECTION) {
          objects = filter_mask_collection_objects(reinterpret_cast<Collection *>(node->id));
        }
        else if (node->custom1 == SHD_FILTER_MASK_OBJECT_LIST) {
          const auto &storage = *static_cast<const NodeFilterMask *>(node->storage);
          Set<Object *> unique;
          for (const int i : IndexRange(storage.items_num)) {
            Object *object = storage.items[i].object;
            if (filter_mask_object_supported(object) && unique.add(object)) {
              objects.append(object);
            }
          }
        }
        else if (node->id && GS(node->id->name) == ID_OB) {
          objects.append(reinterpret_cast<Object *>(node->id));
        }
        if (objects.size() > FILTER_OBJECT_INFO_MAX) {
          inst_.info_append_i18n("Error: Object Mask exceeds 512 objects");
          return black_graph_output();
        }
        for (const int i : objects.index_range()) {
          const char *name = objects[i]->id.name + 2;
          const uint32_t hash = BKE_cryptomatte_hash(name, int(std::strlen(name)));
          filter_object_info_buf_[i].metadata.x = BKE_cryptomatte_hash_to_float(hash);
        }
        filter_object_info_buf_.push_update();
        Texture *target = acquire_graph_texture(
            "FilterGraph.Mask", gpu::TextureFormat::SFLOAT_16, extent, 1);
        PassSimple pass("FilterGraph.ObjectMask");
        pool.dispatches++;
        pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_OBJECT_MASK));
        pass.bind_texture("cryptomatte_tx", &inst_.render_buffers.cryptomatte_tx);
        pass.bind_ubo(FILTER_OBJECT_INFO_BUF_SLOT, &filter_object_info_buf_);
        pass.bind_ubo(FILTER_GRAPH_INPUT_BUF_SLOT, &filter_graph_input_buf_);
        pass.push_constant("object_count", int(objects.size()));
        pass.bind_image("mask_img", target->gpu_texture());
        pass.dispatch(int3((extent.x + 15) / 16, (extent.y + 15) / 16, 1));
        pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
        inst_.manager->submit(pass);
        auto handle = FilterGraphImageHandle::graph_texture(
            target->gpu_texture(), 0, FILTER_GRAPH_SOURCE_DATA);
        result_by_socket.add_overwrite(&node->output_socket(0), handle);
        continue;
      }
      const auto operation = nodes::filter_graph_operation(*node);
      if (!node->is_muted() && operation != nodes::FilterGraphOperation::None) {
        using Op = nodes::FilterGraphOperation;
        const auto input = instance.image_input(node->input_socket(0));
        const bool has_guide = node->input_sockets().size() > 1 &&
                               node->input_socket(1).type == SOCK_IMAGE;
        const auto guide = has_guide ? instance.image_input(node->input_socket(1)) :
                                       FilterGraphImageHandle::null();
        if (input.type == FILTER_TEX_HANDLE_NULL ||
            (ELEM(operation, Op::Extend, Op::Warp) && guide.type == FILTER_TEX_HANDLE_NULL))
        {
          inst_.info_append_i18n("Error: Missing input image on '{}'", node->name);
          return black_graph_output();
        }
        const bool field = ELEM(operation, Op::Gradient, Op::StructureTensor);
        gpu::TextureFormat format = gpu::TextureFormat::SFLOAT_16_16_16_16;
        if (field) {
          format = gpu::TextureFormat::SFLOAT_32_32;
        }
        else if (operation == Op::DilateErode) {
          format = gpu::TextureFormat::SFLOAT_16;
        }
        else if (operation == Op::Extend) {
          format = gpu::TextureFormat::SFLOAT_32_32_32_32;
        }
        if (repeat.checking()) {
          for (const bNodeSocket *output : node->output_sockets()) {
            result_by_socket.add_overwrite(
                output, FilterGraphImageHandle::descriptor(input.extent, format));
          }
          continue;
        }
        const auto source = resample_filter_graph_handle(input, input.extent, true);
        const auto auxiliary = resample_filter_graph_handle(guide, input.extent, true);
        if (!source.is_texture() ||
            (guide.type != FILTER_TEX_HANDLE_NULL && !auxiliary.is_texture()))
        {
          inst_.info_append_i18n("Error: Could not prepare inputs for '{}'", node->name);
          return black_graph_output();
        }
        std::array<Texture *, 2> outputs{};
        const bool data = field || operation == Op::DilateErode;
        for (const int i : node->output_sockets().index_range()) {
          const bNodeSocket *socket = &node->output_socket(i);
          if (!last_use.contains(socket)) {
            continue;
          }
          outputs[i] = acquire_graph_texture("FilterGraph.Operation", format, input.extent, 1);
          const auto result = FilterGraphImageHandle::graph_texture(
              outputs[i]->gpu_texture(),
              0,
              data ? FILTER_GRAPH_SOURCE_DATA : input.source_kind,
              data ? FILTER_GRAPH_ALPHA_MODE_OPACITY : input.alpha_mode);
          result_by_socket.add_overwrite(socket, result);
        }
        const bool luminance = input.source_kind != FILTER_GRAPH_SOURCE_DATA &&
                               GPU_texture_component_len(source.format) >= 3;
        if (!run_image_operation(*node,
                                 values,
                                 source.texture,
                                 source.layer,
                                 auxiliary.texture,
                                 auxiliary.layer,
                                 input.extent,
                                 luminance,
                                 outputs))
        {
          inst_.info_append_i18n("Error: Invalid image processing parameters on '{}'", node->name);
          return black_graph_output();
        }
        continue;
      }
      if (!node->is_muted() && STREQ(node->idname, "EeveeFilterGraphNodeMaskToSDF")) {
        const auto input = instance.image_input(node->input_socket(0));
        const float *threshold = static_cast<const float *>(values.read(node->input_socket(1)));
        if (!threshold || input.type == FILTER_TEX_HANDLE_NULL ||
            math::reduce_max(input.extent) > 32768)
        {
          inst_.info_append_i18n("Error: Mask to SDF requires a mask up to 32768 pixels per side");
          return black_graph_output();
        }
        const gpu::TextureFormat sdf_formats[] = {gpu::TextureFormat::SFLOAT_32,
                                                  gpu::TextureFormat::SFLOAT_32_32};
        if (repeat.checking()) {
          for (const int i : node->output_sockets().index_range()) {
            result_by_socket.add_overwrite(
                &node->output_socket(i),
                FilterGraphImageHandle::descriptor(input.extent, sdf_formats[i]));
          }
          continue;
        }
        const auto mask = resample_filter_graph_handle(input, input.extent, true);
        if (!mask.is_texture()) {
          return black_graph_output();
        }
        std::array<Texture *, 2> outputs{};
        for (const int i : node->output_sockets().index_range()) {
          const bNodeSocket *socket = &node->output_socket(i);
          if (!last_use.contains(socket)) {
            continue;
          }
          outputs[i] = acquire_graph_texture("FilterGraph.SDF", sdf_formats[i], input.extent, 1);
          auto handle = FilterGraphImageHandle::graph_texture(
              outputs[i]->gpu_texture(), 0, FILTER_GRAPH_SOURCE_DATA);
          result_by_socket.add_overwrite(socket, handle);
        }
        compute_sdf(mask.texture, mask.layer, *threshold, mask.extent, outputs);
        continue;
      }
      if (!node->is_muted() && STREQ(node->idname, "EeveeFilterGraphNodeImageTexture")) {
        blender::Image *image = reinterpret_cast<blender::Image *>(node->id);
        if (!image || !ELEM(image->source, IMA_SRC_FILE, IMA_SRC_GENERATED)) {
          inst_.info_append_i18n("Error: Image Texture requires a two-dimensional image");
          return black_graph_output();
        }
        if (!imported_images.contains(image)) {
          ImageUser user{};
          BKE_imageuser_default(&user);
          gpu::Texture *source = BKE_image_acquire_gpu_texture(image, &user);
          if (!source) {
            inst_.info_append_i18n("Error: Could not load Filter Graph image");
            return black_graph_output();
          }
          inst_.manager->hold_texture(source);
          const int2 size(GPU_texture_width(source), GPU_texture_height(source));
          Texture *target = acquire_graph_texture(
              "FilterGraph.Image", gpu::TextureFormat::SFLOAT_32_32_32_32, size, 1);
          target->ensure_layer_views();
          framebuffer_.ensure(GPU_ATTACHMENT_NONE,
                              GPU_ATTACHMENT_TEXTURE_LAYER(target->layer_view(0), 0));
          PassSimple pass("FilterGraph.Image");
          pool.copies++;
          pool.dispatches++;
          pass.state_set(DRW_STATE_WRITE_COLOR);
          pass.framebuffer_set(&framebuffer_);
          pass.shader_set(inst_.shaders.static_shader_get(FILTER_GRAPH_IMAGE_IMPORT));
          pass.bind_texture("image_tx", source);
          pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
          inst_.manager->submit(pass);
          GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
          auto handle = FilterGraphImageHandle::graph_texture(target->gpu_texture());
          if (IMB_colormanagement_space_name_is_data(image->colorspace_settings.name)) {
            handle.source_kind = FILTER_GRAPH_SOURCE_DATA;
          }
          imported_images.add_new(image, handle);
        }
        result_by_socket.add_overwrite(&node->output_socket(0), imported_images.lookup(image));
        continue;
      }
      if (!node->is_muted() &&
          STR_ELEM(node->idname, "EeveeFilterGraphNodeCreateImage", "EeveeFilterGraphNodeResize"))
      {
        const bool resize = STREQ(node->idname, "EeveeFilterGraphNodeResize");
        int2 size = extent;
        if (resize || node->custom1 == 2) {
          const int *width = static_cast<const int *>(values.read(node->input_socket(1)));
          const int *height = static_cast<const int *>(values.read(node->input_socket(2)));
          size = width && height ? int2(*width, *height) : int2(0);
        }
        else if (node->custom1 == 1) {
          size = instance.image_input(node->input_socket(0)).extent;
        }
        if (math::reduce_min(size) < 1 || math::reduce_max(size) > GPU_max_texture_size()) {
          inst_.info_append_i18n("Error: Invalid Filter Graph image dimensions");
          return black_graph_output();
        }
        if (resize) {
          if (repeat.checking()) {
            const auto input = instance.image_input(node->input_socket(0));
            result_by_socket.add_overwrite(&node->output_socket(0),
                                           FilterGraphImageHandle::descriptor(size, input.format));
            continue;
          }
          result_by_socket.add_overwrite(
              &node->output_socket(0),
              resample_filter_graph_handle(instance.image_input(node->input_socket(0)), size));
          continue;
        }
        float4 color;
        const int format = node->custom2 & nodes::filter_graph_format_mask;
        if (!values.parameter(node->input_socket(3), color) || format >= int(ARRAY_SIZE(formats)))
        {
          inst_.info_append_i18n("Error: Invalid Create Image value or format");
          return black_graph_output();
        }
        if (repeat.checking()) {
          result_by_socket.add_overwrite(
              &node->output_socket(0), FilterGraphImageHandle::descriptor(size, formats[format]));
          continue;
        }
        Texture *target = acquire_graph_texture("FilterGraph.Create", formats[format], size, 1);
        GPU_texture_clear(*target, GPU_DATA_FLOAT, color);
        GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
        auto handle = FilterGraphImageHandle::graph_texture(target->gpu_texture());
        if (node->custom2 & nodes::filter_graph_data) {
          handle.source_kind = FILTER_GRAPH_SOURCE_DATA;
        }
        result_by_socket.add_overwrite(&node->output_socket(0), handle);
        continue;
      }
      if (node->type_legacy == GEO_NODE_SWITCH && !node->is_muted()) {
        const bool *condition = static_cast<const bool *>(values.read(node->input_socket(0)));
        if (!condition) {
          inst_.info_append_i18n("Error: Missing Filter Graph switch condition");
          return black_graph_output();
        }
        const bNodeSocket &input = node->input_socket(*condition ? 2 : 1);
        const bNodeSocket &output = node->output_socket(0);
        if (output.type == SOCK_IMAGE) {
          result_by_socket.add_overwrite(&output, instance.image_input(input));
        }
        else if (!values.forward(output, input)) {
          inst_.info_append_i18n("Error: Missing Filter Graph switch value");
          return black_graph_output();
        }
        continue;
      }
      if (!node->output_sockets().is_empty() && node->output_socket(0).type != SOCK_IMAGE) {
        if (repeat.active() && !repeat.checking()) {
          continue;
        }
        if (node->is_muted() || node->is_reroute()) {
          for (const bNodeSocket *output : node->output_sockets()) {
            const bNodeSocket *input = node->is_reroute() ?
                                           node->inputs.first() :
                                           filter_graph_internal_input_for_output(*node, *output);
            if (input && input->type == output->type) {
              values.forward(*output, *input);
            }
          }
        }
        else if (STREQ(node->idname, "EeveeFilterGraphNodeRenderResolution")) {
          values.dimensions(*node, extent);
        }
        else if (STREQ(node->idname, "EeveeFilterGraphNodeImageInfo")) {
          values.dimensions(*node, instance.image_input(node->input_socket(0)).extent);
        }
        else if (!values.evaluate(*node, *inst_.scene)) {
          inst_.info_append_i18n("Error: Could not evaluate Filter Graph value");
          return black_graph_output();
        }
        continue;
      }
      if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_SCENE_COLOR) {
        for (const bNodeSocket *socket : node->output_sockets()) {
          if (STREQ(socket->identifier, "Geometry Line Image")) {
            gpu::Texture *line_tx = inst_.geometry_lines.enabled() ?
                                        inst_.geometry_lines.pass_texture() :
                                        nullptr;
            if (!socket->is_directly_linked()) {
              result_by_socket.add_overwrite(socket, FilterGraphImageHandle::null());
              continue;
            }
            /* Graph image inputs use array textures. Blit the single 2D line layer without a
             * shader or CPU readback, and let the existing graph resampling/alpha path handle it.
             * GPU_texture_copy requires identical texture types on OpenGL. */
            const int2 line_extent = line_tx ? int2(GPU_texture_width(line_tx),
                                                    GPU_texture_height(line_tx)) :
                                               int2(1);
            Texture *line_input_tx = acquire_graph_texture(
                "FilterMaterial.GeometryLines",
                line_tx ? GPU_texture_format(line_tx) : gpu::TextureFormat::SFLOAT_16_16_16_16,
                line_extent,
                1);
            if (line_tx) {
              line_input_tx->ensure_layer_views();
              geometry_line_input_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(line_tx));
              framebuffer_.ensure(GPU_ATTACHMENT_NONE,
                                  GPU_ATTACHMENT_TEXTURE_LAYER(line_input_tx->layer_view(0), 0));
              pool.copies++;
              GPU_framebuffer_blit(geometry_line_input_fb_, 0, framebuffer_, 0, GPU_COLOR_BIT);
            }
            else {
              /* A missing line image means transparent ink. A null graph handle instead resolves
               * to the graph's opaque-black missing-input fallback. */
              const float transparent[4] = {0, 0, 0, 0};
              GPU_texture_clear(line_input_tx->gpu_texture(), GPU_DATA_FLOAT, transparent);
            }
            GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_UPDATE |
                               GPU_BARRIER_TEXTURE_FETCH);
            result_by_socket.add_overwrite(
                socket,
                FilterGraphImageHandle::graph_texture(line_input_tx->gpu_texture(),
                                                      0,
                                                      FILTER_GRAPH_SOURCE_COLOR,
                                                      FILTER_GRAPH_ALPHA_MODE_OPACITY));
            continue;
          }
          result_by_socket.add_overwrite(
              socket, filter_graph_scene_output_handle(*socket, extent, stage_format));
        }
      }
      else if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_AOV_INPUT) {
        for (const bNodeSocket *socket : node->output_sockets()) {
          result_by_socket.add_overwrite(
              socket,
              filter_graph_aov_output_handle(
                  *node,
                  *socket,
                  inst_.render_buffers.data,
                  extent,
                  GPU_texture_format(inst_.render_buffers.rp_color_tx),
                  GPU_texture_format(inst_.render_buffers.rp_value_tx)));
        }
      }
      else if (node->is_muted()) {
        for (const bNodeSocket *output_socket : node->output_sockets()) {
          const bNodeSocket *input_socket = filter_graph_internal_input_for_output(*node,
                                                                                   *output_socket);
          const bNodeLink *input_link = (input_socket != nullptr) ?
                                            filter_graph_socket_used_link(*input_socket) :
                                            nullptr;
          const FilterGraphImageHandle input_handle = (input_link != nullptr) ?
                                                          result_by_socket.lookup_default(
                                                              input_link->fromsock,
                                                              FilterGraphImageHandle::null()) :
                                                          FilterGraphImageHandle::null();
          result_by_socket.add_overwrite(output_socket, input_handle);
        }
      }
      else if (node->is_reroute()) {
        const bNodeSocket *input_socket = node->inputs.first();
        const bNodeLink *input_link = (input_socket != nullptr) ?
                                          filter_graph_socket_used_link(*input_socket) :
                                          nullptr;
        const FilterGraphImageHandle input_handle = (input_link != nullptr) ?
                                                        result_by_socket.lookup_default(
                                                            input_link->fromsock,
                                                            FilterGraphImageHandle::null()) :
                                                        FilterGraphImageHandle::null();
        for (const bNodeSocket *socket : node->output_sockets()) {
          result_by_socket.add_overwrite(socket, input_handle);
        }
      }
      else if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT) {
        if (node->custom1 != stage) {
          continue;
        }
        const NodeEeveeFilterGraphAOVInput *storage =
            static_cast<const NodeEeveeFilterGraphAOVInput *>(node->storage);
        if (storage == nullptr || storage->name[0] == '\0') {
          continue;
        }
        for (const bNodeSocket *socket : node->input_sockets()) {
          const bool is_value_socket = STREQ(socket->identifier, "Value");
          const int aov_index = filter_graph_aov_index_get(
              inst_.render_buffers.data, storage->name, is_value_socket);
          if (aov_index < 0) {
            continue;
          }
          Texture &aov_target_tx = is_value_socket ? inst_.render_buffers.rp_value_tx :
                                                     inst_.render_buffers.rp_color_tx;
          const int layer = is_value_socket ? inst_.render_buffers.data.value_len + aov_index :
                                              inst_.render_buffers.data.color_len + aov_index;
          const bNodeLink *input_link = filter_graph_socket_used_link(*socket);
          if (input_link == nullptr) {
            continue;
          }
          const FilterGraphImageHandle input_handle = result_by_socket.lookup_default(
              input_link->fromsock, FilterGraphImageHandle::null());
          if (input_handle.type == FILTER_TEX_HANDLE_NULL) {
            continue;
          }

          const FilterGraphImageHandle resampled_handle = resample_filter_graph_handle(
              input_handle, extent);
          Texture *graph_input_tx = prepare_filter_graph_inputs({resampled_handle}, extent);
          if (graph_input_tx == nullptr) {
            continue;
          }

          gpu::Shader *resolve_shader = inst_.shaders.static_shader_get(FILTER_GRAPH_RESOLVE);
          if (resolve_shader == nullptr) {
            continue;
          }

          aov_target_tx.ensure_layer_views();
          framebuffer_.ensure(GPU_ATTACHMENT_NONE,
                              GPU_ATTACHMENT_TEXTURE_LAYER(aov_target_tx.layer_view(layer), 0));

          PassSimple pass("FilterMaterial.AOVOutput");
          pool.dispatches++;
          pass.init();
          pass.state_set(DRW_STATE_WRITE_COLOR);
          pass.framebuffer_set(&framebuffer_);
          pass.shader_set(resolve_shader);
          const int resample_mode = filter_graph_resample_mode_for_source(
              resampled_handle.source_kind);
          const GPUSamplerState sampler = (resample_mode == FILTER_GRAPH_RESAMPLE_LINEAR) ?
                                              linear_sampler :
                                              nearest_sampler;
          pass.bind_texture("scene_color_tx", &input_tx, sampler);
          pass.bind_texture("rp_color_tx", &inst_.render_buffers.rp_color_tx, sampler);
          pass.bind_texture("rp_value_tx", &inst_.render_buffers.rp_value_tx);
          pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
          pass.bind_texture("filter_graph_input_tx", graph_input_tx->gpu_texture(), sampler);
          pass.bind_ubo(FILTER_OBJECT_INFO_BUF_SLOT, &filter_object_info_buf_);
          pass.bind_ubo(FILTER_GRAPH_INPUT_BUF_SLOT, &filter_graph_input_buf_);
          pass.bind_resources(inst_.uniform_data);
          pass.push_constant("target_extent", extent);
          pass.push_constant("resolve_mode", FILTER_GRAPH_RESOLVE_RAW);
          pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
          pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
          inst_.manager->submit(pass, view);
          GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
        }
      }
      else if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL) {
        const auto *storage = static_cast<const NodeEeveeFilterGraphFilterMaterial *>(
            node->storage);
        if (!filter_graph_input_counts_valid(*storage)) {
          inst_.info_append_i18n("Error: Filter Pass '{}' exceeds 32 images or 32 parameters",
                                 node->name);
          return black_graph_output();
        }
        const FilterPassEntry *entry = nullptr;
        for (const FilterPassEntry &candidate : entries_) {
          if (candidate.graph_node == node) {
            entry = &candidate;
            break;
          }
        }
        if (entry == nullptr) {
          inst_.info_append_i18n("Error: Filter Pass '{}' requires a compiled Filter Material",
                                 node->name);
          return black_graph_output();
        }

        blender::Material *material = entry->material;
        const int output_count = filter_material_output_count(material);
        if (output_count <= 0) {
          inst_.info_append_i18n("Error: Filter Graph material node has no Filter Output");
          return black_graph_output();
        }
        if (output_count > FILTER_GRAPH_OUTPUT_MAX || output_count > GPU_max_texture_layers()) {
          inst_.info_append_i18n("Error: Filter Pass '{}' exceeds the output layer limit",
                                 node->name);
          return black_graph_output();
        }

        Vector<FilterGraphImageHandle> material_inputs;
        material_inputs.reserve(storage->items_num);
        int2 base_extent = extent;
        if (storage->resolution_basis == 1 && storage->items_num > 0) {
          const std::string identifier = "Image_" + std::to_string(storage->resolution_input);
          const bNodeSocket *reference = node->input_by_identifier(UString(identifier));
          if (reference == nullptr) {
            inst_.info_append_i18n("Error: Filter Graph resolution reference input was removed");
            return black_graph_output();
          }
          const bNodeLink *link = filter_graph_socket_used_link(*reference);
          if (link != nullptr) {
            const FilterGraphImageHandle handle = result_by_socket.lookup_default(
                link->fromsock, FilterGraphImageHandle::null());
            if (handle.extent.x > 0 && handle.extent.y > 0) {
              base_extent = handle.extent;
            }
          }
        }
        if (storage->resolution_basis == 2) {
          base_extent = int2(storage->resolution_width, storage->resolution_height);
        }
        const std::optional<int2> scaled_extent = filter_graph_scaled_extent(
            base_extent, storage->resolution_basis == 2 ? 1.0f : storage->resolution_scale);
        if (!scaled_extent || base_extent.x < 1 || base_extent.y < 1) {
          inst_.info_append_i18n(
              "Error: Filter Graph execution size exceeds GPU limits or is invalid");
          return black_graph_output();
        }
        const int2 pass_extent = *scaled_extent;
        const int format = node->custom2 & nodes::filter_graph_format_mask;
        if (format >= int(ARRAY_SIZE(formats))) {
          inst_.info_append_i18n("Error: Invalid Filter Pass output format");
          return black_graph_output();
        }
        if (repeat.checking()) {
          for (const bNodeSocket *output : node->output_sockets()) {
            result_by_socket.add_overwrite(
                output, FilterGraphImageHandle::descriptor(pass_extent, formats[format]));
          }
          continue;
        }
        if (entry->uses_aov_output && !filter_graph_extent_matches(pass_extent, extent)) {
          inst_.info_append_i18n(
              "Error: Scaled Filter Passes must write AOVs through a Filter Graph AOV Output "
              "node");
          return black_graph_output();
        }
        int parameter_index = 0;
        for (const int i : IndexRange(storage->items_num)) {
          const std::string identifier = "Image_" + std::to_string(storage->items[i].identifier);
          const bNodeSocket *socket = node->input_by_identifier(UString(identifier));
          if (storage->items[i].socket_type() != SOCK_IMAGE) {
            if (!socket ||
                !values.parameter(*socket, filter_graph_input_buf_[parameter_index++].parameter))
            {
              inst_.info_append_i18n("Error: Missing Filter Pass parameter");
              return black_graph_output();
            }
            continue;
          }
          material_inputs.append(socket ? instance.image_input(*socket) :
                                          FilterGraphImageHandle::null());
        }
        /* Pass images occupy the front of the table. SDF nodes use the tail, so that
         * ordinary Image Sample links to the same mask still see the original pixels. */
        const Span<int> sdf_inputs = GPU_material_filter_sdf_inputs(entry->gpumat);
        if (!sdf_inputs.is_empty()) {
          const int image_count = material_inputs.size();
          if (image_count + sdf_inputs.size() > FILTER_GRAPH_INPUT_MAX) {
            inst_.info_append_i18n(
                "Error: Filter Pass images and distance fields exceed the input limit");
            return black_graph_output();
          }
          material_inputs.resize(FILTER_GRAPH_INPUT_MAX, FilterGraphImageHandle::null());
          for (const int i : sdf_inputs.index_range()) {
            const int source = sdf_inputs[i];
            if (source >= image_count || material_inputs[source].type == FILTER_TEX_HANDLE_NULL ||
                math::reduce_max(material_inputs[source].extent) > 32768)
            {
              inst_.info_append_i18n(
                  "Error: Mask to SDF requires a mask up to 32768 pixels per side");
              return black_graph_output();
            }
            const auto mask = resample_filter_graph_handle(
                material_inputs[source], material_inputs[source].extent, true);
            if (!mask.is_texture()) {
              return black_graph_output();
            }
            Texture *distance = acquire_graph_texture(
                "FilterGraph.SDF", gpu::TextureFormat::SFLOAT_32, mask.extent, 1);
            compute_sdf(mask.texture, mask.layer, 0.5f, mask.extent, {distance, nullptr});
            material_inputs[FILTER_GRAPH_INPUT_MAX - 1 - i] =
                FilterGraphImageHandle::graph_texture(
                    distance->gpu_texture(), 0, FILTER_GRAPH_SOURCE_DATA);
          }
        }
        Texture *graph_input_tx = prepare_filter_graph_inputs(material_inputs, pass_extent, true);
        if (graph_input_tx == nullptr) {
          return black_graph_output();
        }

        Vector<const bNodeSocket *> outputs;
        for (const bNodeSocket *socket : node->output_sockets()) {
          if (last_use.contains(socket)) {
            outputs.append(socket);
          }
        }
        if (outputs.is_empty()) {
          continue;
        }
        Texture *target = acquire_graph_texture(
            "FilterMaterial.GraphIntermediate", formats[format], pass_extent, outputs.size());
        /* Attach only live layers. The same compiled material can draw into any float format. */
        for (const int layer : outputs.index_range()) {
          const int output_index = filter_material_output_index_from_socket(material,
                                                                            *outputs[layer]);
          if (output_index < 0 || output_index >= output_count) {
            inst_.info_append_i18n("Error: Invalid Filter Pass output socket");
            return black_graph_output();
          }
          const int begin = queries ? queries->timestamp_write() : -1;
          render_filter_entry(*entry,
                              input_tx,
                              extent,
                              pass_extent,
                              *graph_input_tx,
                              *target,
                              layer,
                              output_index,
                              direct_inputs,
                              view);
          pool.dispatches++;
          if (begin >= 0) {
            intervals.append({node->identifier, begin, queries->timestamp_write()});
          }
          auto handle = FilterGraphImageHandle::graph_texture(target->gpu_texture(), layer);
          if (node->custom2 & nodes::filter_graph_data) {
            handle.source_kind = FILTER_GRAPH_SOURCE_DATA;
          }
          result_by_socket.add_overwrite(outputs[layer], handle);
        }
      }
    }

    gpu::Texture *result = stage_link ? resolve_filter_graph_handle(
                                            instances[0].image_input(*stage_input)) :
                                        input_tx;
    if (pool.profiling) {
      double elapsed_ms = -1.0;
      if (start >= 0) {
        const int end = queries->timestamp_write();
        /* Only explicit profiling requests may stall the draw manager. */
        GPU_finish();
        queries->timestamp_resolve();
        if (end >= 0) {
          queries->timestamp_duration(start, end, elapsed_ms);
        }
        for (const Interval &interval : intervals) {
          double ms;
          if (interval.end >= 0 && queries->timestamp_duration(interval.start, interval.end, ms)) {
            printf("FILTER_PASS node=%d gpu_ms=%.6f\n", interval.node_id, ms);
          }
        }
      }
      Set<uint64_t> compiled;
      for (const FilterPassEntry &entry : entries_) {
        const uint64_t stamp = GPU_material_compilation_timestamp(entry.gpumat);
        if (stamp > previous_shader_timestamp_) {
          compiled.add(stamp);
        }
      }
      previous_shader_timestamp_ = GPU_pass_global_compilation_count();
      printf(
          "FILTER_PROFILE stage=%d size=%dx%d gpu_ms=%.6f peak_live_bytes=%llu "
          "allocations=%d copies=%d resamples=%d shader_compilations=%d dispatches=%d\n",
          int(stage),
          extent.x,
          extent.y,
          elapsed_ms,
          static_cast<unsigned long long>(pool.peak_live_bytes),
          pool.allocations,
          pool.copies,
          pool.resamples,
          int(compiled.size()),
          pool.dispatches);
      fflush(stdout);
    }
    return result;
  }

  return input_tx;
}

}  // namespace blender::eevee
