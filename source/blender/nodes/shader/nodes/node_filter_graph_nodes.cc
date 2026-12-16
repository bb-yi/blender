/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup nodes
 */

#include <algorithm>

#include "BLO_read_write.hh"

#include "DNA_array_utils.hh"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"

#include "BLI_string.hh"

#include "BKE_context.hh"
#include "BKE_main.hh"
#include "BKE_main_invariants.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_report.hh"

#include "BLT_translation.hh"

#include "NOD_filter_graph.hh"
#include "NOD_socket.hh"
#include "NOD_socket_items_blend.hh"
#include "NOD_socket_items_ops.hh"
#include "NOD_socket_items_ui.hh"
#include "NOD_socket_search_link.hh"

#include "UI_interface_layout.hh"
#include "UI_interface_c.hh"
#include "UI_resources.hh"

#include "WM_api.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"

#include "node_shader_util.hh"
#include "node_util.hh"

namespace blender {
namespace nodes {

socket_items::SocketItemsRef<NodeEeveeFilterGraphSocketItem>
EeveeFilterGraphMaterialItemsAccessor::get_items_from_node(bNode &node)
{
  auto &storage = *static_cast<NodeEeveeFilterGraphFilterMaterial *>(node.storage);
  return {&storage.items, &storage.items_num, &storage.active_index};
}

static Material *filter_graph_filter_pass_material(const bNode &node)
{
  if (node.id == nullptr || GS(node.id->name) != ID_MA) {
    return nullptr;
  }
  return reinterpret_cast<Material *>(node.id);
}

static bNode *filter_graph_find_pass_input_node(Material &material)
{
  if (material.nodetree == nullptr) {
    return nullptr;
  }
  for (bNode *node = static_cast<bNode *>(material.nodetree->nodes.first()); node != nullptr;
       node = node->next)
  {
    if (STREQ(node->idname, ShaderFilterGraphInputItemsAccessor::node_idname.c_str()) &&
        node->storage != nullptr)
    {
      return node;
    }
  }
  return nullptr;
}

static bNode *filter_graph_find_filter_output_node(Material &material)
{
  if (material.nodetree == nullptr) {
    return nullptr;
  }
  bNode *output = nullptr;
  for (bNode *node = static_cast<bNode *>(material.nodetree->nodes.first()); node != nullptr;
       node = node->next)
  {
    if (node->type_legacy != SH_NODE_OUTPUT_FILTER) {
      continue;
    }
    if (output == nullptr) {
      output = node;
    }
    else if ((node->flag & NODE_DO_OUTPUT) && !(output->flag & NODE_DO_OUTPUT)) {
      output = node;
    }
  }
  return output;
}

static Material *filter_graph_material_from_pass_input_tree(Main &bmain, const bNodeTree &ntree)
{
  for (Material &material : bmain.materials) {
    if (material.nodetree == &ntree) {
      return &material;
    }
  }
  return nullptr;
}

static void filter_graph_tag_node_changed(Main &bmain, bNodeTree &ntree, bNode &node)
{
  BKE_ntree_update_tag_node_property(&ntree, &node);
  filter_graph_tag_tree_changed(bmain, ntree);
}

bool filter_stage_set_channel(
    Main &bmain, bNodeTree &tree, bNode &node, const StringRef name, const bool enabled)
{
  const uint16_t bit = filter_channel_bit(name);
  if (!bit) {
    return false;
  }
  if (bool(node.custom2 & bit) != enabled) {
    node.custom2 ^= bit;
    update_node_declaration_and_sockets(tree, node);
    filter_graph_tag_node_changed(bmain, tree, node);
  }
  return true;
}

static void filter_graph_copy_socket_items(
    socket_items::SocketItemsRef<NodeEeveeFilterGraphSocketItem> src_ref,
    socket_items::SocketItemsRef<NodeEeveeFilterGraphSocketItem> dst_ref)
{
  for (const int i : IndexRange(*dst_ref.items_num)) {
    FilterGraphSocketItemsAccessorBase::destruct_item(&(*dst_ref.items)[i]);
  }
  MEM_SAFE_DELETE(*dst_ref.items);

  const int items_num = *src_ref.items_num;
  *dst_ref.items_num = items_num;
  *dst_ref.items = items_num > 0 ? MEM_new_array<NodeEeveeFilterGraphSocketItem>(items_num,
                                                                                  __func__) :
                                   nullptr;
  for (const int i : IndexRange(items_num)) {
    FilterGraphSocketItemsAccessorBase::copy_item((*src_ref.items)[i], (*dst_ref.items)[i]);
  }

  int active_index = src_ref.active_index ? *src_ref.active_index : 0;
  if (items_num == 0) {
    active_index = -1;
  }
  else if (active_index < 0) {
    active_index = 0;
  }
  else if (active_index >= items_num) {
    active_index = items_num - 1;
  }
  if (dst_ref.active_index != nullptr) {
    *dst_ref.active_index = active_index;
  }
}

static bool filter_graph_socket_items_match(
    socket_items::SocketItemsRef<NodeEeveeFilterGraphSocketItem> src_ref,
    socket_items::SocketItemsRef<NodeEeveeFilterGraphSocketItem> dst_ref)
{
  if (*src_ref.items_num != *dst_ref.items_num) {
    return false;
  }
  if (src_ref.active_index != nullptr && dst_ref.active_index != nullptr &&
      *src_ref.active_index != *dst_ref.active_index)
  {
    return false;
  }
  for (const int i : IndexRange(*src_ref.items_num)) {
    const NodeEeveeFilterGraphSocketItem &src = (*src_ref.items)[i];
    const NodeEeveeFilterGraphSocketItem &dst = (*dst_ref.items)[i];
    if (src.identifier != dst.identifier || src.input_kind != dst.input_kind || src.subtype != dst.subtype ||
        src.min_value != dst.min_value || src.max_value != dst.max_value ||
        !STREQ(src.description, dst.description) ||
        !std::equal(src.initial_value, src.initial_value + 4, dst.initial_value)) {
      return false;
    }
    if (!STREQ(src.name ? src.name : "", dst.name ? dst.name : "")) {
      return false;
    }
  }
  return true;
}

static void filter_graph_copy_pass_input_to_filter_pass(const bNode &source_node,
                                                        bNode &target_node)
{
  const NodeShaderFilterGraphInput &source_storage =
      *static_cast<const NodeShaderFilterGraphInput *>(source_node.storage);
  NodeEeveeFilterGraphFilterMaterial &target_storage =
      *static_cast<NodeEeveeFilterGraphFilterMaterial *>(target_node.storage);
  const bool initialize_reference = target_storage.items_num == 0 &&
                                    target_storage.next_identifier == 0;
  filter_graph_copy_socket_items(
      ShaderFilterGraphInputItemsAccessor::get_items_from_node(const_cast<bNode &>(source_node)),
      EeveeFilterGraphMaterialItemsAccessor::get_items_from_node(target_node));
  target_storage.next_identifier = source_storage.next_identifier;
  if (initialize_reference && target_storage.items_num > 0) {
    target_storage.resolution_input = target_storage.items[0].identifier;
  }
}

static bool filter_graph_pass_input_matches_filter_pass(const bNode &source_node,
                                                        const bNode &target_node)
{
  const NodeShaderFilterGraphInput &source_storage =
      *static_cast<const NodeShaderFilterGraphInput *>(source_node.storage);
  const NodeEeveeFilterGraphFilterMaterial &target_storage =
      *static_cast<const NodeEeveeFilterGraphFilterMaterial *>(target_node.storage);
  if (source_storage.next_identifier != target_storage.next_identifier) {
    return false;
  }
  return filter_graph_socket_items_match(
      ShaderFilterGraphInputItemsAccessor::get_items_from_node(const_cast<bNode &>(source_node)),
      EeveeFilterGraphMaterialItemsAccessor::get_items_from_node(
          const_cast<bNode &>(target_node)));
}

static void filter_graph_copy_filter_pass_to_pass_input(const bNode &source_node,
                                                        bNode &target_node)
{
  const NodeEeveeFilterGraphFilterMaterial &source_storage =
      *static_cast<const NodeEeveeFilterGraphFilterMaterial *>(source_node.storage);
  NodeShaderFilterGraphInput &target_storage =
      *static_cast<NodeShaderFilterGraphInput *>(target_node.storage);
  filter_graph_copy_socket_items(
      EeveeFilterGraphMaterialItemsAccessor::get_items_from_node(const_cast<bNode &>(source_node)),
      ShaderFilterGraphInputItemsAccessor::get_items_from_node(target_node));
  target_storage.next_identifier = source_storage.next_identifier;
}

static void filter_graph_clear_filter_pass_interface(bNode &node)
{
  if (node.storage == nullptr) {
    return;
  }
  NodeEeveeFilterGraphFilterMaterial &storage =
      *static_cast<NodeEeveeFilterGraphFilterMaterial *>(node.storage);
  socket_items::SocketItemsRef<NodeEeveeFilterGraphSocketItem> ref =
      EeveeFilterGraphMaterialItemsAccessor::get_items_from_node(node);
  for (const int i : IndexRange(*ref.items_num)) {
    FilterGraphSocketItemsAccessorBase::destruct_item(&(*ref.items)[i]);
  }
  MEM_SAFE_DELETE(*ref.items);
  storage.items_num = 0;
  storage.active_index = -1;
  storage.next_identifier = 0;
}

static bool filter_graph_filter_pass_interface_is_empty(const bNode &node)
{
  if (node.storage == nullptr) {
    return true;
  }
  const NodeEeveeFilterGraphFilterMaterial &storage =
      *static_cast<const NodeEeveeFilterGraphFilterMaterial *>(node.storage);
  return storage.items_num == 0 && storage.active_index == -1 && storage.next_identifier == 0;
}

static bool filter_graph_clear_filter_pass_interface_if_needed(bNode &node)
{
  if (filter_graph_filter_pass_interface_is_empty(node)) {
    return false;
  }
  filter_graph_clear_filter_pass_interface(node);
  return true;
}

static bool filter_graph_sync_material_to_all_filter_passes(Main &bmain,
                                                            Material &material,
                                                            const bNodeTree *skip_tree = nullptr,
                                                            const bNode *skip_node = nullptr)
{
  bNode *pass_input_node = filter_graph_find_pass_input_node(material);
  const bool has_pass_input = pass_input_node != nullptr;

  /* Shared groups and scene graphs are both standalone node-tree IDs. */
  for (bNodeTree &graph : bmain.nodetrees) {
    if (graph.type != NTREE_EEVEE_FILTER_GRAPH) {
      continue;
    }
    for (bNode *node : graph.all_nodes()) {
      if (&graph == skip_tree && node == skip_node) {
        continue;
      }
      if (node->type_legacy != EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL ||
          node->storage == nullptr || node->id != &material.id)
      {
        continue;
      }
      if (has_pass_input) {
        filter_graph_copy_pass_input_to_filter_pass(*pass_input_node, *node);
      }
      else {
        filter_graph_clear_filter_pass_interface(*node);
      }
      BKE_ntree_update_tag_node_property(&graph, node);
      BKE_main_ensure_invariants(bmain, graph.id);
      update_node_declaration_and_sockets(graph, *node);
      filter_graph_tag_node_changed(bmain, graph, *node);
    }
  }

  return has_pass_input;
}

bool filter_graph_filter_pass_has_pass_input(const bNode &node)
{
  Material *material = filter_graph_filter_pass_material(node);
  return material != nullptr && filter_graph_find_pass_input_node(*material) != nullptr;
}

void filter_graph_pass_input_interface_changed(Main &bmain, bNodeTree &ntree, bNode &node)
{
  filter_graph_tag_node_changed(bmain, ntree, node);
  Material *material = filter_graph_material_from_pass_input_tree(bmain, ntree);
  if (material == nullptr) {
    return;
  }
  filter_graph_sync_material_to_all_filter_passes(bmain, *material);
}

void filter_graph_filter_output_interface_changed(Main &bmain, bNodeTree &ntree, bNode &node)
{
  filter_graph_tag_node_changed(bmain, ntree, node);
  Material *material = filter_graph_material_from_pass_input_tree(bmain, ntree);
  if (material == nullptr) {
    return;
  }
  filter_graph_sync_material_to_all_filter_passes(bmain, *material);
}

void filter_graph_filter_pass_interface_changed(Main &bmain, bNodeTree &ntree, bNode &node)
{
  Material *material = filter_graph_filter_pass_material(node);
  bNode *pass_input_node = material ? filter_graph_find_pass_input_node(*material) : nullptr;
  if (pass_input_node == nullptr) {
    update_node_declaration_and_sockets(ntree, node);
    filter_graph_tag_node_changed(bmain, ntree, node);
    return;
  }

  filter_graph_copy_filter_pass_to_pass_input(node, *pass_input_node);
  update_node_declaration_and_sockets(ntree, node);
  update_node_declaration_and_sockets(*material->nodetree, *pass_input_node);
  filter_graph_tag_node_changed(bmain, ntree, node);
  filter_graph_tag_node_changed(bmain, *material->nodetree, *pass_input_node);
  filter_graph_sync_material_to_all_filter_passes(bmain, *material, &ntree, &node);
}

void filter_graph_filter_pass_material_changed(Main &bmain, bNodeTree &ntree, bNode &node)
{
  filter_graph_sync_material_interface_to_filter_pass(bmain, ntree, node);
}

bool filter_graph_sync_material_interface_to_filter_pass(Main &bmain, bNodeTree &ntree, bNode &node)
{
  Material *material = filter_graph_filter_pass_material(node);
  if (material == nullptr) {
    filter_graph_clear_filter_pass_interface(node);
    filter_graph_tag_node_changed(bmain, ntree, node);
    return false;
  }
  bNode *pass_input_node = filter_graph_find_pass_input_node(*material);
  if (pass_input_node == nullptr) {
    filter_graph_clear_filter_pass_interface(node);
    filter_graph_tag_node_changed(bmain, ntree, node);
    filter_graph_sync_material_to_all_filter_passes(bmain, *material);
    return false;
  }
  filter_graph_copy_pass_input_to_filter_pass(*pass_input_node, node);
  filter_graph_tag_node_changed(bmain, ntree, node);
  filter_graph_sync_material_to_all_filter_passes(bmain, *material);
  return true;
}

bool filter_graph_sync_filter_pass_interface_from_material_storage(bNodeTree &ntree, bNode &node)
{
  if (node.type_legacy != EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL || node.storage == nullptr) {
    return false;
  }

  Material *material = filter_graph_filter_pass_material(node);
  bNode *pass_input_node = material ? filter_graph_find_pass_input_node(*material) : nullptr;
  bool changed = false;
  if (pass_input_node == nullptr) {
    changed = filter_graph_clear_filter_pass_interface_if_needed(node);
  }
  else if (!filter_graph_pass_input_matches_filter_pass(*pass_input_node, node)) {
    filter_graph_copy_pass_input_to_filter_pass(*pass_input_node, node);
    changed = true;
  }

  if (changed) {
    update_node_declaration_and_sockets(ntree, node);
  }
  return changed;
}

void filter_graph_sync_filter_pass_interfaces_from_materials(bNodeTree &ntree)
{
  for (bNode *node = static_cast<bNode *>(ntree.nodes.first()); node != nullptr; node = node->next) {
    filter_graph_sync_filter_pass_interface_from_material_storage(ntree, *node);
  }
}

void ShaderFilterGraphInputItemsAccessor::post_item_change(bContext *C, PointerRNA node_ptr)
{
  Main *bmain = CTX_data_main(C);
  bNodeTree &ntree = *reinterpret_cast<bNodeTree *>(node_ptr.owner_id);
  bNode &node = *static_cast<bNode *>(node_ptr.data);
  post_item_change(*bmain, ntree, node);
}

void ShaderFilterOutputItemsAccessor::post_item_change(bContext *C, PointerRNA node_ptr)
{
  Main *bmain = CTX_data_main(C);
  bNodeTree &ntree = *reinterpret_cast<bNodeTree *>(node_ptr.owner_id);
  bNode &node = *static_cast<bNode *>(node_ptr.data);
  post_item_change(*bmain, ntree, node);
}

void ShaderFilterGraphInputItemsAccessor::post_item_change(Main &bmain,
                                                           bNodeTree &ntree,
                                                           bNode &node)
{
  filter_graph_pass_input_interface_changed(bmain, ntree, node);
}

void ShaderFilterOutputItemsAccessor::post_item_change(Main &bmain, bNodeTree &ntree, bNode &node)
{
  ensure_shader_filter_output_storage(node);
  update_node_declaration_and_sockets(ntree, node);
  filter_graph_filter_output_interface_changed(bmain, ntree, node);
}

void EeveeFilterGraphMaterialItemsAccessor::post_item_change(bContext *C, PointerRNA node_ptr)
{
  Main *bmain = CTX_data_main(C);
  bNodeTree &ntree = *reinterpret_cast<bNodeTree *>(node_ptr.owner_id);
  bNode &node = *static_cast<bNode *>(node_ptr.data);
  post_item_change(*bmain, ntree, node);
}

void EeveeFilterGraphMaterialItemsAccessor::post_item_change(Main &bmain,
                                                             bNodeTree &ntree,
                                                             bNode &node)
{
  filter_graph_filter_pass_interface_changed(bmain, ntree, node);
}

}  // namespace nodes

namespace nodes::node_filter_graph_nodes_cc {

static bool graph_node_poll(const bke::bNodeType * /*ntype*/,
                            const bNodeTree *ntree,
                            const char **r_disabled_hint)
{
  if (!STREQ(ntree->idname, eevee_filter_graph_tree_idname.c_str())) {
    *r_disabled_hint = RPT_("Not an Eevee filter graph node tree");
    return false;
  }
  return true;
}

static void graph_node_type_base(bke::bNodeType &ntype,
                                 StringRefNull idname,
                                 const std::optional<int16_t> legacy_type = std::nullopt)
{
  bke::node_type_base(ntype, UString(idname), legacy_type);
  ntype.poll = graph_node_poll;
  ntype.insert_link = node_insert_link_default;
  ntype.gather_link_search_ops = nodes::search_link_ops_for_basic_node;
}

static void declare_operation(NodeDeclarationBuilder &b)
{
  const bNode *node = b.node_or_null();
  if (!node) {
    return;
  }
  using Op = FilterGraphOperation;
  const Op operation = filter_graph_operation(*node);
  if (operation == Op::DilateErode) {
    b.add_input<decl::Image>("Mask"_ustr);
    b.add_input<decl::Int>("Distance"_ustr)
        .default_value(1)
        .min(-256)
        .max(256)
        .description("Positive pixels expand the mask, negative pixels contract it");
    b.add_output<decl::Image>("Mask"_ustr);
    return;
  }

  b.add_input<decl::Image>("Image"_ustr);
  switch (operation) {
    case Op::Blur:
      b.add_input<decl::Int>("Radius"_ustr).default_value(4).min(0).max(2048);
      break;
    case Op::Extend:
      b.add_input<decl::Image>("Mask"_ustr);
      b.add_input<decl::Float>("Distance"_ustr).default_value(32.0f).min(0.0f);
      b.add_input<decl::Float>("Threshold"_ustr).default_value(0.5f).subtype(PROP_FACTOR);
      break;
    case Op::Warp:
      b.add_input<decl::Image>("Field"_ustr)
          .description("XY displacement in pixels or absolute UV coordinates");
      b.add_input<decl::Float>("Scale"_ustr).default_value(1.0f);
      break;
    case Op::Gradient:
      b.add_input<decl::Int>("Radius"_ustr).default_value(1).min(1).max(2048);
      b.add_output<decl::Image>("Gradient"_ustr)
          .description("Signed XY derivative in the red and green channels");
      b.add_output<decl::Image>("Magnitude"_ustr)
          .description("Length of the gradient in the red channel");
      return;
    case Op::BilateralBlur:
      b.add_input<decl::Image>("Guide"_ustr)
          .description("Optional edge guide, defaults to the input image");
      b.add_input<decl::Int>("Radius"_ustr).default_value(3).min(0).max(64);
      b.add_input<decl::Float>("Threshold"_ustr).default_value(0.1f).min(0.0f);
      break;
    case Op::StructureTensor:
      b.add_input<decl::Int>("Smoothing"_ustr).default_value(3).min(0).max(128);
      b.add_output<decl::Image>("Direction"_ustr)
          .description("Unit tangent along the direction of least change");
      b.add_output<decl::Image>("Coherence"_ustr)
          .description("Directional confidence from zero to one");
      return;
    case Op::Kuwahara:
      b.add_input<decl::Int>("Radius"_ustr).default_value(4).min(0).max(64);
      b.add_input<decl::Int>("Smoothing"_ustr).default_value(3).min(0).max(128);
      b.add_input<decl::Float>("Sharpness"_ustr).default_value(0.5f).subtype(PROP_FACTOR);
      b.add_input<decl::Float>("Eccentricity"_ustr).default_value(1.0f).min(0.0f).max(2.0f);
      break;
    case Op::DirectionalBlur:
      b.add_input<decl::Image>("Field"_ustr)
          .description("Optional per-pixel direction in the red and green channels");
      b.add_input<decl::Vector>("Direction"_ustr).default_value({1.0f, 0.0f, 0.0f});
      b.add_input<decl::Float>("Distance"_ustr).default_value(8.0f).min(0.0f);
      b.add_input<decl::Int>("Samples"_ustr).default_value(9).min(1).max(256);
      break;
    default:
      BLI_assert_unreachable();
      break;
  }
  b.add_output<decl::Image>("Image"_ustr);
}

static void register_operations()
{
  static bke::bNodeType types[ARRAY_SIZE(filter_graph_operations)];
  for (const int i : IndexRange(ARRAY_SIZE(filter_graph_operations))) {
    const FilterGraphOperationInfo &info = filter_graph_operations[i];
    bke::bNodeType &type = types[i];
    graph_node_type_base(type, info.idname);
    /* Old graphs still need their original sockets and execution semantics. */
    if (info.operation != FilterGraphOperation::Extend) {
      type.add_ui_poll = [](const bContext *) { return false; };
    }
    type.ui_name = info.name;
    type.ui_description = info.description;
    type.nclass = NODE_CLASS_OP_FILTER;
    type.declare = declare_operation;
    if (info.operation == FilterGraphOperation::Warp) {
      type.updatefunc = [](bNodeTree *tree, bNode *node) {
        bke::node_set_socket_availability(*tree, node->input_socket(2), node->custom1 == 0);
      };
    }
    if (info.operation == FilterGraphOperation::Kuwahara) {
      type.updatefunc = [](bNodeTree *tree, bNode *node) {
        for (const int i : IndexRange(2, 3)) {
          bke::node_set_socket_availability(*tree, node->input_socket(i), node->custom1 == 1);
        }
      };
    }
    if (ELEM(info.operation,
             FilterGraphOperation::Blur,
             FilterGraphOperation::Kuwahara,
             FilterGraphOperation::Warp,
             FilterGraphOperation::Gradient))
    {
      type.draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
        layout.prop(ptr, "mode", UI_ITEM_NONE, "", ICON_NONE);
      };
    }
    bke::node_register_type(type);
  }
}

static void declare_image_size(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Int>("Width"_ustr).min(1).default_value(1024);
  b.add_input<decl::Int>("Height"_ustr).min(1).default_value(1024);
}

static void declare_create_image(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Image>("Reference"_ustr);
  declare_image_size(b);
  b.add_input<decl::Color>("Value"_ustr).default_value({0, 0, 0, 0});
  b.add_output<decl::Image>("Image"_ustr);
}

static void declare_resize(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Image>("Image"_ustr);
  declare_image_size(b);
  b.add_output<decl::Image>("Image"_ustr);
}

static void update_create_image(bNodeTree *tree, bNode *node)
{
  bke::node_set_socket_availability(*tree, node->input_socket(0), node->custom1 == 1);
  bke::node_set_socket_availability(*tree, node->input_socket(1), node->custom1 == 2);
  bke::node_set_socket_availability(*tree, node->input_socket(2), node->custom1 == 2);
}

static void draw_image_texture(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  template_id(&layout, C, ptr, "image", "image.new", "image.open", nullptr);
}

static void declare_dimensions(NodeDeclarationBuilder &b)
{
  b.add_output<decl::Int>("Width"_ustr);
  b.add_output<decl::Int>("Height"_ustr);
  b.add_output<decl::Vector>("Pixel Size"_ustr)
      .description("Normalized width and height of one source pixel");
}

static void declare_image_info(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Image>("Image"_ustr);
  declare_dimensions(b);
}

static void declare_scene_input(NodeDeclarationBuilder &b)
{
  b.use_custom_socket_order();
  PanelDeclarationBuilder *panel = nullptr;
  StringRef previous;
  for (const FilterChannel &channel : filter_channels) {
    if (previous != channel.panel) {
      const bool expanded = STREQ(channel.panel, "Common");
      panel = &b.add_panel(UString(channel.panel)).default_closed(!expanded);
      if (expanded) {
        panel->translation_context("Filter Channels");
      }
      previous = channel.panel;
    }
    if (channel.source == filter_combined) {
      panel->add_output<decl::Image>("Color Image"_ustr).translation_context("Filter Channels");
    }
    else {
      panel->add_output<decl::Image>(UString(channel.name));
    }
  }
}

namespace aov_input {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.is_function_node();
  b.add_output<decl::Image>("Color"_ustr);
  b.add_output<decl::Image>("Value"_ustr);
}

static void node_init(bNodeTree * /*tree*/, bNode *node)
{
  node->storage = MEM_new<NodeEeveeFilterGraphAOVInput>(__func__);
}

static void draw_buttons(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  draw_aov_name_search(layout, C, ptr);
}

}  // namespace aov_input

