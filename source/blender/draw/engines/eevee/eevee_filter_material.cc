/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"

#include <cmath>
#include <cstring>
#include <optional>

#include "BLI_hash_c.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_string.hh"
#include "BLI_vector.hh"

#include "BKE_collection.hh"
#include "BKE_cryptomatte.hh"
#include "BKE_image.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"

#include "NOD_filter_graph.hh"

#include "GPU_framebuffer.hh"
#include "GPU_material.hh"
#include "GPU_texture.hh"

#include "eevee_filter_graph.hh"
#include "eevee_filter_material.hh"
#include "eevee_instance.hh"
#include "eevee_shader.hh"

#include "CLG_log.h"
#include <memory>
#include <utility>
#include <vector>

namespace blender::eevee {

static CLG_LogRef LOG = {"eevee.filter_graph"};

static const bNode *filter_material_active_output_node(const bNodeTree &ntree,
                                                       const int output_type);

static bool filter_graph_enabled(const Scene &scene)
{
  return scene.eevee.filter_graph != nullptr;
}

static FilterObjectInfoData filter_object_info_default()
{
  FilterObjectInfoData data;
  data.location = float4(0.0f);
  data.rotation = float4(0.0f);
  data.scale = float4(1.0f, 1.0f, 1.0f, 0.0f);
  data.color = float4(0.0f);
  data.metadata = float4(0.0f);
  return data;
}

static bool filter_material_is_valid(const blender::Material *material)
{
  return material != nullptr && material->eevee_domain == MA_EEVEE_DOMAIN_FILTER &&
         material->nodetree != nullptr;
}

static blender::Material *filter_graph_node_material(const bNode &node)
{
  if (node.id == nullptr || GS(node.id->name) != ID_MA) {
    return nullptr;
  }
  return reinterpret_cast<blender::Material *>(node.id);
}

int filter_material_output_count(const blender::Material *material)
{
  if (!filter_material_is_valid(material)) {
    return 0;
  }
  const bNode *output_node = filter_material_active_output_node(*material->nodetree,
                                                                SH_NODE_OUTPUT_FILTER);
  if (output_node == nullptr) {
    return 0;
  }
  if (output_node->storage == nullptr) {
    return 1;
  }
  const NodeShaderFilterOutput &storage = *static_cast<const NodeShaderFilterOutput *>(
      output_node->storage);
  return storage.items_num > 0 ? storage.items_num : 1;
}

int filter_material_output_index_from_socket(const blender::Material *material,
                                             const bNodeSocket &socket)
{
  if (!filter_material_is_valid(material)) {
    return -1;
  }
  const bNode *output_node = filter_material_active_output_node(*material->nodetree,
                                                                SH_NODE_OUTPUT_FILTER);
  if (output_node == nullptr) {
    return -1;
  }
  if (output_node->storage == nullptr) {
    return STREQ(socket.identifier, "Image") ? 0 : -1;
  }
  const NodeShaderFilterOutput &storage = *static_cast<const NodeShaderFilterOutput *>(
      output_node->storage);
  if (storage.items_num <= 0) {
    return STREQ(socket.identifier, "Image") ? 0 : -1;
  }
  for (const int i : IndexRange(storage.items_num)) {
    const NodeEeveeFilterGraphSocketItem &item = storage.items[i];
    const std::string identifier = item.identifier == 0 ?
                                       "Image" :
                                       "Image_" + std::to_string(item.identifier);
    if (STREQ(socket.identifier, identifier.c_str())) {
      return i;
    }
  }
  return -1;
}

int filter_graph_aov_index_get(const RenderBuffersInfoData &render_pass,
                               const StringRef name,
                               const bool is_value)
{
  if (name.is_empty()) {
    return -1;
  }

  const uint32_t hash = BLI_hash_string(name.data());
  const int start = is_value ? render_pass.aovs.color_len : 0;
  const int len = is_value ? render_pass.aovs.value_len : render_pass.aovs.color_len;
  for (int i = start; i < start + len; i++) {
    if (render_pass.aovs.hash[i / 4][i % 4] == hash) {
      return i - start;
    }
  }
  return -1;
}

bool filter_mask_object_supported(const Object *object)
{
  return object != nullptr && OB_TYPE_IS_GEOMETRY(object->type);
}

static int16_t filter_mask_objects_signature(Span<Object *> objects)
{
  uint32_t hash = 2166136261u;
  for (const Object *object : objects) {
    hash ^= BLI_hash_string(object->id.name + 2);
    hash *= 16777619u;
  }
  return int16_t(hash & 0x7FFFu);
}

Vector<Object *> filter_mask_collection_objects(Collection *collection)
{
  Vector<Object *> objects;
  if (collection == nullptr) {
    return objects;
  }

  Set<Object *> unique_objects;
  FOREACH_COLLECTION_OBJECT_RECURSIVE_BEGIN (collection, object) {
    if (!filter_mask_object_supported(object) || !unique_objects.add(object)) {
      continue;
    }
    objects.append(object);
  }
  FOREACH_COLLECTION_OBJECT_RECURSIVE_END;

  return objects;
}

static bool filter_mask_update_collection_signatures(bNodeTree &ntree,
                                                     Set<const bNodeTree *> &visited)
{
  if (visited.contains(&ntree)) {
    return false;
  }
  visited.add(&ntree);

  bool changed = false;
  for (bNode *node = static_cast<bNode *>(ntree.nodes.first()); node != nullptr; node = node->next)
  {
    if (node->type_legacy == SH_NODE_FILTER_OBJECT_MASK &&
        NodeFilterMaskMode(node->custom1) == SHD_FILTER_MASK_COLLECTION)
    {
      Collection *collection = (node->id != nullptr && GS(node->id->name) == ID_GR) ?
                                   reinterpret_cast<Collection *>(node->id) :
                                   nullptr;
      const Vector<Object *> objects = filter_mask_collection_objects(collection);
      const int16_t signature = filter_mask_objects_signature(objects);
      if (node->custom2 != signature) {
        node->custom2 = signature;
        changed = true;
      }
    }

    if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
      changed |= filter_mask_update_collection_signatures(*reinterpret_cast<bNodeTree *>(node->id),
                                                          visited);
    }
  }

