/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <limits>
#include <optional>
#include <string>
#include <type_traits>

#include <fmt/format.h>

#include "BLI_enum_flags.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_memory_utils.hh"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"
#include "BLI_string_utf8.hh"
#include "BLI_string_utils.hh"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "DNA_layer_types.h"
#include "DNA_node_types.h"
#include "DNA_object_enums.h"
#include "DNA_scene_types.h"
#include "DNA_space_types.h"
#include "DNA_view3d_types.h"
#include "DNA_windowmanager_types.h"

#include "RNA_access.hh"
#include "RNA_path.hh"
#include "RNA_prototypes.hh"

#include "BLO_read_write.hh"

#include "BKE_anim_data.hh"
#include "BKE_animsys.hh"
#include "BKE_compositor.hh"
#include "BKE_compute_context_cache.hh"
#include "BKE_compute_contexts.hh"
#include "BKE_context.hh"
#include "BKE_cryptomatte.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_query.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_zones.hh"
#include "BKE_type_conversions.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_query.hh"

#include "WM_api.hh"

#include "RE_pipeline.h"

#include "IMB_imbuf.hh"

#include "NOD_dependencies.hh"
#include "NOD_geo_index_switch.hh"
#include "NOD_geo_menu_switch.hh"
#include "NOD_menu_value.hh"