namespace aov_output {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.is_function_node();
  b.add_input<decl::Image>("Color"_ustr);
  b.add_input<decl::Image>("Value"_ustr);
}

static void node_init(bNodeTree * /*tree*/, bNode *node)
{
  node->storage = MEM_new<NodeEeveeFilterGraphAOVInput>(__func__);
  node->custom1 = SCE_EEVEE_FILTER_STAGE_BEFORE_COMPOSITE;
}

static void draw_buttons(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  draw_aov_name_search(layout, C, ptr);
}

}  // namespace aov_output

namespace filter_material {

NODE_STORAGE_FUNCS(NodeEeveeFilterGraphFilterMaterial);

static void draw_buttons(ui::Layout &layout, bContext *C, PointerRNA *ptr);

static void node_declare(NodeDeclarationBuilder &b)
{
  b.use_custom_socket_order();
  b.allow_any_socket_order();
  b.add_layout(draw_buttons);

  const bNode *node = b.node_or_null();
  const bNodeTree *tree = b.tree_or_null();
  if (node && tree && node->storage != nullptr && filter_graph_filter_pass_has_pass_input(*node)) {
    const NodeEeveeFilterGraphFilterMaterial &storage = node_storage(*node);
    for (const int i : IndexRange(storage.items_num)) {
      const NodeEeveeFilterGraphSocketItem &item = storage.items[i];
      const StringRefNull name = item.name ? item.name : "";
      const std::string identifier =
          EeveeFilterGraphMaterialItemsAccessor::socket_identifier_for_item(item);
      const UString label(name), id(identifier);
      const float *value = item.initial_value;
      switch (item.socket_type()) {
        case SOCK_FLOAT:
          b.add_input<decl::Float>(label, id).subtype(PropertySubType(item.subtype)).default_value(value[0]).min(item.min_value)
              .max(item.max_value).description(item.description);
          break;
        case SOCK_VECTOR:
          b.add_input<decl::Vector>(label, id).subtype(PropertySubType(item.subtype)).default_value(float3(value)).min(item.min_value)
              .max(item.max_value).description(item.description);
          break;
        case SOCK_RGBA:
          b.add_input<decl::Color>(label, id)
              .default_value(ColorGeometry4f(value[0], value[1], value[2], value[3]))
              .description(item.description);
          break;
        case SOCK_INT:
          b.add_input<decl::Int>(label, id)
              .subtype(PropertySubType(item.subtype))
              .default_value(int(std::clamp(double(value[0]), double(INT_MIN), double(INT_MAX))))
              .min(int(std::clamp(double(item.min_value), double(INT_MIN), double(INT_MAX))))
              .max(int(std::clamp(double(item.max_value), double(INT_MIN), double(INT_MAX))))
              .description(item.description);
          break;
        case SOCK_BOOLEAN:
          b.add_input<decl::Bool>(label, id).default_value(value[0] != 0).description(item.description);
          break;
        default:
          b.add_input<decl::Image>(label, id).hide_value()
              .socket_name_ptr(&tree->id, *EeveeFilterGraphMaterialItemsAccessor::item_srna, &item, "name")
              .structure_type(StructureType::Dynamic);
      }
    }
    b.add_input<decl::Extend>(""_ustr, "__extend__"_ustr).structure_type(StructureType::Dynamic);
  }

  bool declared_output = false;
  if (node != nullptr) {
    Material *material = filter_graph_filter_pass_material(*node);
    bNode *filter_output_node = material ? filter_graph_find_filter_output_node(*material) : nullptr;
    if (filter_output_node != nullptr && filter_output_node->storage != nullptr) {
      const NodeShaderFilterOutput &output_storage =
          *static_cast<const NodeShaderFilterOutput *>(filter_output_node->storage);
      for (const int i : IndexRange(output_storage.items_num)) {
        const NodeEeveeFilterGraphSocketItem &item = output_storage.items[i];
        const StringRefNull name = item.name ? item.name : "";
        const std::string identifier = item.identifier == 0 ?
                                           "Image" :
                                           "Image_" + std::to_string(item.identifier);
        b.add_output<decl::Image>(UString(name), UString(identifier))
            .structure_type(StructureType::Dynamic);
        declared_output = true;
      }
    }
  }
  if (!declared_output) {
    b.add_output<decl::Image>("Image"_ustr, "Image"_ustr);
  }
}

static void node_init(bNodeTree * /*tree*/, bNode *node)
{
  NodeEeveeFilterGraphFilterMaterial *data =
      MEM_new<NodeEeveeFilterGraphFilterMaterial>(__func__);
  data->items = nullptr;
  data->items_num = 0;
  data->active_index = -1;
  data->next_identifier = 0;
  data->resolution_scale = 1.0f;
  data->resolution_basis = 1;
  node->storage = data;
  node->flag |= NODE_OPTIONS;
  node->width = 220.0f;
}

static void node_free_storage(bNode *node)
{
  socket_items::destruct_array<EeveeFilterGraphMaterialItemsAccessor>(*node);
  MEM_delete(static_cast<NodeEeveeFilterGraphFilterMaterial *>(node->storage));
}

static void node_copy_storage(bNodeTree * /*dst_tree*/, bNode *dst_node, const bNode *src_node)
{
  const NodeEeveeFilterGraphFilterMaterial &src_storage = node_storage(*src_node);
  auto *dst_storage = MEM_new<NodeEeveeFilterGraphFilterMaterial>(
      __func__, dna::shallow_copy(src_storage));
  dst_node->storage = dst_storage;
  socket_items::copy_array<EeveeFilterGraphMaterialItemsAccessor>(*src_node, *dst_node);
  dst_node->flag |= NODE_OPTIONS;
}

static void node_update(bNodeTree * /*tree*/, bNode *node)
{
  node->flag |= NODE_OPTIONS;
  node->width = std::max(node->width, 200.0f);
}

static void draw_resolution(ui::Layout &layout, PointerRNA *ptr)
{
  layout.prop(ptr, "format", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  layout.prop(ptr, "is_data", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  ui::Layout &mode_row = layout.row(true);
  mode_row.prop(ptr, "resolution_basis", ui::ITEM_R_EXPAND, std::nullopt, ICON_NONE);
  const int basis = RNA_enum_get(ptr, "resolution_basis");
  if (basis == 2) {
    ui::Layout &row = layout.row(true);
    row.prop(ptr, "resolution_width", ui::ITEM_R_SPLIT_EMPTY_NAME, IFACE_("Width"), ICON_NONE);
    row.prop(ptr, "resolution_height", ui::ITEM_R_SPLIT_EMPTY_NAME, IFACE_("Height"), ICON_NONE);
  }
  else {
    if (basis == 1) {
      layout.prop(
          ptr, "resolution_input", ui::ITEM_R_SPLIT_EMPTY_NAME, IFACE_("Reference"), ICON_NONE);
    }
    ui::Layout &row = layout.row(true);
    row.prop(ptr, "resolution_scale", ui::ITEM_R_SPLIT_EMPTY_NAME, IFACE_("Scale"), ICON_NONE);
    row.prop(ptr, "execution_resolution", ui::ITEM_R_ICON_ONLY, "", ICON_PRESET);
  }
}

static void draw_buttons(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  layout.use_property_split_set(false);
  layout.use_property_decorate_set(false);
  ui::Layout &material_row = layout.row(true);
  template_id(&material_row, C, ptr, "material", "node.filter_pass_new_material", nullptr, nullptr);
  draw_resolution(layout, ptr);
}

static void draw_buttons_ex(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  layout.use_property_split_set(false);
  layout.use_property_decorate_set(false);
  ui::Layout &material_row = layout.row(true);
  template_id(&material_row, C, ptr, "material", "node.filter_pass_new_material", nullptr, nullptr);
  draw_resolution(layout, ptr);

  bNodeTree &ntree = *reinterpret_cast<bNodeTree *>(ptr->owner_id);
  bNode &node = *ptr->data_as<bNode>();
  if (filter_graph_filter_pass_has_pass_input(node)) {
    if (ui::Layout *panel = layout.panel(C, "filter_graph_inputs", false, IFACE_("Inputs"))) {
      socket_items::ui::draw_items_list_with_operators<EeveeFilterGraphMaterialItemsAccessor>(
          C, panel, ntree, node);
    }
  }
}

static void node_label(const bNodeTree * /*tree*/,
                       const bNode *node,
                       char *label,
                       int label_maxncpy)
{
  if (node->id != nullptr && GS(node->id->name) == ID_MA) {
    BLI_strncpy(label, node->id->name + 2, label_maxncpy);
    return;
  }
  BLI_strncpy(label, IFACE_("No Filter Material"), label_maxncpy);
}

static bool node_insert_link(bke::NodeInsertLinkParams &params)
{
  NodeEeveeFilterGraphSocketItem *new_item = nullptr;
  if (!filter_graph_filter_pass_has_pass_input(params.node)) {
    const bool touches_virtual_socket =
        (params.link.fromnode == &params.node &&
         STREQ(params.link.fromsock->idname, "NodeSocketVirtual")) ||
        (params.link.tonode == &params.node &&
         STREQ(params.link.tosock->idname, "NodeSocketVirtual"));
    if (touches_virtual_socket) {
      return false;
    }
  }
  const bool keep_link =
      socket_items::try_add_item_via_any_extend_socket<FilterGraphExtendItemsAccessor>(
          params.ntree, params.node, params.node, params.link, std::nullopt, &new_item);
  Main *bmain = params.C ? CTX_data_main(params.C) : params.bmain;
  if (keep_link && new_item != nullptr && bmain != nullptr) {
    EeveeFilterGraphMaterialItemsAccessor::post_item_change(*bmain, params.ntree, params.node);
  }
  return keep_link;
}

static void node_operators()
{
  socket_items::ops::make_common_operators<EeveeFilterGraphMaterialItemsAccessor>();
  WM_operatortype_append([](wmOperatorType *ot) {
    ot->name = "Sync Pass Input Interface";
    ot->idname = EeveeFilterGraphMaterialItemsAccessor::operator_idnames::sync_interface.c_str();
    ot->description = "Copy the material Pass Input interface to this graph node";
    ot->poll = socket_items::ops::editable_node_active_poll<EeveeFilterGraphMaterialItemsAccessor>;
    ot->flag = OPTYPE_UNDO;

    ot->exec = [](bContext *C, wmOperator *op) -> wmOperatorStatus {
      PointerRNA node_ptr = socket_items::ops::get_active_node_to_operate_on(
          C, op, EeveeFilterGraphMaterialItemsAccessor::node_idname);
      if (node_ptr.data == nullptr) {
        return OPERATOR_CANCELLED;
      }

      bNode &node = *static_cast<bNode *>(node_ptr.data);
      bNodeTree &ntree = *reinterpret_cast<bNodeTree *>(node_ptr.owner_id);
      Main *bmain = CTX_data_main(C);
      Material *material = filter_graph_filter_pass_material(node);
      if (material == nullptr) {
        filter_graph_clear_filter_pass_interface(node);
        filter_graph_tag_node_changed(*bmain, ntree, node);
        BKE_report(op->reports, RPT_ERROR, "Filter Material node has no material");
        return OPERATOR_CANCELLED;
      }
      if (!filter_graph_sync_material_interface_to_filter_pass(*bmain, ntree, node)) {
        BKE_report(op->reports, RPT_ERROR, "Filter Material has no Pass Input node");
        return OPERATOR_CANCELLED;
      }
      return OPERATOR_FINISHED;
    };

    socket_items::ops::add_node_identifier_property(ot);
  });
}

static void node_blend_write(const bNodeTree & /*tree*/, const bNode &node, BlendWriter &writer)
{
  socket_items::blend_write<EeveeFilterGraphMaterialItemsAccessor>(&writer, node);
}

static void node_blend_read(bNodeTree & /*tree*/, bNode &node, BlendDataReader &reader)
{
  socket_items::blend_read_data<EeveeFilterGraphMaterialItemsAccessor>(&reader, node);
  node.flag |= NODE_OPTIONS;
  node.width = std::max(node.width, 220.0f);
}

}  // namespace filter_material

}  // namespace nodes::node_filter_graph_nodes_cc

namespace nodes {

static constexpr StringRefNull channel_op = "NODE_OT_filter_stage_channel";

void filter_stage_channel_menu(bContext *C,
                               const bNode &node,
                               const bNodeLink *link,
                               const bNodeSocket *previous_input)
{
  ui::PopupMenu *menu = ui::popup_menu_begin(C, IFACE_("Add Channel"), ICON_NONE);
  ui::Layout &layout = *ui::popup_menu_layout(menu);
  layout.operator_context_set(wm::OpCallContext::ExecDefault);
  StringRef previous;
  for (const FilterChannel &channel : filter_channels) {
    if (!channel.override_bit() || (node.custom2 & channel.override_bit())) {
      continue;
    }
    if (previous != channel.panel) {
      layout.separator();
      layout.label(IFACE_(channel.panel), ICON_NONE);
      previous = channel.panel;
    }
    PointerRNA props = layout.op(channel_op, IFACE_(channel.name), ICON_NONE);
    RNA_int_set(&props, "node_identifier", node.identifier);
    RNA_string_set(&props, "channel", channel.name);
    if (link) {
      RNA_int_set(&props, "source_node", link->fromnode->identifier);
      RNA_string_set(&props, "source_socket", link->fromsock->identifier);
      if (previous_input) {
        RNA_int_set(&props, "previous_node", previous_input->owner_node().identifier);
        RNA_string_set(&props, "previous_socket", previous_input->identifier);
      }
    }
  }
  ui::popup_menu_end(C, menu);
}

}  // namespace nodes

namespace nodes::node_filter_graph_nodes_cc {
namespace stage_output {

static bool insert_link(bke::NodeInsertLinkParams &params)
{
  return !STREQ(params.link.tosock->identifier, "__extend__") && node_insert_link_default(params);
}

static void register_operators()
{
  WM_operatortype_append([](wmOperatorType *ot) {
    ot->idname = channel_op.c_str();
    ot->name = "Channel Override";
    ot->description = "Add or remove a stage override. Unconnected overrides clear the channel";
    ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;
    socket_items::ops::add_node_identifier_property(ot);
    RNA_def_property_flag(RNA_def_string(ot->srna, "channel", nullptr, 0, "Channel", ""),
                          PROP_SKIP_SAVE);
    RNA_def_property_flag(RNA_def_boolean(ot->srna, "remove", false, "Remove", ""),
                          PROP_SKIP_SAVE);
    RNA_def_property_flag(
        RNA_def_int(ot->srna, "source_node", 0, 0, INT_MAX, "Source Node", "", 0, INT_MAX),
        PROP_SKIP_SAVE);
    RNA_def_property_flag(
        RNA_def_string(ot->srna, "source_socket", nullptr, 0, "Source Socket", ""),
        PROP_SKIP_SAVE);
    RNA_def_property_flag(
        RNA_def_int(ot->srna, "previous_node", 0, 0, INT_MAX, "Previous Node", "", 0, INT_MAX),
        PROP_SKIP_SAVE);
    RNA_def_property_flag(
        RNA_def_string(ot->srna, "previous_socket", nullptr, 0, "Previous Socket", ""),
        PROP_SKIP_SAVE);
    ot->invoke = [](bContext *C, wmOperator *op, const wmEvent *) -> wmOperatorStatus {
      if (RNA_struct_property_is_set(op->ptr, "channel")) {
        return op->type->exec(C, op);
      }
      PointerRNA ptr = socket_items::ops::get_active_node_to_operate_on(
          C, op, "EeveeFilterGraphNodeStageOutput");
      if (!ptr.data) {
        return OPERATOR_CANCELLED;
      }
      filter_stage_channel_menu(C, *ptr.data_as<bNode>(), nullptr, nullptr);
      return OPERATOR_INTERFACE;
    };
    ot->exec = [](bContext *C, wmOperator *op) -> wmOperatorStatus {
      PointerRNA ptr = socket_items::ops::get_active_node_to_operate_on(
          C, op, "EeveeFilterGraphNodeStageOutput");
      if (!ptr.data) {
        return OPERATOR_CANCELLED;
      }
      bNodeTree &tree = *reinterpret_cast<bNodeTree *>(ptr.owner_id);
      bNode &node = *ptr.data_as<bNode>();
      const std::string name = RNA_string_get(op->ptr, "channel");
      const bool remove = RNA_boolean_get(op->ptr, "remove");
      if (!filter_channel_bit(name) || bool(node.custom2 & filter_channel_bit(name)) != remove) {
        return OPERATOR_CANCELLED;
      }
      Main &bmain = *CTX_data_main(C);
      const int source_id = RNA_int_get(op->ptr, "source_node");
      bNode *source = nullptr;
      bNodeSocket *socket = nullptr;
      if (source_id && !remove) {
        source = tree.node_by_id(source_id);
        socket = source ? source->output_by_identifier(
                              UString(RNA_string_get(op->ptr, "source_socket"))) :
                          nullptr;
        if (!socket || socket->type != SOCK_IMAGE || !socket->is_available()) {
          return OPERATOR_CANCELLED;
        }
      }
      filter_stage_set_channel(bmain, tree, node, name, !remove);
      if (socket) {
        const int previous = RNA_int_get(op->ptr, "previous_node");
        if (previous) {
          const std::string previous_socket = RNA_string_get(op->ptr, "previous_socket");
          for (bNodeLink &link : tree.links) {
            if (link.fromsock == socket && link.tonode->identifier == previous &&
                previous_socket == link.tosock->identifier)
            {
              bke::node_remove_link(&tree, link);
              break;
            }
          }
        }
        bke::node_add_link(tree, *source, *socket, node, *node.input_by_identifier(UString(name)));
        filter_graph_tag_tree_changed(bmain, tree);
      }
      return OPERATOR_FINISHED;
    };
  });
}

static void node_declare(NodeDeclarationBuilder &b)
{
  b.use_custom_socket_order();
  b.add_default_layout();
  b.add_input<decl::Image>("Image"_ustr).hide_value().translation_context("Filter Channels");
  const bNode *node = b.node_or_null();
  if (!node) {
    return;
  }
  for (const FilterChannel &channel : filter_channels) {
    if (node->custom2 & channel.override_bit()) {
      b.add_input<decl::Image>(UString(channel.name))
          .hide_value()
          .custom_draw([](CustomSocketDrawParams &params) {
            ui::Layout &row = params.layout.row(true);
            row.label(params.label, ICON_NONE);
            row.emboss_set(ui::EmbossType::None);
            PointerRNA props = row.op(channel_op, "", ICON_X);
            RNA_int_set(&props, "node_identifier", params.node.identifier);
            RNA_string_set(&props, "channel", params.socket.identifier);
            RNA_boolean_set(&props, "remove", true);
          });
    }
  }
  if (uint16_t(node->custom2) != UINT16_MAX) {
    b.add_input<decl::Extend>(""_ustr, "__extend__"_ustr)
        .custom_draw([](CustomSocketDrawParams &params) {
          PointerRNA props = params.layout.op(channel_op, IFACE_("Add Channel"), ICON_ADD);
          RNA_int_set(&props, "node_identifier", params.node.identifier);
        });
  }
}

static void node_init(bNodeTree *tree, bNode *node)
{
  node->custom1 = SCE_EEVEE_FILTER_STAGE_BEFORE_POSTFX;
  if (tree != nullptr) {
    filter_graph_stage_output_activate(*tree, *node);
  }
  else {
    node->flag |= NODE_DO_OUTPUT;
  }
}

static void draw_buttons(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "execution_stage", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
}

}  // namespace stage_output

}  // namespace nodes::node_filter_graph_nodes_cc

namespace nodes {
StructRNA **EeveeFilterGraphMaterialItemsAccessor::item_srna =
    &RNA_EeveeFilterGraphSocketItem;
}  // namespace nodes

void register_node_type_eevee_filter_graph_images()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  file_ns::register_operations();
  static bke::bNodeType sdf;
  file_ns::graph_node_type_base(sdf, "EeveeFilterGraphNodeMaskToSDF");
  sdf.add_ui_poll = [](const bContext *) { return false; };
  sdf.ui_name = "Mask to SDF";
  sdf.ui_description = "Compute signed pixel distance and nearest boundary coordinates";
  sdf.nclass = NODE_CLASS_CONVERTER;
  sdf.declare = [](nodes::NodeDeclarationBuilder &b) {
    b.add_input<nodes::decl::Image>("Mask"_ustr);
    b.add_input<nodes::decl::Float>("Threshold"_ustr).default_value(0.5f).subtype(PROP_FACTOR);
    b.add_output<nodes::decl::Image>("Distance"_ustr, "SDF"_ustr)
        .description("Distance in source pixels, negative inside, zero on the inner boundary");
    b.add_output<nodes::decl::Image>("Nearest UV"_ustr)
        .description("Nearest boundary pixel center, or (-1, -1) for a uniform mask");
  };
  bke::node_register_type(sdf);