  return changed;
}

struct FilterMaterialAOVUsage {
  Vector<std::string> input_names;
  Vector<std::string> output_names;
};

static void filter_material_add_aov_name(Vector<std::string> &names, const StringRef name)
{
  for (const std::string &existing : names) {
    if (existing == name) {
      return;
    }
  }
  names.append(std::string(name));
}

static StringRef filter_material_aov_node_name(const bNode &node)
{
  if (node.storage == nullptr) {
    return "";
  }
  const NodeShaderOutputAOV *aov = static_cast<const NodeShaderOutputAOV *>(node.storage);
  return aov->name;
}

static void filter_material_collect_aov_usage(const bNodeTree &ntree,
                                              Set<const bNodeTree *> &visited,
                                              FilterMaterialAOVUsage &r_usage)
{
  if (visited.contains(&ntree)) {
    return;
  }
  visited.add(&ntree);

  for (const bNode *node = static_cast<const bNode *>(ntree.nodes.first()); node != nullptr;
       node = node->next)
  {
    if (node->type_legacy == SH_NODE_INPUT_AOV) {
      const StringRef aov_name = filter_material_aov_node_name(*node);
      if (!aov_name.is_empty()) {
        filter_material_add_aov_name(r_usage.input_names, aov_name);
      }
    }
    else if (node->type_legacy == SH_NODE_OUTPUT_AOV) {
      const StringRef aov_name = filter_material_aov_node_name(*node);
      if (!aov_name.is_empty()) {
        filter_material_add_aov_name(r_usage.output_names, aov_name);
      }
    }
    if (node->type_legacy == NODE_GROUP && node->id != nullptr) {
      filter_material_collect_aov_usage(
          *reinterpret_cast<const bNodeTree *>(node->id), visited, r_usage);
    }
  }
}

static Vector<std::string> filter_material_collect_conflicting_aov_names(
    const FilterMaterialAOVUsage &usage)
{
  Vector<std::string> conflicts;
  for (const std::string &input_name : usage.input_names) {
    for (const std::string &output_name : usage.output_names) {
      if (input_name == output_name) {
        conflicts.append(input_name);
        break;
      }
    }
  }
  return conflicts;
}

static bool filter_material_scene_sources_complete(const bool uses_scene_depth,
                                                   const bool uses_scene_normal,
                                                   const bool uses_scene_position,
                                                   const bool uses_cryptomatte_object)
{
  return uses_scene_depth && uses_scene_normal && uses_scene_position && uses_cryptomatte_object;
}

static const bNode *filter_material_active_output_node(const bNodeTree &ntree,
                                                       const int output_type)
{
  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy == output_type && (node->flag & NODE_DO_OUTPUT) && !node->is_muted()) {
      return node;
    }
  }
  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy == output_type && !node->is_muted()) {
      return node;
    }
  }
  return nullptr;
}

static void filter_material_collect_scene_sources_from_socket(
    const bNodeTree &ntree,
    const bNodeSocket *root_socket,
    Set<const bNodeTree *> &active_trees,
    Map<const bNodeTree *, const bNode *> &group_node_by_tree,
    bool &r_uses_scene_depth,
    bool &r_uses_scene_normal,
    bool &r_uses_scene_position,
    bool &r_uses_cryptomatte_object);