namespace blender::bke::compositor {

/* --------------------------------------------------------------------
 * Cache.
 */

Cache::~Cache()
{
  this->clear_frames();
}

ImBuf *Cache::get_frame(const int frame_number, const int view_identifier)
{
  std::scoped_lock lock{frames_mutex_};
  const FrameKey key = FrameKey(frame_number, view_identifier);
  ImBuf *cached_frame = this->frames_.lookup_try(key).value_or(nullptr);
  if (!cached_frame) {
    return nullptr;
  }

  IMB_refImBuf(cached_frame);
  return cached_frame;
}

void Cache::add_frame(const int frame_number, const int view_identifier, ImBuf *image_buffer)
{
  std::scoped_lock lock{frames_mutex_};
  /* First evict frames if needed to maintain the memory cache limit. In almost all cases, the
   * while loop will run exactly once, since the images in the cache will almost always have the
   * same size, so one goes out, one goes in. So we needn't worry about performance. */
  const int64_t cache_limit = size_t(U.memcachelimit) * 1024 * 1024;
  const int64_t image_size = IMB_get_size_in_memory(image_buffer);
  while (!this->frames_.is_empty() && this->size() + image_size > cache_limit) {
    this->evict_frame(frame_number);
  }

  this->frames_.add_new(FrameKey(frame_number, view_identifier), image_buffer);
}

void Cache::clear_frames()
{
  std::scoped_lock lock{frames_mutex_};
  for (ImBuf *image_buffer : this->frames_.values()) {
    IMB_freeImBuf(image_buffer);
  }
  this->frames_.clear();
}

Vector<Cache::FrameRange> Cache::compute_frame_ranges()
{
  /* Compute a sorted vector of all cached frames. */
  VectorSet<int> frame_numbers_set;
  {
    std::scoped_lock lock{frames_mutex_};
    frame_numbers_set.reserve(this->frames_.size());
    for (const FrameKey &key : this->frames_.keys()) {
      frame_numbers_set.add(key.frame_number);
    }
  }
  Vector<int> frame_numbers = frame_numbers_set.extract_vector();
  std::ranges::sort(frame_numbers);

  Vector<FrameRange> frame_ranges;
  for (const int frame : frame_numbers) {
    /* We start a new range by appending a singleton range of the current frame, either because
     * this is the first range or because the last range will not be contiguous with the current
     * frame. */
    if (frame_ranges.is_empty() || frame - frame_ranges.last().end > 1) {
      frame_ranges.append(FrameRange(frame, frame));
    }
    else {
      /* Otherwise, the frame is contiguous with the last range, so we just grow its size by 1. */
      frame_ranges.last().end++;
    }
  }

  return frame_ranges;
}

void Cache::evict_frame(const int current_frame_number)
{
  if (this->frames_.is_empty()) {
    return;
  }

  /* Find the keys with the maximum and minimum frame numbers. */
  FrameKey minimum_key = FrameKey(std::numeric_limits<int>::max());
  FrameKey maximum_key = FrameKey(std::numeric_limits<int>::lowest());
  for (const FrameKey &key : this->frames_.keys()) {
    if (key.frame_number < minimum_key.frame_number) {
      minimum_key = key;
    }
    if (key.frame_number > maximum_key.frame_number) {
      maximum_key = key;
    }
  }

  /* Prioritize evicting frames that are behind the current frame and are furthest from it. */
  if (minimum_key.frame_number < current_frame_number) {
    IMB_freeImBuf(this->frames_.pop(minimum_key));
    return;
  }

  /* Otherwise, evict the frame that is after the current frame and is furthest from it. */
  IMB_freeImBuf(this->frames_.pop(maximum_key));
}

int64_t Cache::size()
{
  int64_t size = 0;
  for (ImBuf *image_buffer : this->frames_.values()) {
    size += IMB_get_size_in_memory(image_buffer);
  }
  return size;
}

/* --------------------------------------------------------------------
 * Scene Compositor Effects.
 */

bool is_enabled(const Scene &scene, const ExecutionMode mode)
{
  if (mode == ExecutionMode::Render && !(scene.r.scemode & R_DOCOMP)) {
    return false;
  }

  for (SceneCompositorEffect &effect : scene.compositor_effects) {
    if (is_effect_enabled(effect, mode)) {
      return true;
    }
  }

  return false;
}

SceneCompositorEffect *get_effect(const Scene &scene, StringRef name)
{
  return static_cast<SceneCompositorEffect *>(BLI_findstring(
      &(scene.compositor_effects), name.data(), offsetof(SceneCompositorEffect, name)));
}

SceneCompositorEffect *get_active_effect(const Scene &scene)
{
  for (SceneCompositorEffect &effect : scene.compositor_effects) {
    if (flag_is_set(effect.flags, SceneCompositorEffectFlags::IsActive)) {
      return &effect;
    }
  }

  return nullptr;
}

bool is_effect_enabled(const SceneCompositorEffect &effect, const ExecutionMode mode)
{
  const bNodeTree *original_node_group = DEG_get_original(effect.node_group);
  if (!original_node_group || ID_MISSING(original_node_group)) {
    return false;
  }

  switch (mode) {
    case ExecutionMode::Render:
      return flag_is_set(effect.flags, SceneCompositorEffectFlags::EnableForRender);
    case ExecutionMode::Preview:
      return flag_is_set(effect.flags, SceneCompositorEffectFlags::EnableForPreview);
  }

  BLI_assert_unreachable();
  return false;
}

void set_active_effect(const Scene &scene, SceneCompositorEffect &effect)
{
  for (SceneCompositorEffect &other_effect : scene.compositor_effects) {
    other_effect.flags &= ~SceneCompositorEffectFlags::IsActive;
  }

  /* Activate the active state of the effect. */
  effect.flags |= SceneCompositorEffectFlags::IsActive;
}

void rename_effect(Scene &scene,
                   SceneCompositorEffect &effect,
                   StringRef new_name,
                   const bool update_animation_data)
{
  std::string old_name = effect.name;
  new_name.copy_utf8_truncated(effect.name);
  BLI_uniquename(&scene.compositor_effects,
                 &effect,
                 CTX_DATA_(BLT_I18NCONTEXT_ID_SCENE, "Scene Effect"),
                 '.',
                 offsetof(SceneCompositorEffect, name),
                 sizeof(effect.name));

  if (!update_animation_data) {
    return;
  }

  /* Fix all the animation data which may link to this. */
  BKE_animdata_fix_paths(scene.id,
                         "compositor_effects",
                         RNA_path_name_to_infix(old_name.c_str()),
                         RNA_path_name_to_infix(effect.name),
                         true,
                         *G_MAIN);
}

SceneCompositorEffect &new_effect(Scene &scene, StringRef name)
{
  SceneCompositorEffect &effect = *MEM_new<SceneCompositorEffect>("Scene Compositor Effect");
  rename_effect(scene, effect, name, false);
  BLI_addtail(&scene.compositor_effects, &effect);
  set_active_effect(scene, effect);
  return effect;
}

SceneCompositorEffect &duplicate_effect(Scene &scene, SceneCompositorEffect &source_effect)
{
  SceneCompositorEffect &new_effect = *MEM_dupalloc(&source_effect);
  if (source_effect.node_group) {
    id_us_plus(&new_effect.node_group->id);
  }
  if (source_effect.system_properties) {
    new_effect.system_properties = IDP_CopyProperty_ex(source_effect.system_properties, 0);
  }
  BLI_addtail(&scene.compositor_effects, &new_effect);
  rename_effect(scene, new_effect, source_effect.name, false);
  set_active_effect(scene, new_effect);
  return new_effect;
}

static void free_effect(SceneCompositorEffect &effect, const bool decrement_user_count)
{
  if (decrement_user_count && effect.node_group) {
    id_us_min(&effect.node_group->id);
  }

  if (effect.system_properties) {
    IDP_FreeProperty_ex(effect.system_properties, decrement_user_count);
  }

  MEM_delete(&effect);
}

void remove_effect(Scene &scene, SceneCompositorEffect &effect)
{
  BLI_remlink(&scene.compositor_effects, &effect);

  const bool was_active = flag_is_set(effect.flags, SceneCompositorEffectFlags::IsActive);
  if (was_active && !scene.compositor_effects.is_empty()) {
    set_active_effect(scene, *scene.compositor_effects.begin());
  }

  free_effect(effect, true);
}

void copy_effects(Scene &target_scene, const Scene &source_scene, const int flags)
{
  target_scene.compositor_effects.clear_no_delete();
  for (const SceneCompositorEffect &source_effect : source_scene.compositor_effects) {
    SceneCompositorEffect &new_effect = *MEM_dupalloc(&source_effect);
    BLI_addtail(&target_scene.compositor_effects, &new_effect);
    if (source_effect.system_properties) {
      new_effect.system_properties = IDP_CopyProperty_ex(source_effect.system_properties, flags);
    }
  }
}

void free_effects(Scene &scene)
{
  for (SceneCompositorEffect &effect : scene.compositor_effects.items_mutable()) {
    free_effect(effect, false);
  }
  scene.compositor_effects.clear_no_delete();
}

void clear_effects(Scene &scene)
{
  for (SceneCompositorEffect &effect : scene.compositor_effects.items_reversed_mutable()) {
    remove_effect(scene, effect);
  }
}

void for_each_id_in_effects(const Scene &scene, LibraryForeachIDData &data)
{
  for (SceneCompositorEffect &effect : scene.compositor_effects) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(&data, effect.node_group, IDWALK_CB_USER);
    if (effect.system_properties) {
      BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(
          &data,
          IDP_foreach_property(
              effect.system_properties, IDP_TYPE_FILTER_ID, [&](IDProperty *property) {
                BKE_lib_query_idpropertiesForeachIDLink_callback(property, &data);
              }));
    }
  }
}