  static bke::bNodeType create;
  file_ns::graph_node_type_base(create, "EeveeFilterGraphNodeCreateImage");
  create.ui_name = "Create Image";
  create.ui_description = "Initialize a temporary GPU image for this graph execution";
  create.nclass = NODE_CLASS_INPUT;
  create.declare = file_ns::declare_create_image;
  create.updatefunc = file_ns::update_create_image;
  create.draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
    layout.prop(ptr, "size_mode", UI_ITEM_NONE, std::nullopt, ICON_NONE);
    layout.prop(ptr, "format", UI_ITEM_NONE, std::nullopt, ICON_NONE);
    layout.prop(ptr, "is_data", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  };
  bke::node_register_type(create);

  static bke::bNodeType resize;
  file_ns::graph_node_type_base(resize, "EeveeFilterGraphNodeResize");
  resize.ui_name = "Resize";
  resize.ui_description = "Resample an image to the specified pixel dimensions";
  resize.nclass = NODE_CLASS_CONVERTER;
  resize.declare = file_ns::declare_resize;
  bke::node_register_type(resize);

  static bke::bNodeType texture;
  file_ns::graph_node_type_base(texture, "EeveeFilterGraphNodeImageTexture");
  texture.ui_name = "Image Texture";
  texture.ui_description = "Use a two-dimensional Blender image at its source resolution";
  texture.nclass = NODE_CLASS_INPUT;
  texture.declare = [](nodes::NodeDeclarationBuilder &b) {
    b.add_output<nodes::decl::Image>("Image"_ustr);
  };
  texture.draw_buttons = file_ns::draw_image_texture;
  bke::node_register_type(texture);
}