static void filter_material_collect_scene_source_node(const bNode &node,
                                                      const bNodeSocket *output_socket,
                                                      bool &r_uses_scene_depth,
                                                      bool &r_uses_scene_normal,
                                                      bool &r_uses_scene_position,
                                                      bool &r_uses_cryptomatte_object)
{
  if (node.type_legacy == SH_NODE_SCENE_COLOR) {
    if (output_socket == nullptr) {
      return;
    }
    const bool legacy_sample_output = STREQ(output_socket->identifier, "Color") ||
                                      STREQ(output_socket->identifier, "Alpha");
    if (std::strcmp(output_socket->identifier, "Depth Image") == 0 ||
        (node.custom1 == SHD_SCENE_SOURCE_DEPTH && legacy_sample_output))
    {
      r_uses_scene_depth = true;
    }
    else if (std::strcmp(output_socket->identifier, "Normal Image") == 0 ||
             (node.custom1 == SHD_SCENE_SOURCE_NORMAL && legacy_sample_output))
    {
      r_uses_scene_normal = true;
    }
    else if (std::strcmp(output_socket->identifier, "Position Image") == 0 ||
             (node.custom1 == SHD_SCENE_SOURCE_POSITION && legacy_sample_output))
    {
      r_uses_scene_position = true;
    }
  }
  else if (node.type_legacy == SH_NODE_FILTER_OBJECT_MASK) {
    r_uses_cryptomatte_object = true;
  }
}

static void filter_material_collect_scene_sources_from_node(
    const bNodeTree &ntree,
    const bNode *node,
    const bNodeSocket *output_socket,
    Set<const bNodeTree *> &active_trees,
    Map<const bNodeTree *, const bNode *> &group_node_by_tree,
    bool &r_uses_scene_depth,
    bool &r_uses_scene_normal,
    bool &r_uses_scene_position,
    bool &r_uses_cryptomatte_object)
{
  if (node == nullptr || node->is_muted() ||
      filter_material_scene_sources_complete(r_uses_scene_depth,
                                             r_uses_scene_normal,
                                             r_uses_scene_position,
                                             r_uses_cryptomatte_object))
  {
    return;
  }

  if (node->type_legacy == NODE_GROUP) {
    const bNodeTree *group_tree = reinterpret_cast<const bNodeTree *>(node->id);
    if (group_tree == nullptr || output_socket == nullptr) {
      return;
    }

    const bNode *group_output_node = filter_material_active_output_node(*group_tree,
                                                                        NODE_GROUP_OUTPUT);
    if (group_output_node == nullptr) {
      return;
    }

    const bNodeSocket *group_output_input = group_output_node->input_by_identifier(
        UString(output_socket->identifier));
    const bNode *previous_group_node = group_node_by_tree.lookup_default(group_tree, nullptr);
    group_node_by_tree.add_overwrite(group_tree, node);
    filter_material_collect_scene_sources_from_socket(*group_tree,
                                                      group_output_input,
                                                      active_trees,
                                                      group_node_by_tree,
                                                      r_uses_scene_depth,
                                                      r_uses_scene_normal,
                                                      r_uses_scene_position,
                                                      r_uses_cryptomatte_object);
    if (previous_group_node != nullptr) {
      group_node_by_tree.add_overwrite(group_tree, previous_group_node);
    }
    else {
      group_node_by_tree.remove(group_tree);
    }
    return;
  }

  if (node->type_legacy == NODE_GROUP_INPUT) {
    const bNode *group_node = group_node_by_tree.lookup_default(&ntree, nullptr);
    if (group_node == nullptr || output_socket == nullptr) {
      return;
    }

    if (const bNodeSocket *group_input = group_node->input_by_identifier(
            UString(output_socket->identifier)))
    {
      const bNodeTree &owner_tree = group_node->owner_tree();
      owner_tree.ensure_topology_cache();
      for (const bNodeLink *link : group_input->directly_linked_links()) {
        if (!link->is_used()) {
          continue;
        }
        filter_material_collect_scene_sources_from_node(owner_tree,
                                                        link->fromnode,
                                                        link->fromsock,
                                                        active_trees,
                                                        group_node_by_tree,
                                                        r_uses_scene_depth,
                                                        r_uses_scene_normal,
                                                        r_uses_scene_position,
                                                        r_uses_cryptomatte_object);
        if (filter_material_scene_sources_complete(r_uses_scene_depth,
                                                   r_uses_scene_normal,
                                                   r_uses_scene_position,
                                                   r_uses_cryptomatte_object))
        {
          break;
        }
      }
    }
    return;
  }

  filter_material_collect_scene_source_node(*node,
                                            output_socket,
                                            r_uses_scene_depth,
                                            r_uses_scene_normal,
                                            r_uses_scene_position,
                                            r_uses_cryptomatte_object);

  for (const bNodeSocket *socket : node->input_sockets()) {
    for (const bNodeLink *link : socket->directly_linked_links()) {
      if (!link->is_used()) {
        continue;
      }
      filter_material_collect_scene_sources_from_node(ntree,
                                                      link->fromnode,
                                                      link->fromsock,
                                                      active_trees,
                                                      group_node_by_tree,
                                                      r_uses_scene_depth,
                                                      r_uses_scene_normal,
                                                      r_uses_scene_position,
                                                      r_uses_cryptomatte_object);
      if (filter_material_scene_sources_complete(r_uses_scene_depth,
                                                 r_uses_scene_normal,
                                                 r_uses_scene_position,
                                                 r_uses_cryptomatte_object))
      {
        return;
      }
    }
  }
}