void write_effects(const Scene &scene, BlendWriter &writer)
{
  writer.write_struct_list(&scene.compositor_effects);
  for (const SceneCompositorEffect &effect : scene.compositor_effects) {
    if (effect.system_properties) {
      IDP_BlendWrite(&writer, effect.system_properties);
    }
  }
}

void read_effects(Scene &scene, BlendDataReader &reader)
{
  BLO_read_struct_list(&reader, SceneCompositorEffect, &scene.compositor_effects);
  for (SceneCompositorEffect &effect : scene.compositor_effects) {
    BLO_read_struct(&reader, IDProperty, &effect.system_properties);
    IDP_BlendDataRead(&reader, &effect.system_properties);
  }
}

const SceneCompositorEffect *get_effect_from_property(const PointerRNA &property_ptr)
{
  const std::optional<AncestorPointerRNA> effect_ptr = RNA_struct_search_closest_ancestor_by_type(
      &property_ptr, RNA_SceneCompositorEffect);
  if (effect_ptr.has_value()) {
    return static_cast<const SceneCompositorEffect *>(effect_ptr->data);
  }

  const Scene *scene = id_cast<const Scene *>(property_ptr.owner_id);
  for (SceneCompositorEffect &effect : scene->compositor_effects) {
    bool found = false;
    IDP_foreach_property(effect.system_properties, 0, [&](IDProperty *id_property) {
      if (id_property == property_ptr.data) {
        found = true;
      }
    });
    if (found) {
      return &effect;
    }
  }
  return nullptr;
}

void update_effect_node_group_interface(Main &main, Scene &scene, SceneCompositorEffect &effect)
{
  if (!effect.system_properties) {
    effect.system_properties =
        bke::idprop::create_group("SceneCompositorEffectProperties").release();
  }

  /* In case the node group is missing, do not update the properties to avoid the values reverting
   * to their default value if the node group later becomes available. */
  if (!effect.node_group || ID_MISSING(effect.node_group)) {
    return;
  }

  PointerRNA properties_ptr = RNA_pointer_create_discrete(
      &scene.id, RNA_SceneCompositorEffectProperties, &effect);
  RNA_ensure_and_sync_system_properties(main, properties_ptr, *effect.system_properties);

  DEG_id_tag_update(&scene.id, ID_RECALC_COMPOSITOR);
  WM_main_add_notifier(NC_SCENE | ND_COMPO_RESULT, &scene);
}

/* --------------------------------------------------------------------
 * Query.
 */

/* Adds the pass name corresponding to a single Render Layer output socket. */
static void add_pass_for_render_layer_output_socket(const bNodeSocket *output,
                                                    Set<std::string> &used_passes)
{
  /* The combined pass is aliased as Image and Alpha is generated by the node based on the
   * combined pass. */
  if (output->identifier == StringRef("Image") || output->identifier == StringRef("Alpha")) {
    used_passes.add(RE_PASSNAME_COMBINED);
  }
  else {
    used_passes.add(output->identifier);
  }
}

/* Adds the pass names of the passes used by the given Render Layer node to the given used passes.
 * This essentially adds the pass names of the outputs that are logically linked. */
static void add_passes_used_by_render_layer_node(const bNode *node, Set<std::string> &used_passes)
{
  for (const bNodeSocket *output : node->output_sockets()) {
    if (output->is_logically_linked()) {
      add_pass_for_render_layer_output_socket(output, used_passes);
    }
  }
}

/* Adds the pass names of the passes used by the given Group Input node to the given used passes.
 * The Group Input node only uses the combined pass for the first input, while the rest are
 * ignored. */
static void add_passes_used_by_group_input_node(const bNode *node, Set<std::string> &used_passes)
{
  /* Only the virtual socket exists, so no pass is used. */
  if (node->output_sockets().size() == 1) {
    return;
  }

  if (!node->output_sockets()[0]->is_logically_linked()) {
    return;
  }

  used_passes.add(RE_PASSNAME_COMBINED);
}

/* Adds the pass names of all Cryptomatte layers needed by the given node to the given used passes.
 * Only passes in the given viewer layers are added. */