void register_node_type_eevee_filter_graph_dimensions()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  static bke::bNodeType resolution;
  file_ns::graph_node_type_base(resolution, "EeveeFilterGraphNodeRenderResolution");
  resolution.ui_name = "Render Resolution";
  resolution.ui_description = "Dimensions of the current render stage in pixels";
  resolution.nclass = NODE_CLASS_INPUT;
  resolution.declare = file_ns::declare_dimensions;
  bke::node_register_type(resolution);

  static bke::bNodeType info;
  file_ns::graph_node_type_base(info, "EeveeFilterGraphNodeImageInfo");
  info.ui_name = "Image Info";
  info.ui_description = "Read image dimensions before resampling for a pass";
  info.nclass = NODE_CLASS_CONVERTER;
  info.declare = file_ns::declare_image_info;
  bke::node_register_type(info);
}

void register_node_type_eevee_filter_graph_scene_color()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  static bke::bNodeType ntype;
  file_ns::graph_node_type_base(
      ntype, "EeveeFilterGraphNodeSceneColor", EEVEE_FILTER_GRAPH_NODE_SCENE_COLOR);
  ntype.ui_name = "Scene Input";
  ntype.ui_description = "Current stage input image handles";
  ntype.enum_name_legacy = "SCENE_COLOR";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::declare_scene_input;
  bke::node_register_type(ntype);
}