static void filter_material_collect_scene_sources_from_socket(
    const bNodeTree &ntree,
    const bNodeSocket *root_socket,
    Set<const bNodeTree *> &active_trees,
    Map<const bNodeTree *, const bNode *> &group_node_by_tree,
    bool &r_uses_scene_depth,
    bool &r_uses_scene_normal,
    bool &r_uses_scene_position,
    bool &r_uses_cryptomatte_object)
{
  if (root_socket == nullptr || active_trees.contains(&ntree)) {
    return;
  }

  ntree.ensure_topology_cache();
  active_trees.add(&ntree);
  for (const bNodeLink *link : root_socket->directly_linked_links()) {
    if (!link->is_used()) {
      continue;
    }
    filter_material_collect_scene_sources_from_node(ntree,
                                                    link->fromnode,
                                                    link->fromsock,
                                                    active_trees,
                                                    group_node_by_tree,
                                                    r_uses_scene_depth,
                                                    r_uses_scene_normal,
                                                    r_uses_scene_position,
                                                    r_uses_cryptomatte_object);
    if (filter_material_scene_sources_complete(r_uses_scene_depth,
                                               r_uses_scene_normal,
                                               r_uses_scene_position,
                                               r_uses_cryptomatte_object))
    {
      break;
    }
  }
  active_trees.remove(&ntree);
}

static void filter_material_collect_scene_sources_from_output(
    const bNodeTree &ntree,
    const bNode &output_node,
    Set<const bNodeTree *> &active_trees,
    Map<const bNodeTree *, const bNode *> &group_node_by_tree,
    bool &r_uses_scene_depth,
    bool &r_uses_scene_normal,
    bool &r_uses_scene_position,
    bool &r_uses_cryptomatte_object)
{
  for (const bNodeSocket *socket : output_node.input_sockets()) {
    filter_material_collect_scene_sources_from_socket(ntree,
                                                      socket,
                                                      active_trees,
                                                      group_node_by_tree,
                                                      r_uses_scene_depth,
                                                      r_uses_scene_normal,
                                                      r_uses_scene_position,
                                                      r_uses_cryptomatte_object);
    if (filter_material_scene_sources_complete(r_uses_scene_depth,
                                               r_uses_scene_normal,
                                               r_uses_scene_position,
                                               r_uses_cryptomatte_object))
    {
      return;
    }
  }
}

static void filter_material_collect_scene_sources(const bNodeTree &ntree,
                                                  bool &r_uses_scene_depth,
                                                  bool &r_uses_scene_normal,
                                                  bool &r_uses_scene_position,
                                                  bool &r_uses_cryptomatte_object)
{
  Set<const bNodeTree *> active_trees;
  Map<const bNodeTree *, const bNode *> group_node_by_tree;

  if (const bNode *output_node = filter_material_active_output_node(ntree, SH_NODE_OUTPUT_FILTER))
  {
    filter_material_collect_scene_sources_from_output(ntree,
                                                      *output_node,
                                                      active_trees,
                                                      group_node_by_tree,
                                                      r_uses_scene_depth,
                                                      r_uses_scene_normal,
                                                      r_uses_scene_position,
                                                      r_uses_cryptomatte_object);
    if (filter_material_scene_sources_complete(r_uses_scene_depth,
                                               r_uses_scene_normal,
                                               r_uses_scene_position,
                                               r_uses_cryptomatte_object))
    {
      return;
    }
  }

  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy != SH_NODE_OUTLINE_CONTROL || node->is_muted()) {
      continue;
    }
    filter_material_collect_scene_sources_from_output(ntree,
                                                      *node,
                                                      active_trees,
                                                      group_node_by_tree,
                                                      r_uses_scene_depth,
                                                      r_uses_scene_normal,
                                                      r_uses_scene_position,
                                                      r_uses_cryptomatte_object);
    if (filter_material_scene_sources_complete(r_uses_scene_depth,
                                               r_uses_scene_normal,
                                               r_uses_scene_position,
                                               r_uses_cryptomatte_object))
    {
      return;
    }
  }
}