static void add_passes_used_by_cryptomatte_node(const bNode *node,
                                                const ViewLayer *view_layer,
                                                Set<std::string> &used_passes)
{
  if (node->custom1 != CMP_NODE_CRYPTOMATTE_SOURCE_RENDER) {
    return;
  }

  Scene *scene = reinterpret_cast<Scene *>(node->id);
  if (!scene) {
    return;
  }

  cryptomatte::CryptomatteSessionPtr session = cryptomatte::CryptomatteSessionPtr(
      BKE_cryptomatte_init_from_scene(scene, false));

  const Vector<std::string> &layer_names = cryptomatte::BKE_cryptomatte_layer_names_get(*session);
  if (layer_names.is_empty()) {
    return;
  }

  /* If the stored layer name doesn't corresponds to an existing Cryptomatte layer, fall back to
   * the name of the first layer. */
  const NodeCryptomatte *data = static_cast<NodeCryptomatte *>(node->storage);
  const std::string layer_name = layer_names.contains(data->layer_name) ? data->layer_name :
                                                                          layer_names[0];

  /* Does not use passes from the given view layer, so no need to add anything. */
  if (!StringRef(layer_name).startswith(view_layer->name)) {
    return;
  }

  /* Find out which type of Cryptomatte layers the node needs. Also ensure the type is enabled in
   * the view layer, because the node can use one of the types as a placeholder. */
  const char *cryptomatte_type_name = nullptr;
  if (StringRef(layer_name).endswith(RE_PASSNAME_CRYPTOMATTE_OBJECT)) {
    if (view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_OBJECT) {
      cryptomatte_type_name = RE_PASSNAME_CRYPTOMATTE_OBJECT;
    }
  }
  else if (StringRef(layer_name).endswith(RE_PASSNAME_CRYPTOMATTE_ASSET)) {
    if (view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_ASSET) {
      cryptomatte_type_name = RE_PASSNAME_CRYPTOMATTE_ASSET;
    }
  }
  else if (StringRef(layer_name).endswith(RE_PASSNAME_CRYPTOMATTE_MATERIAL)) {
    if (view_layer->cryptomatte_flag & VIEW_LAYER_CRYPTOMATTE_MATERIAL) {
      cryptomatte_type_name = RE_PASSNAME_CRYPTOMATTE_MATERIAL;
    }
  }

  if (!cryptomatte_type_name) {
    return;
  }

  /* Each layer stores two ranks/levels, so do ceiling division by two. */
  const int cryptomatte_layers_count = int(math::ceil(view_layer->cryptomatte_levels / 2.0f));
  for (const int i : IndexRange(cryptomatte_layers_count)) {
    used_passes.add(fmt::format("{}{:02}", cryptomatte_type_name, i));
  }
}

/* Adds the pass names of the passes used by the given compositor node tree to the given used
 * passes. This is called recursively for node groups. */
static void add_used_passes_recursive(const bNodeTree *node_tree,
                                      const ViewLayer *view_layer,
                                      const bool is_root_tree_of_first_effect,
                                      Set<const bNodeTree *> &node_trees_already_searched,
                                      Set<std::string> &used_passes)
{
  if (node_tree == nullptr) {
    return;
  }

  node_tree->ensure_topology_cache();
  for (const bNode *node : node_tree->all_nodes()) {
    if (node->is_muted()) {
      continue;
    }

    switch (node->type_legacy) {
      case NODE_GROUP:
      case NODE_CUSTOM_GROUP: {
        const bNodeTree *node_group_tree = reinterpret_cast<const bNodeTree *>(node->id);
        if (node_trees_already_searched.add(node_group_tree)) {
          add_used_passes_recursive(
              node_group_tree, view_layer, false, node_trees_already_searched, used_passes);
        }
        break;
      }
      case CMP_NODE_R_LAYERS:
        add_passes_used_by_render_layer_node(node, used_passes);
        break;
      case NODE_GROUP_INPUT:
        if (is_root_tree_of_first_effect) {
          add_passes_used_by_group_input_node(node, used_passes);
        }
        break;
      case CMP_NODE_CRYPTOMATTE:
        add_passes_used_by_cryptomatte_node(node, view_layer, used_passes);
        break;
      default:
        break;
    }
  }
}

static bool preview_node_group_has_active_viewer(const bNodeTree *node_tree,
                                                 Set<const bNodeTree *> &visited)
{
  if (node_tree == nullptr || !visited.add(node_tree)) {
    return false;
  }
  node_tree->ensure_topology_cache();
  for (const bNode *node : node_tree->all_nodes()) {
    if (node->is_muted()) {
      continue;
    }
    if (node->type_legacy == CMP_NODE_VIEWER && (node->flag & NODE_DO_OUTPUT) != 0) {
      return true;
    }
    if (ELEM(node->type_legacy, NODE_GROUP, NODE_CUSTOM_GROUP)) {
      const bNodeTree *child_tree = reinterpret_cast<const bNodeTree *>(node->id);
      if (preview_node_group_has_active_viewer(child_tree, visited)) {
        return true;
      }
    }
  }
  return false;
}

template<typename T, typename SocketT>
static std::optional<T> get_preview_static_input_value(const bNodeSocket &input,
                                                       const Span<const bNode *> group_stack,
                                                       const int stack_depth)
{
  if (!input.is_logically_linked()) {
    if (input.default_value == nullptr) {
      return std::nullopt;
    }
    return T(input.default_value_typed<SocketT>()->value);
  }

  const bNodeSocket *linked_output = input.logically_linked_sockets()[0];
  const bNodeTree &owner_tree = input.owner_node().owner_tree();
  owner_tree.ensure_topology_cache();
  const bNodeTreeZones *zones = owner_tree.zones();
  if (zones && zones->get_zone_by_socket(input) != zones->get_zone_by_socket(*linked_output)) {
    return std::nullopt;
  }

  if (linked_output->owner_node().is_type("GeometryNodeIsViewport"_ustr)) {
    const bool is_viewport = true;
    if constexpr (std::is_same_v<T, bool>) {
      return is_viewport;
    }
    else {
      const CPPType &from_type = CPPType::get<bool>();
      const CPPType &to_type = CPPType::get<T>();
      const DataTypeConversions &conversions = get_implicit_type_conversions();
      if (!conversions.is_convertible(from_type, to_type)) {
        return std::nullopt;
      }
      T converted_value;
      conversions.convert_to_uninitialized(from_type, to_type, &is_viewport, &converted_value);
      return converted_value;
    }
  }

  if (linked_output->type != input.type) {
    return std::nullopt;
  }

  if (stack_depth > 0 && linked_output->owner_node().is_group_input()) {
    const bNode &parent_group_node = *group_stack[stack_depth - 1];
    const bNodeSocket *outer_input = parent_group_node.input_by_identifier(
        linked_output->identifier_ustr());
    if (outer_input != nullptr && outer_input->is_available() &&
        StringRef(outer_input->idname) != "NodeSocketVirtual" && outer_input->type == input.type)
    {
      return get_preview_static_input_value<T, SocketT>(*outer_input, group_stack, stack_depth - 1);
    }
  }

  return std::nullopt;
}