void register_node_type_eevee_filter_graph_aov_input()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  static bke::bNodeType ntype;
  file_ns::graph_node_type_base(
      ntype, "EeveeFilterGraphNodeAOVInput", EEVEE_FILTER_GRAPH_NODE_AOV_INPUT);
  ntype.ui_name = "AOV Input";
  ntype.ui_description = "Read a view-layer AOV as image handles";
  ntype.enum_name_legacy = "AOV_INPUT";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::aov_input::node_declare;
  ntype.initfunc = file_ns::aov_input::node_init;
  ntype.draw_buttons = file_ns::aov_input::draw_buttons;
  bke::node_type_storage(
      ntype, "NodeEeveeFilterGraphAOVInput", node_free_standard_storage, node_copy_standard_storage);
  bke::node_register_type(ntype);
}

void register_node_type_eevee_filter_graph_aov_output()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  static bke::bNodeType ntype;
  file_ns::graph_node_type_base(
      ntype, "EeveeFilterGraphNodeAOVOutput", EEVEE_FILTER_GRAPH_NODE_AOV_OUTPUT);
  ntype.ui_name = "AOV Output";
  ntype.ui_description = "Write an image handle into a view-layer AOV";
  ntype.enum_name_legacy = "AOV_OUTPUT";
  ntype.nclass = NODE_CLASS_OUTPUT;
  ntype.declare = file_ns::aov_output::node_declare;
  ntype.initfunc = file_ns::aov_output::node_init;
  ntype.draw_buttons = file_ns::aov_output::draw_buttons;
  bke::node_type_storage(
      ntype, "NodeEeveeFilterGraphAOVInput", node_free_standard_storage, node_copy_standard_storage);
  bke::node_register_type(ntype);
}