void FilterMaterialModule::init()
{
  channels = {};
  uses_scene_depth_ = false;
  uses_scene_normal_ = false;
  uses_scene_position_ = false;
  uses_cryptomatte_object_ = false;
  needs_object_mask_ = false;
  uses_aov_ = false;
  used_aov_names_.clear();

  if (filter_graph_enabled(*inst_.scene)) {
    bNodeTree *filter_graph = inst_.scene->eevee.filter_graph;
    filter_graph->ensure_topology_cache();
    Vector<const bNode *> dependencies;
    for (const int stage : {SCE_EEVEE_FILTER_STAGE_BEFORE_VOLUME_FOG,
                            SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX,
                            SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD,
                            SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE})
    {
      if (!filter_graph_stage_dependency_order_get(
              *filter_graph, SceneEEVEEFilterExecutionStage(stage), dependencies, &channels))
      {
        dependencies.clear();
        break;
      }
    }
    /* Scene Input only needs per-sample buffers, not additional Film accumulation layers. */
    /* Painting and Image.pixels changes can bypass the depsgraph. Revisions are global
     * monotonic counters, so a changed input always advances the maximum. */
    uint64_t revision = 0;
    Set<blender::Image *> images;
    for (const bNode *node : dependencies) {
      if (inst_.is_viewport() && !node->is_muted() && node->id &&
          STREQ(node->idname, "EeveeFilterGraphNodeImageTexture"))
      {
        auto *image = reinterpret_cast<blender::Image *>(node->id);
        if (images.add(image)) {
          revision = std::max(revision, BKE_image_partial_update_revision(image));
        }
      }
      if (node->type_legacy == SH_NODE_FILTER_OBJECT_MASK && !node->is_muted()) {
        needs_object_mask_ = true;
      }
      if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_AOV_INPUT && !node->is_muted()) {
        const NodeEeveeFilterGraphAOVInput *storage =
            static_cast<const NodeEeveeFilterGraphAOVInput *>(node->storage);
        if (storage != nullptr && storage->name[0] != '\0') {
          filter_material_add_aov_name(used_aov_names_, storage->name);
          uses_aov_ = true;
        }
      }
      if (node->type_legacy == EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT && !node->is_muted()) {
        const NodeEeveeFilterGraphAOVInput *storage =
            static_cast<const NodeEeveeFilterGraphAOVInput *>(node->storage);
        if (storage != nullptr && storage->name[0] != '\0') {
          filter_material_add_aov_name(used_aov_names_, storage->name);
          uses_aov_ = true;
        }
      }
      if (node->type_legacy != EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL || node->is_muted()) {
        continue;
      }
      blender::Material *material = filter_graph_node_material(*node);
      if (!filter_material_is_valid(material)) {
        continue;
      }
      filter_material_collect_scene_sources(*material->nodetree,
                                            uses_scene_depth_,
                                            uses_scene_normal_,
                                            uses_scene_position_,
                                            uses_cryptomatte_object_);
      Set<const bNodeTree *> aov_visited;
      FilterMaterialAOVUsage aov_usage;
      filter_material_collect_aov_usage(*material->nodetree, aov_visited, aov_usage);
      for (const std::string &aov_name : aov_usage.input_names) {
        filter_material_add_aov_name(used_aov_names_, aov_name);
      }
      for (const std::string &aov_name : aov_usage.output_names) {
        filter_material_add_aov_name(used_aov_names_, aov_name);
      }
      uses_aov_ |= !aov_usage.input_names.is_empty() || !aov_usage.output_names.is_empty();
    }
    if (revision != image_revision_) {
      image_revision_ = revision;
      inst_.sampling.reset();
    }
    return;
  }
}

bool FilterMaterialModule::uses_aov() const
{
  if (uses_aov_) {
    return true;
  }
  for (const FilterPassEntry &entry : entries_) {
    if (entry.gpumat != nullptr && GPU_material_flag_get(entry.gpumat, GPU_MATFLAG_AOV)) {
      return true;
    }
  }
  return false;
}

bool FilterMaterialModule::uses_aov_name(const char *name) const
{
  if (name == nullptr || name[0] == '\0') {
    return false;
  }
  for (const std::string &aov_name : used_aov_names_) {
    if (aov_name == name) {
      return true;
    }
  }
  return false;
}

void FilterMaterialModule::update_filter_object_mask_buffer(GPUMaterial *gpumat)
{
  for (FilterObjectInfoData &entry : filter_object_info_buf_) {
    entry = filter_object_info_default();
  }

  const int material_object_count = GPU_material_filter_object_info_count(gpumat);
  const int material_mask_count = GPU_material_filter_mask_object_count(gpumat);
  const int object_count = min_ii(material_object_count + material_mask_count,
                                  FILTER_OBJECT_INFO_MAX);
  for (int index = 0; index < object_count; index++) {
    Object *object = (index < material_object_count) ?
                         GPU_material_filter_object_info_get(gpumat, index) :
                         GPU_material_filter_mask_object_get(gpumat,
                                                             index - material_object_count);
    if (object == nullptr) {
      continue;
    }

    FilterObjectInfoData &entry = filter_object_info_buf_[index];
    const char *name = object->id.name + 2;
    const uint32_t hash = BKE_cryptomatte_hash(name, int(std::strlen(name)));
    entry.metadata = float4(BKE_cryptomatte_hash_to_float(hash), 0.0f, 0.0f, 0.0f);
  }

  filter_object_info_buf_.push_update();
}