static bool is_preview_switch_input_needed(const bNode &node,
                                           const bNodeSocket &input,
                                           const Span<const bNode *> group_stack,
                                           const int stack_depth)
{
  const bNodeTree &owner_tree = node.owner_tree();
  owner_tree.ensure_topology_cache();
  const bNodeTreeZones *zones = owner_tree.zones();
  if (zones && input.is_logically_linked()) {
    const bNodeSocket *output = input.logically_linked_sockets()[0];
    if (zones->get_zone_by_socket(input) != zones->get_zone_by_socket(*output)) {
      return true;
    }
  }

  if (node.is_type("GeometryNodeSwitch"_ustr)) {
    const UString condition_identifier = "Switch"_ustr;
    if (input.identifier_ustr() == condition_identifier) {
      return true;
    }
    const bNodeSocket *condition_socket = node.input_by_identifier(condition_identifier);
    if (condition_socket == nullptr) {
      return true;
    }
    const std::optional<bool> condition =
        get_preview_static_input_value<bool, bNodeSocketValueBoolean>(
            *condition_socket, group_stack, stack_depth);
    if (!condition.has_value()) {
      return true;
    }
    return (input.identifier_ustr() == "True"_ustr) == condition.value();
  }

  if (node.is_type("GeometryNodeMenuSwitch"_ustr)) {
    const UString menu_identifier = "Menu"_ustr;
    if (input.identifier_ustr() == menu_identifier) {
      return true;
    }
    const bNodeSocket *menu_socket = node.input_by_identifier(menu_identifier);
    if (menu_socket == nullptr) {
      return true;
    }
    const std::optional<nodes::MenuValue> menu =
        get_preview_static_input_value<nodes::MenuValue, bNodeSocketValueMenu>(
            *menu_socket, group_stack, stack_depth);
    if (!menu.has_value()) {
      return true;
    }
    const NodeEnumItem menu_item = NodeEnumItem{nullptr, nullptr, menu.value().value};
    const std::string identifier = nodes::MenuSwitchItemsAccessor::socket_identifier_for_item(
        menu_item);
    return input.identifier == identifier;
  }

  if (node.is_type("GeometryNodeIndexSwitch"_ustr)) {
    const UString index_identifier = "Index"_ustr;
    if (input.identifier_ustr() == index_identifier) {
      return true;
    }
    const bNodeSocket *index_socket = node.input_by_identifier(index_identifier);
    if (index_socket == nullptr || node.storage == nullptr) {
      return true;
    }
    const std::optional<int> index = get_preview_static_input_value<int, bNodeSocketValueInt>(
        *index_socket, group_stack, stack_depth);
    if (!index.has_value()) {
      return true;
    }
    const NodeIndexSwitch &storage = *static_cast<const NodeIndexSwitch *>(node.storage);
    if (!IndexRange(storage.items_num).contains(index.value())) {
      return false;
    }
    const std::string identifier = nodes::IndexSwitchItemsAccessor::socket_identifier_for_item(
        storage.items[index.value()]);
    return input.identifier == identifier;
  }

  return true;
}