void register_node_type_eevee_filter_graph_filter_material()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  static bke::bNodeType ntype;
  file_ns::graph_node_type_base(
      ntype, "EeveeFilterGraphNodeFilterMaterial", EEVEE_FILTER_GRAPH_NODE_FILTER_MATERIAL);
  ntype.ui_name = "Filter Pass";
  ntype.ui_description = "Invoke an Eevee filter material with image-handle inputs";
  ntype.enum_name_legacy = "FILTER_MATERIAL";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = file_ns::filter_material::node_declare;
  ntype.initfunc = file_ns::filter_material::node_init;
  ntype.updatefunc = file_ns::filter_material::node_update;
  ntype.insert_link = file_ns::filter_material::node_insert_link;
  ntype.labelfunc = file_ns::filter_material::node_label;
  ntype.draw_buttons = file_ns::filter_material::draw_buttons;
  ntype.draw_buttons_ex = file_ns::filter_material::draw_buttons_ex;
  ntype.register_operators = file_ns::filter_material::node_operators;
  ntype.blend_write_storage_content = file_ns::filter_material::node_blend_write;
  ntype.blend_data_read_storage_content = file_ns::filter_material::node_blend_read;
  bke::node_type_storage(ntype,
                         "NodeEeveeFilterGraphFilterMaterial",
                         file_ns::filter_material::node_free_storage,
                         file_ns::filter_material::node_copy_storage);
  bke::node_register_type(ntype);
}

void register_node_type_eevee_filter_graph_stage_output()
{
  namespace file_ns = nodes::node_filter_graph_nodes_cc;
  static bke::bNodeType ntype;
  file_ns::graph_node_type_base(
      ntype, "EeveeFilterGraphNodeStageOutput", EEVEE_FILTER_GRAPH_NODE_STAGE_OUTPUT);
  ntype.ui_name = "Stage Output";
  ntype.ui_description = "Output the filter graph result for a render stage";
  ntype.enum_name_legacy = "STAGE_OUTPUT";
  ntype.nclass = NODE_CLASS_OUTPUT;
  ntype.declare = file_ns::stage_output::node_declare;
  ntype.insert_link = file_ns::stage_output::insert_link;
  ntype.register_operators = file_ns::stage_output::register_operators;
  ntype.initfunc = file_ns::stage_output::node_init;
  ntype.draw_buttons = file_ns::stage_output::draw_buttons;
  ntype.no_muting = true;
  bke::node_register_type(ntype);
}

}  // namespace blender