bool FilterMaterialModule::sync_pass_entry(blender::Material *material, FilterPassEntry &entry,
                                           bNodeTree *tree, uint32_t stage, int extra_inputs)
{
  if (!tree && !filter_material_is_valid(material)) {
    return false;
  }

  tree = tree ? tree : material->nodetree;
  Set<const bNodeTree *> visited;
  const bool collection_signature_changed = filter_mask_update_collection_signatures(
      *tree, visited);
  if (collection_signature_changed) {
    GPU_material_free(&material->gpumaterial);
  }

  GPUMaterial *gpumat = inst_.shaders.material_shader_get(material,
                                                          tree,
                                                          MAT_PIPE_FILTER,
                                                          MAT_GEOM_WORLD,
                                                          MAT_PROBE_NONE,
                                                          false,
                                                          nullptr,
                                                          false, false,
                                                          stage ? &inst_.materials.node_tree_info_get(material) : nullptr,
                                                          false, false, stage, extra_inputs);

  bool shader_queued = false;
  bool optimize_queued = false;
  bool material_failed = false;
  const char *material_name = material->id.name + 2;

  if (gpumat == nullptr) {
    material_failed = true;
    inst_.telemetry.material_sync_add(
        shader_queued, optimize_queued, false, material_failed, material_name);
    inst_.info_append_i18n("Error: Filter Material '{}' did not compile", material_name);
    return false;
  }

  inst_.render_textures.material_sync(gpumat, false);
  inst_.materials.expression_diagnostics_publish(gpumat);

  const GPUMaterialStatus status = GPU_material_status(gpumat);
  switch (status) {
    case GPU_MAT_SUCCESS: {
      if (GPU_material_optimization_status(gpumat) == GPU_MAT_OPTIMIZATION_QUEUED) {
        inst_.materials.queued_optimize_shaders_count++;
        optimize_queued = true;
      }
      break;
    }
    case GPU_MAT_QUEUED: {
      inst_.materials.queued_shaders_count++;
      shader_queued = true;
      inst_.telemetry.material_sync_add(
          shader_queued, optimize_queued, false, material_failed, material_name);
      return false;
    }
    case GPU_MAT_FAILED:
    default: {
      material_failed = true;
      inst_.telemetry.material_sync_add(
          shader_queued, optimize_queued, false, material_failed, material_name);
      inst_.info_append_i18n("Error: Filter Material '{}' failed to compile", material_name);
      return false;
    }
  }

  if (!GPU_material_has_filter_output(gpumat)) {
    material_failed = true;
    inst_.telemetry.material_sync_add(
        shader_queued, optimize_queued, false, material_failed, material_name);
    inst_.info_append_i18n("Error: Filter Material '{}' has no Filter Output", material_name);
    return false;
  }

  inst_.telemetry.material_sync_add(
      shader_queued, optimize_queued, false, material_failed, material_name);
  inst_.manager->register_material_resources(gpumat);

  visited.clear();
  FilterMaterialAOVUsage aov_usage;
  filter_material_collect_aov_usage(*tree, visited, aov_usage);

  entry.material = material;
  entry.gpumat = gpumat;
  entry.uses_aov_input = !aov_usage.input_names.is_empty();
  entry.uses_aov_output = !stage && !aov_usage.output_names.is_empty();
  entry.uses_filter_object_mask = GPU_material_filter_object_info_count(gpumat) > 0 ||
                                  GPU_material_filter_mask_object_count(gpumat) > 0;
  entry.conflicting_aov_names = filter_material_collect_conflicting_aov_names(aov_usage);
  return true;
}

GPUMaterial *FilterMaterialModule::sync_local_pass(blender::Material *material, bNodeTree *tree,
                                                    uint32_t stage, int extra_inputs)
{
  FilterPassEntry entry;
  if (!sync_pass_entry(material, entry, tree, stage, extra_inputs)) {
    return nullptr;
  }
  if (entry.uses_aov_output) {
    inst_.info_append_i18n("NPR Pass: AOV writes require geometry execution");
    return nullptr;
  }
  return entry.gpumat;
}