static void add_preview_used_passes_recursive(const bNodeTree *node_tree,
                                              const ViewLayer *view_layer,
                                              const bool is_root_tree_of_first_effect,
                                              const Set<StringRef> *requested_group_outputs,
                                              Set<StringRef> *r_used_group_inputs,
                                              Vector<const bNode *> &group_stack,
                                              Set<const bNodeTree *> &active_trees,
                                              Set<std::string> &used_passes)
{
  if (node_tree == nullptr || !active_trees.add(node_tree)) {
    return;
  }
  BLI_SCOPED_DEFER([&]() { active_trees.remove(node_tree); });

  node_tree->ensure_topology_cache();

  Vector<const bNodeSocket *> input_stack;
  Set<const bNodeSocket *> visited_inputs;
  Set<const bNode *> visited_nodes;
  Map<const bNode *, Set<StringRef>> visited_group_outputs;

  auto push_input = [&](const bNodeSocket *input) {
    if (input != nullptr && input->is_available() &&
        StringRef(input->idname) != "NodeSocketVirtual" && visited_inputs.add(input))
    {
      input_stack.append(input);
    }
  };
  auto push_node_inputs = [&](const bNode *node) {
    if (node != nullptr && !node->is_muted() && visited_nodes.add(node)) {
      for (const bNodeSocket *input : node->input_sockets()) {
        push_input(input);
      }
    }
  };

  /* Seed active preview outputs only. File Output nodes never execute in Preview mode. */
  const bNode *group_output = node_tree->group_output_node();
  if (group_output != nullptr && !group_output->is_muted()) {
    for (const bNodeSocket *input : group_output->input_sockets()) {
      if (!input->is_available() || StringRef(input->idname) == "NodeSocketVirtual") {
        continue;
      }
      if (requested_group_outputs == nullptr) {
        /* Root effect only evaluates its first available output socket. */
        push_input(input);
        break;
      }
      if (requested_group_outputs->contains(input->identifier)) {
        push_input(input);
      }
    }
  }

  for (const bNode *node : node_tree->all_nodes()) {
    if (node->is_muted()) {
      continue;
    }
    if (node->type_legacy == CMP_NODE_VIEWER && (node->flag & NODE_DO_OUTPUT) != 0) {
      push_node_inputs(node);
    }
    else if (node->is_type("GeometryNodeWarning"_ustr)) {
      push_node_inputs(node);
    }
    else if (ELEM(node->type_legacy, NODE_GROUP, NODE_CUSTOM_GROUP)) {
      const bNodeTree *child_tree = reinterpret_cast<const bNodeTree *>(node->id);
      Set<const bNodeTree *> viewer_visited;
      if (preview_node_group_has_active_viewer(child_tree, viewer_visited)) {
        Set<StringRef> empty_outputs;
        Set<StringRef> child_used_inputs;
        group_stack.append(node);
        add_preview_used_passes_recursive(child_tree,
                                          view_layer,
                                          false,
                                          &empty_outputs,
                                          &child_used_inputs,
                                          group_stack,
                                          active_trees,
                                          used_passes);
        group_stack.pop_last();
        for (const bNodeSocket *input : node->input_sockets()) {
          if (child_used_inputs.contains(input->identifier)) {
            push_input(input);
          }
        }
      }
    }
  }

  while (!input_stack.is_empty()) {
    const bNodeSocket *input = input_stack.pop_last();
    for (const bNodeSocket *origin : input->logically_linked_sockets()) {
      const bNode &origin_node = origin->owner_node();
      if (origin_node.is_muted()) {
        continue;
      }
      switch (origin_node.type_legacy) {
        case CMP_NODE_R_LAYERS:
          add_pass_for_render_layer_output_socket(origin, used_passes);
          break;
        case NODE_GROUP_INPUT:
          if (r_used_group_inputs != nullptr) {
            r_used_group_inputs->add(origin->identifier);
          }
          else if (is_root_tree_of_first_effect && origin_node.output_sockets().size() > 1 &&
                   origin == origin_node.output_sockets()[0])
          {
            used_passes.add(RE_PASSNAME_COMBINED);
          }
          break;
        case CMP_NODE_CRYPTOMATTE:
          add_passes_used_by_cryptomatte_node(&origin_node, view_layer, used_passes);
          push_node_inputs(&origin_node);
          break;
        case NODE_GROUP:
        case NODE_CUSTOM_GROUP: {
          const bNodeTree *child_tree = reinterpret_cast<const bNodeTree *>(origin_node.id);
          if (child_tree != nullptr &&
              visited_group_outputs.lookup_or_add_default(&origin_node).add(origin->identifier))
          {
            Set<StringRef> requested_outputs;
            requested_outputs.add(origin->identifier);
            Set<StringRef> child_used_inputs;
            group_stack.append(&origin_node);
            add_preview_used_passes_recursive(child_tree,
                                              view_layer,
                                              false,
                                              &requested_outputs,
                                              &child_used_inputs,
                                              group_stack,
                                              active_trees,
                                              used_passes);
            group_stack.pop_last();
            for (const bNodeSocket *group_in : origin_node.input_sockets()) {
              if (child_used_inputs.contains(group_in->identifier)) {
                push_input(group_in);
              }
            }
          }
          break;
        }
        default:
          if (origin_node.is_type("GeometryNodeSwitch"_ustr) ||
              origin_node.is_type("GeometryNodeMenuSwitch"_ustr) ||
              origin_node.is_type("GeometryNodeIndexSwitch"_ustr))
          {
            if (visited_nodes.add(&origin_node)) {
              for (const bNodeSocket *switch_in : origin_node.input_sockets()) {
                if (switch_in->is_available() &&
                    StringRef(switch_in->idname) != "NodeSocketVirtual" &&
                    is_preview_switch_input_needed(
                        origin_node, *switch_in, group_stack, int(group_stack.size())))
                {
                  push_input(switch_in);
                }
              }
            }
          }
          else {
            push_node_inputs(&origin_node);
          }
          break;
      }
    }
  }
}

Set<std::string> get_used_passes(const Scene &scene,
                                 const ViewLayer *view_layer,
                                 const ExecutionMode mode)
{
  Set<std::string> used_passes;
  bool is_first_effect = true;
  Set<const bNodeTree *> node_trees_already_searched;
  for (const SceneCompositorEffect &effect : scene.compositor_effects) {
    if (!is_effect_enabled(effect, mode)) {
      continue;
    }
    if (mode == ExecutionMode::Preview) {
      Vector<const bNode *> group_stack;
      add_preview_used_passes_recursive(effect.node_group,
                                        view_layer,
                                        is_first_effect,
                                        nullptr,
                                        nullptr,
                                        group_stack,
                                        node_trees_already_searched,
                                        used_passes);
    }
    else {
      add_used_passes_recursive(
          effect.node_group, view_layer, is_first_effect, node_trees_already_searched, used_passes);
    }
    is_first_effect = false;
  }
  return used_passes;
}

bool is_viewport_compositor_enabled(const View3D &view_3d, const RegionView3D &region_view_3d)
{
  if (view_3d.shading.use_compositor == V3D_SHADING_USE_COMPOSITOR_DISABLED) {
    return false;
  }

  if (!ELEM(view_3d.shading.type, OB_MATERIAL, OB_TEXTURE, OB_RENDER)) {
    return false;
  }

  if (view_3d.shading.use_compositor == V3D_SHADING_USE_COMPOSITOR_CAMERA &&
      region_view_3d.persp != RV3D_CAMOB)
  {
    return false;
  }

  return true;
}