void FilterMaterialModule::begin_sync()
{
  entries_.clear();
  uses_scene_time_ = false;
  if (filter_graph_enabled(*inst_.scene)) {
    inst_.scene->eevee.filter_graph->ensure_topology_cache();
  }
  bool has_active_stage = false;
  for (int stage = 0; stage < graph_texture_pools_.size(); stage++) {
    if (!has_stage_entries(SceneEEVEEFilterExecutionStage(stage))) {
      if (!graph_texture_pools_[stage].entries.empty()) {
        CLOG_DEBUG(&LOG, "Release inactive stage: stage=%d", stage);
      }
      graph_texture_pools_[stage].entries.clear();
    }
    else {
      has_active_stage = true;
    }
  }
  if (!has_active_stage) {
    graph_input_fbs_.clear();
    ping_tx_.free();
    pong_tx_.free();
    graph_black_tx_.free();
  }

  if (filter_graph_enabled(*inst_.scene)) {
    bNodeTree *filter_graph = inst_.scene->eevee.filter_graph;
    filter_graph->ensure_topology_cache();
    blender::nodes::filter_graph_sync_filter_pass_interfaces_from_materials(*filter_graph);
    Vector<const bNode *> dependencies;
    for (const int stage : {SCE_EEVEE_FILTER_STAGE_BEFORE_VOLUME_FOG,
                            SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX,
                            SCE_EEVEE_FILTER_STAGE_BEFORE_DEPTH_OF_FIELD,
                            SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE})
    {
      if (!filter_graph_stage_dependency_order_get(
              *filter_graph, SceneEEVEEFilterExecutionStage(stage), dependencies))
      {
        dependencies.clear();
        break;
      }
    }
    Set<const bNode *> synced_nodes;
    for (const bNode *node : dependencies) {
      uses_scene_time_ |= node->type_legacy == GEO_NODE_INPUT_SCENE_TIME;
      if (node->type_legacy != EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL || node->is_muted()) {
        continue;
      }
      const auto *storage = static_cast<const NodeEeveeFilterGraphFilterMaterial *>(node->storage);
      if (!synced_nodes.add(node) || !filter_graph_input_counts_valid(*storage)) {
        continue;
      }

      FilterPassEntry entry;
      entry.graph_node = node;
      blender::Material *material = filter_graph_node_material(*node);
      if (!sync_pass_entry(material, entry)) {
        continue;
      }

      uses_scene_time_ |= GPU_material_is_time_dependent(entry.gpumat);
      entries_.append(entry);
    }
    return;
  }
}

void FilterMaterialModule::bind_filter_resources(PassSimple &pass)
{
  pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
  pass.bind_texture("cryptomatte_tx", &inst_.render_buffers.cryptomatte_tx);
  pass.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
  pass.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_ubo(FILTER_OBJECT_INFO_BUF_SLOT, &filter_object_info_buf_);
  pass.bind_ubo(FILTER_GRAPH_INPUT_BUF_SLOT, &filter_graph_input_buf_);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.render_textures);
  pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
}

void FilterMaterialModule::render_local_pass(draw::View &view, GPUMaterial *material,
                                             gpu::Texture *snapshot,
                                             Span<FilterGraphInputHandleData> inputs,
                                             Texture &source, Texture &target, gpu::Texture *coverage,
                                             gpu::Texture *offsets, int2 origin, int2 resolution, float4 grid,
                                             NPRRegionTiles &tiles, Span<gpu::Texture *> region_inputs,
                                             Span<gpu::Texture *> additional_inputs)
{
  for (const int i : inputs.index_range()) {
    filter_graph_input_buf_[i] = inputs[i];
  }
  filter_graph_input_buf_.push_update();
  const GPUSamplerState linear_sampler = {GPU_SAMPLER_FILTERING_LINEAR};
  const GPUSamplerState transparent_border = {GPU_SAMPLER_FILTERING_LINEAR,
                                              GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER,
                                              GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER};
  local_fb_.ensure(resolution);
  PassSimple pass = {"NPR.Capture"};
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
  pass.framebuffer_set(&local_fb_);
  pass.material_set(*inst_.manager, material);
  if (GPU_material_npr_features_get(material) & GPU_MAT_NPR_DEFERRED_LIGHT) {
    inst_.pipelines.deferred.bind_local_lighting(pass);
  }
  pass.push_constant("filter_pass_size", resolution);
  pass.push_constant("filter_local_origin", origin);
  pass.push_constant("filter_capture_grid", grid);
  for (const int i : region_inputs.index_range()) {
    char name[32];
    SNPRINTF(name, "npr_region_%d_tx", i);
    pass.bind_texture(name, region_inputs[i]);
  }
  pass.bind_texture("filter_coverage_tx", coverage);
  pass.bind_texture("filter_origin_tx", offsets);
  pass.bind_texture("filter_normal_tx", &inst_.render_buffers.prepass_normal_tx);
  pass.bind_texture("scene_color_tx", &snapshot, linear_sampler);
  pass.bind_texture("rp_color_tx", &inst_.render_buffers.rp_color_tx, linear_sampler);
  pass.bind_texture("rp_value_tx", &inst_.render_buffers.rp_value_tx);
  pass.bind_texture("filter_graph_input_tx", source.gpu_texture(), transparent_border);
  for (const int i : additional_inputs.index_range()) {
    char name[32];
    SNPRINTF(name, "npr_input_%d_tx", i);
    pass.bind_texture(name, additional_inputs[i], transparent_border);
  }
  pass.bind_image(FILTER_GRAPH_OUTPUT_IMG_SLOT, &target);
  bind_filter_resources(pass);
  pass.bind_ssbo("npr_tiles", &tiles.active);
  pass.push_constant("npr_target_size", resolution);
  pass.push_constant("npr_resource_id", int(tiles.resource_id));
  pass.draw_procedural_indirect(GPU_PRIM_TRIS, tiles.command);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  inst_.manager->submit(pass, view);
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_SHADER_IMAGE_ACCESS);
}