bool is_viewport_compositor_used(const bContext &context)
{
  const Scene *scene = CTX_data_scene(&context);
  if (!is_enabled(*scene, ExecutionMode::Preview)) {
    return false;
  }

  wmWindowManager *window_manager = CTX_wm_manager(&context);
  for (const wmWindow &window : window_manager->windows) {
    const bScreen *screen = WM_window_get_active_screen(&window);
    for (const ScrArea &area : screen->areabase) {
      const SpaceLink &space = *area.spacedata.first();
      if (space.spacetype == SPACE_VIEW3D) {
        const View3D &view_3d = reinterpret_cast<const View3D &>(space);
        for (ARegion &region : area.regionbase) {
          if (region.regiontype == RGN_TYPE_WINDOW) {
            const RegionView3D &region_view_3d = *static_cast<RegionView3D *>(region.regiondata);
            if (is_viewport_compositor_enabled(view_3d, region_view_3d)) {
              return true;
            }
          }
        }
      }
    }
  }

  return false;
}

bool should_compute_compositor_render_result(const ScrArea &area, const Scene &scene)
{
  const SpaceLink *space_link = area.spacedata.first();
  if (!space_link || space_link->spacetype != SPACE_IMAGE) {
    return false;
  }

  const SpaceImage *space_image = reinterpret_cast<const SpaceImage *>(space_link);
  const Image *image = space_image->image;
  if (!image || image->source != IMA_SRC_VIEWER || image->type != IMA_TYPE_R_RESULT) {
    return false;
  }

  if (!(scene.r.scemode & R_DOCOMP) || RE_seq_render_active(const_cast<Scene *>(&scene), &scene.r))
  {
    return false;
  }

  const RenderResult *render_result = BKE_image_acquire_renderresult(const_cast<Scene *>(&scene),
                                                                     const_cast<Image *>(image));
  BLI_SCOPED_DEFER([&]() {
    BKE_image_release_renderresult(const_cast<Scene *>(&scene),
                                   const_cast<Image *>(image),
                                   const_cast<RenderResult *>(render_result));
  });
  return RE_HasCombinedLayer(render_result) && space_image->iuser.layer == 0;
}

/* --------------------------------------------------------------------
 * Depsgraph.
 */

void add_depsgraph_relations(Scene &scene,
                             const SceneCompositorEffect &effect,
                             DepsNodeHandle *compositor_output_depsgraph_node)
{
  nodes::EvalDependencies evaluation_dependencies = nodes::gather_eval_dependencies_recursive(
      *effect.node_group);

  IDP_foreach_property(effect.system_properties, IDP_TYPE_FILTER_ID, [&](IDProperty *property) {
    if (ID *id = IDP_ID_get(property)) {
      evaluation_dependencies.add_generic_id_full(id);
    }
  });

  for (ID *id : evaluation_dependencies.ids.values()) {
    switch (ID_Type(GS(id->name))) {
      case ID_OB: {
        Object *object = reinterpret_cast<Object *>(id);
        const nodes::EvalDependencies::ObjectDependencyInfo &info =
            evaluation_dependencies.objects_info.lookup_default(object->id.session_uid, {});
        if (info.transform) {
          DEG_add_object_relation(compositor_output_depsgraph_node,
                                  object,
                                  DEG_OB_COMP_TRANSFORM,
                                  "Object Transform -> Compositor");
        }
        if (object->type == OB_CAMERA && info.camera_parameters) {
          DEG_add_object_relation(compositor_output_depsgraph_node,
                                  object,
                                  DEG_OB_COMP_PARAMETERS,
                                  "Camera Parameters -> Compositor");
        }
        if (object->type == OB_ARMATURE && info.pose) {
          DEG_add_object_relation(compositor_output_depsgraph_node,
                                  object,
                                  DEG_OB_COMP_EVAL_POSE,
                                  "Armature Pose -> Compositor");
        }
        break;
      }
      case ID_IM:
        DEG_add_generic_id_relation(compositor_output_depsgraph_node, id, "Image -> Compositor");
        break;
      case ID_TE:
        DEG_add_generic_id_relation(compositor_output_depsgraph_node, id, "Texture -> Compositor");
        break;
      case ID_VF:
        DEG_add_vfont_relation(
            compositor_output_depsgraph_node, reinterpret_cast<VFont *>(id), "Font -> Compositor");
        break;
      default:
        break;
    }
  }

  if (evaluation_dependencies.needs_active_camera) {
    DEG_add_scene_camera_relation(compositor_output_depsgraph_node,
                                  &scene,
                                  DEG_OB_COMP_TRANSFORM,
                                  "Active Camera Transforms -> Compositor");
  }

  /* Active camera is a scene parameter that can change, so we need a relation for that, too. */
  if (evaluation_dependencies.needs_active_camera ||
      evaluation_dependencies.needs_scene_render_params)
  {
    DEG_add_scene_relation(compositor_output_depsgraph_node,
                           &scene,
                           DEG_SCENE_COMP_PARAMETERS,
                           "Active Camera Parameters -> Compositor");
  }

  if (evaluation_dependencies.time_dependent) {
    DEG_add_time_source_relation(compositor_output_depsgraph_node, "Time Source -> Compositor");
  }
}