void FilterMaterialModule::render_filter_entry(const FilterPassEntry &entry,
                                               gpu::Texture *scene_color_tx,
                                               int2 extent,
                                               int2 pass_extent,
                                               Texture &graph_input_tx,
                                               Texture &output_tx,
                                               int layer,
                                               int output_index,
                                               const std::array<gpu::Texture *, 4> &direct_inputs,
                                               draw::View &view)
{
  const GPUSamplerState linear_sampler = {GPU_SAMPLER_FILTERING_LINEAR};
  gpu::Texture *aov_color_tx = inst_.render_buffers.rp_color_tx;
  gpu::Texture *aov_value_tx = inst_.render_buffers.rp_value_tx;
  /* Snapshots only live for this pass. Reuse their storage in subsequent passes/stages. */
  TextureFromPool aov_color_snapshot_tx("FilterMaterial.AOVColorSnapshot");
  TextureFromPool aov_value_snapshot_tx("FilterMaterial.AOVValueSnapshot");

  if (!entry.conflicting_aov_names.is_empty()) {
    bool snapshot_color = false;
    bool snapshot_value = false;
    for (const std::string &aov_name : entry.conflicting_aov_names) {
      snapshot_color |= filter_graph_aov_index_get(inst_.render_buffers.data, aov_name, false) >=
                        0;
      snapshot_value |= filter_graph_aov_index_get(inst_.render_buffers.data, aov_name, true) >= 0;
    }
    if (snapshot_color) {
      aov_color_snapshot_tx.acquire_2d_array(
          extent,
          GPU_texture_layer_count(inst_.render_buffers.rp_color_tx),
          GPU_texture_format(inst_.render_buffers.rp_color_tx),
          GPU_TEXTURE_USAGE_GENERAL);
      GPU_texture_copy(aov_color_snapshot_tx, inst_.render_buffers.rp_color_tx);
      graph_texture_pools_[active_graph_texture_pool_].copies++;
      aov_color_tx = aov_color_snapshot_tx;
    }
    if (snapshot_value) {
      aov_value_snapshot_tx.acquire_2d_array(
          extent,
          GPU_texture_layer_count(inst_.render_buffers.rp_value_tx),
          GPU_texture_format(inst_.render_buffers.rp_value_tx),
          GPU_TEXTURE_USAGE_GENERAL);
      GPU_texture_copy(aov_value_snapshot_tx, inst_.render_buffers.rp_value_tx);
      graph_texture_pools_[active_graph_texture_pool_].copies++;
      aov_value_tx = aov_value_snapshot_tx;
    }
    if (snapshot_color || snapshot_value) {
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                         GPU_BARRIER_SHADER_IMAGE_ACCESS);
    }
  }

  output_tx.ensure_layer_views();
  framebuffer_.ensure(GPU_ATTACHMENT_NONE,
                      GPU_ATTACHMENT_TEXTURE_LAYER(output_tx.layer_view(layer), 0));

  PassSimple pass = {"FilterMaterial.Pass"};
  /* The 5.3 world vertex entry uses zero-to-one clip coordinates. */
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
  pass.framebuffer_set(&framebuffer_);
  if (entry.uses_filter_object_mask) {
    update_filter_object_mask_buffer(entry.gpumat);
  }
  pass.material_set(*inst_.manager, entry.gpumat);
  pass.bind_texture("scene_color_tx", &scene_color_tx, linear_sampler);
  pass.bind_texture("rp_color_tx", &aov_color_tx, linear_sampler);
  pass.bind_texture("rp_value_tx", &aov_value_tx);
  pass.bind_texture("filter_graph_input_tx", graph_input_tx.gpu_texture(), linear_sampler);
  for (int i = 0; i < int(direct_inputs.size()); i++) {
    gpu::Texture *texture = direct_inputs[i] ? direct_inputs[i] : graph_input_tx.gpu_texture();
    pass.bind_texture(20 + i, texture, linear_sampler);
  }
  pass.push_constant("filter_pass_size", pass_extent);
  pass.push_constant("filter_output_index", output_index);
  pass.push_constant("filter_output_data",
                     (entry.graph_node->custom2 & nodes::filter_graph_data) != 0);
  bind_filter_resources(pass);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  inst_.manager->submit(pass, view);
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
}

}  // namespace blender::eevee