/* --------------------------------------------------------------------
 * Compute Contexts.
 */

const ComputeContext *get_zone_viewer_compute_context(
    const bNode &node,
    const bke::bNodeTreeZone *zone,
    const ComputeContext &compute_context,
    bke::ComputeContextCache &compute_context_cache)
{
  const ComputeContext *current_context = &compute_context;
  const bke::bNodeTreeZones *zones = node.owner_tree().zones();
  if (!zones) {
    return current_context;
  }
  const bke::bNodeTreeZone *node_zone = zones->get_zone_by_node(node.identifier);
  Vector<const bke::bNodeTreeZone *> zone_stack = zones->get_zones_to_enter(zone, node_zone);

  for (const bke::bNodeTreeZone *current_zone : zone_stack) {
    const bNode &output_node = *current_zone->output_node();
    if (output_node.is_type("GeometryNodeRepeatOutput"_ustr)) {
      const auto *repeat_storage = static_cast<NodeGeometryRepeatOutput *>(output_node.storage);
      const int inspection_index = repeat_storage->inspection_index;
      current_context = &compute_context_cache.for_repeat_zone(
          current_context, *current_zone->output_node(), inspection_index);
    }
    else if (output_node.is_type("NodeClosureOutput"_ustr)) {
      /* Viewers inside closures are not supported and are ignored. */
      return nullptr;
    }
    else {
      BLI_assert_unreachable();
      return nullptr;
    }
  }

  return current_context;
}

/* Recursively search node groups to find the node group whose instance key matches the given
 * active node group instance key, and return the compute context of the viewer node that lies
 * inside it. Returns a nullptr if no active viewer node exists inside the node group. */
static const ComputeContext *compute_viewer_compute_context_recursive(
    const bNodeTree &node_group,
    const ComputeContext &compute_context,
    const bNodeInstanceKey instance_key,
    const bNodeInstanceKey active_node_group_instance_key,
    bke::ComputeContextCache &compute_context_cache)
{
  node_group.ensure_topology_cache();

  /* If this is the active node group, returns the hash of the compute context of the active viewer
   * node that inside it. */
  if (active_node_group_instance_key == instance_key) {
    for (const bNode *node : node_group.nodes_by_type("CompositorNodeViewer"_ustr)) {
      if (node->flag & NODE_DO_OUTPUT && !node->is_muted()) {
        const ComputeContext *zone_viewer_compute_context = get_zone_viewer_compute_context(
            *node, nullptr, compute_context, compute_context_cache);
        return zone_viewer_compute_context;
      }
    }
    return nullptr;
  }

  /* Otherwise, we have to check node groups recursively. */
  for (const bNode *group_node : node_group.group_nodes()) {
    const ID *original_node_group = DEG_get_original(group_node->id);
    if (group_node->is_muted() || !original_node_group || ID_MISSING(original_node_group)) {
      continue;
    }

    const ComputeContext *zone_compute_context = get_zone_viewer_compute_context(
        *group_node, nullptr, compute_context, compute_context_cache);
    if (!zone_compute_context) {
      continue;
    }

    const bNodeTree &child_node_group = *id_cast<const bNodeTree *>(group_node->id);
    const bNodeInstanceKey child_instance_key = bke::node_instance_key(
        instance_key, &node_group, group_node);
    const bke::GroupNodeComputeContext &child_compute_context =
        compute_context_cache.for_group_node(
            zone_compute_context, group_node->identifier, &group_node->owner_tree());
    const ComputeContext *viewer_compute_context = compute_viewer_compute_context_recursive(
        child_node_group,
        child_compute_context,
        child_instance_key,
        active_node_group_instance_key,
        compute_context_cache);
    if (viewer_compute_context) {
      return viewer_compute_context;
    }
  }

  return nullptr;
}

const ComputeContext *compute_viewer_compute_context(
    const Scene &scene, bke::ComputeContextCache &compute_context_cache)
{
  const bke::DataBlockComputeContext &scene_compute_context = compute_context_cache.for_data_block(
      nullptr, scene.id);
  const SceneCompositorEffect *active_effect = get_active_effect(scene);
  if (!active_effect) {
    return nullptr;
  }

  if (!is_effect_enabled(*active_effect, ExecutionMode::Preview)) {
    return nullptr;
  }

  const bke::SceneCompositorEffectComputeContext &effect_compute_context =
      compute_context_cache.for_scene_compositor_effect(&scene_compute_context, *active_effect);

  const bNodeTree *original_node_group = DEG_get_original(active_effect->node_group);
  if (!original_node_group || ID_MISSING(original_node_group)) {
    return nullptr;
  }

  return compute_viewer_compute_context_recursive(*active_effect->node_group,
                                                  effect_compute_context,
                                                  bke::NODE_INSTANCE_KEY_BASE,
                                                  active_effect->node_group->active_viewer_key,
                                                  compute_context_cache);
}

const ComputeContext *compute_viewer_compute_context(
    const Scene &scene,
    const bNodeTree &root_node_group,
    bke::ComputeContextCache &compute_context_cache)
{
  const bke::DataBlockComputeContext &scene_compute_context = compute_context_cache.for_data_block(
      nullptr, scene.id);
  return compute_viewer_compute_context_recursive(root_node_group,
                                                  scene_compute_context,
                                                  bke::NODE_INSTANCE_KEY_BASE,
                                                  root_node_group.active_viewer_key,
                                                  compute_context_cache);
}

}  // namespace blender::bke::compositor
