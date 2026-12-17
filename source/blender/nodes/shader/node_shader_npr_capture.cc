/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_lib_id.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_node_tree_zones.hh"
#include "BLI_set.hh"
#include <algorithm>
#include "NOD_npr_capture.hh"
#include "NOD_node_extra_info.hh"
#include "RNA_access.hh"
#include "NOD_shader_nodes_inline.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"
#include "node_shader_util.hh"

namespace blender {
namespace nodes::npr {

static bool is_boundary(const bNode &node)
{
  return ELEM(node.type_legacy, SH_NODE_NPR_CAPTURE_IMAGE, SH_NODE_NPR_IMAGE_EXTEND);
}

static bool has_capture(const bNodeTree &tree)
{
  Set<const bNodeTree *> seen;
  Vector<const bNodeTree *> pending = {&tree};
  while (!pending.is_empty()) {
    const bNodeTree *current = pending.pop_last();
    if (!seen.add(current)) {
      continue;
    }
    for (const bNode &node : current->nodes) {
      if (node.is_muted()) {
        continue;
      }
      if (is_boundary(node)) {
        return true;
      }
      if (node.is_group() && node.id) {
        pending.append(reinterpret_cast<const bNodeTree *>(node.id));
      }
    }
  }
  return false;
}

/* Resolve on the inlined tree so separate calls to the same group have distinct producers.
 * A boundary is a leaf for its consumers, even when reached via an ordinary numeric expression. */
struct Compiler {
  Plan plan;
  Map<bNode *, int> producers;
  bNode *output = nullptr;
  bool geometry_required = false;

  int resolve(bNode &root)
  {
    if (const int *index = producers.lookup_ptr(&root)) {
      return *index;
    }
    Plan::Step step;
    step.name = root.name;
    step.node_id = root.identifier;
    const bool extend = root.type_legacy == SH_NODE_NPR_IMAGE_EXTEND;
    if (extend) {
      step.radius = root.custom1;
    }
    else if (&root != output) {
      step.format = ImageFormat(root.custom1);
      step.scale = root.custom3;
    }
    Set<bNode *> seen;
    Vector<bNode *> pending = {&root};
    bool needs_surface = false;
    bool region_info = false;
    Vector<bNode *> queries;
    while (!pending.is_empty()) {
      bNode *node = pending.pop_last();
      if (!seen.add(node)) {
        continue;
      }
      if (node != &root && is_boundary(*node)) {
        const int id = resolve(*node);
        if (!plan.error.empty()) {
          return -1;
        }
        if (!step.inputs.contains(id)) {
          step.padding = std::max(step.padding, plan.steps[id].padding);
          step.inputs.append(id);
        }
        continue;
      }
      needs_surface |= ELEM(node->type_legacy, SH_NODE_NPR_SCREEN_DISPLACE, SH_NODE_NPR_REFRACTION) ||
                       node->is_type("ShaderNodeForeachLightOutput"_ustr);
      if (node->type_legacy == SH_NODE_NPR_REGION_INFO) {
        region_info = true;
        if (bNodeLink *link = node->input_socket(0).link) {
          queries.append(link->fromnode);
        }
      }
      for (bNodeSocket *socket : node->input_sockets()) {
        for (const bNodeLink *link : socket->directly_linked_links()) {
          if (link->is_used()) {
            pending.append(link->fromnode);
          }
        }
      }
    }
    for (bNode *node : queries) {
      if (const int *id = producers.lookup_ptr(node)) {
        if (plan.steps[*id].padding > 0) {
          step.region_queries.append_non_duplicates(step.inputs.first_index_of(*id));
        }
      }
    }
    if (extend) {
      const bNodeLink *source = root.input_socket(0).link;
      if (source && source->fromnode->type_legacy == SH_NODE_NPR_INPUT) {
        /* Combined is already available from the surface extraction. Materialize
         * other original buffers once on their unextended surface. */
        if (source->fromsock->index() == 0) {
          step.inputs.append(0);
        }
        else {
          Plan::Step original;
          original.node_id = root.identifier;
          original.name = source->fromsock->name;
          step.inputs.append(plan.steps.size());
          plan.steps.append(std::move(original));
        }
      }
      if (step.inputs.size() != 1) {
        plan.error = "Image Extend needs an NPR Input or captured image";
        return -1;
      }
      step.padding += step.radius;
      step.format = plan.steps[step.inputs.first()].format;
    }
    const int index = plan.steps.size();
    if (!extend && &root != output && step.inputs.is_empty() && !region_info &&
        step.scale == 1.0f && step.format == ImageFormat::Color &&
        root.input_socket(0).is_directly_linked() &&
        (plan.geometry < 0 || (needs_surface && !geometry_required)))
    {
      plan.geometry = index;
      geometry_required = needs_surface;
    }
    if (needs_surface && plan.geometry != index && (index > 1 || &root != output)) {
      plan.error = step.name + ": capture the geometry-only expression before image processing";
      return -1;
    }
    producers.add(&root, index);
    plan.steps.append(std::move(step));
    return index;
  }

  explicit Compiler(bNodeTree &tree)
  {
    tree.ensure_topology_cache();
    if (tree.has_available_link_cycle()) {
      plan.error = "Cyclic NPR image dependency";
      return;
    }
    const bke::bNodeTreeZones *zones = tree.zones();
    for (bNode &node : tree.nodes) {
      if (node.type_legacy == SH_NODE_NPR_OUTPUT && !output) {
        output = &node;
      }
      if (is_boundary(node) && (!zones || zones->get_zone_by_node(node.identifier))) {
        plan.error = std::string(node.name) + ": place capture outside shader zones";
        return;
      }
    }
    if (!output) {
      return;
    }
    /* Side effects run only during the geometry submission. Never bind a future
     * image as a geometry input or clone the write into every local shader. */
    Vector<bNode *> writers;
    for (bNode &node : tree.nodes) {
      if (ELEM(node.type_legacy, SH_NODE_OUTPUT_AOV, SH_NODE_OUTLINE_CONTROL)) {
        plan.geometry_writes = true;
        writers.append(&node);
      }
    }
    Set<bNode *> seen;
    while (!writers.is_empty()) {
      bNode *node = writers.pop_last();
      if (!seen.add(node)) {
        continue;
      }
      if (is_boundary(*node)) {
        plan.error = std::string(node->name) + ": geometry outputs cannot depend on a capture";
        return;
      }
      for (bNodeSocket *socket : node->input_sockets()) {
        if (socket->link && socket->link->is_used()) {
          writers.append(socket->link->fromnode);
        }
      }
    }
    plan.output_id = output->identifier;
    plan.steps.append_as();
    resolve(*output);
    if (plan.steps.size() <= 2 && plan.error.empty()) {
      plan.steps.clear();
    }
  }
};

Plan compile(const bNodeTree &tree)
{
  if (!has_capture(tree)) {
    return {};
  }
  bNodeTree *local = bke::node_tree_add_tree(nullptr, "Capture", tree.idname);
  local->flag |= NTREE_IS_GPU_SHADER_INTERNAL;
  InlineShaderNodeTreeParams params;
  params.allow_preserving_repeat_zones = true;
  params.target_engine_ = SHD_OUTPUT_EEVEE;
  Plan plan;
  if (inline_shader_node_tree(tree, *local, params)) {
    plan = std::move(Compiler(*local).plan);
    for (const auto &message : params.r_error_messages) {
      if (message.fatal) {
        plan.error = message.message;
        break;
      }
    }
  }
  else {
    plan.error = "Cannot resolve NPR capture dependencies";
  }
  BKE_id_free(nullptr, &local->id);
  return plan;
}

void lower(bNodeTree &tree, const Plan &plan, const int stage)
{
  /* The same inliner assigns sequential IDs in each private copy. The plan stores
   * IDs only, never pointers into a different material's transient node tree. */
  tree.ensure_topology_cache();
  const int index = stage ? stage : plan.geometry;
  bNode *output = tree.node_by_id(plan.output_id);
  if (!output || output->type_legacy != SH_NODE_NPR_OUTPUT) {
    return;
  }
  if (index < 0) {
    bke::node_unlink_node(tree, *output);
    bke::node_free_node(&tree, *output);
    BKE_ntree_update_without_main(tree);
    return;
  }
  const Plan::Step &step = plan.steps[index];
  bNode *root = tree.node_by_id(step.node_id);
  if (!root) {
    return;
  }
  if (root != output) {
    bNodeSocket &src = root->input_socket(0);
    bNodeSocket &dst = output->input_socket(0);
    bke::node_remove_socket_links(tree, dst);
    bke::node_remove_socket_links(tree, output->input_socket(1));
    output->input_socket(1).default_value_typed<bNodeSocketValueFloat>()->value = 1.0f;
    output->runtime->original = nullptr;
    if (src.link) {
      bke::node_add_link(tree, *src.link->fromnode, *src.link->fromsock, *output, dst);
    }
    else {
      float *color = dst.default_value_typed<bNodeSocketValueRGBA>()->value;
      color[3] = 1.0f;
      if (src.type == SOCK_FLOAT) {
        color[0] = color[1] = color[2] = src.default_value_typed<bNodeSocketValueFloat>()->value;
      }
      else if (src.type == SOCK_VECTOR) {
        std::copy_n(src.default_value_typed<bNodeSocketValueVector>()->value, 3, color);
      }
      else {
        std::copy_n(src.default_value_typed<bNodeSocketValueRGBA>()->value, 4, color);
      }
    }
  }
  for (const int i : step.inputs.index_range()) {
    bNode *source = tree.node_by_id(plan.steps[step.inputs[i]].node_id);
    if (!source) {
      continue;
    }
    source->custom2 = i;
    for (bNodeSocket *socket : source->input_sockets()) {
      bke::node_remove_socket_links(tree, *socket);
    }
  }
  if (stage) {
    for (bNode &node : tree.nodes.items_mutable()) {
      if (ELEM(node.type_legacy, SH_NODE_OUTPUT_AOV, SH_NODE_OUTLINE_CONTROL)) {
        bke::node_unlink_node(tree, node);
        bke::node_free_node(&tree, node);
      }
    }
  }
  BKE_ntree_update_without_main(tree);
}

static void experimental_info(NodeExtraInfoParams &params)
{
  NodeExtraInfoRow row;
  row.text = RPT_("Experimental");
  row.tooltip = TIP_("This node is experimental and may change in future versions");
  row.icon = ICON_EXPERIMENTAL;
  params.rows.append(std::move(row));
}

static int image_input(GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *,
                       GPUNodeStack *out)
{
  const float index = float(node->custom2);
  return GPU_link(mat, "node_filter_graph_input", GPU_constant(&index), &out[0].link);
}
}  // namespace nodes::npr

void register_node_types_npr_capture()
{
  using namespace nodes;
  static bke::bNodeType capture, extend, region;
  sh_node_type_base(&capture, "ShaderNodeNPR_CaptureImage"_ustr, SH_NODE_NPR_CAPTURE_IMAGE);
  capture.enum_name_legacy = "NPR_CAPTURE_IMAGE";
  capture.ui_name = "Capture Image";
  capture.ui_description = "Store the visible surface result for subsequent image sampling";
  capture.nclass = NODE_CLASS_CONVERTER;
  capture.add_ui_poll = npr_shader_nodes_poll;
  capture.no_muting = true;
  capture.get_extra_info = npr::experimental_info;
  capture.initfunc = [](bNodeTree *, bNode *node) { node->custom3 = 1.0f; };
  capture.declare = [](NodeDeclarationBuilder &b) {
    const bNode *node = b.node_or_null();
    switch (node ? npr::ImageFormat(node->custom1) : npr::ImageFormat::Color) {
      case npr::ImageFormat::Value:
        b.add_input<decl::Float>("Value"_ustr, "Color"_ustr);
        break;
      case npr::ImageFormat::Vector2D:
        b.add_input<decl::Vector>("Vector"_ustr, "Color"_ustr).dimensions(2);
        break;
      case npr::ImageFormat::Vector3D:
        b.add_input<decl::Vector>("Vector"_ustr, "Color"_ustr);
        break;
      case npr::ImageFormat::Color:
        b.add_input<decl::Color>("Color"_ustr).default_value({0, 0, 0, 1});
        break;
    }
    b.add_output<decl::Image>("Image"_ustr);
  };
  capture.draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
    layout.prop(ptr, "image_format", UI_ITEM_NONE, IFACE_("Type"), ICON_NONE);
    layout.prop(ptr, "resolution", UI_ITEM_NONE, IFACE_("Size"), ICON_NONE);
    if (RNA_enum_get(ptr, "resolution") == 0) {
      layout.prop(ptr, "scale", UI_ITEM_NONE, std::nullopt, ICON_NONE);
    }
  };
  capture.gpu_fn = npr::image_input;
  bke::node_register_type(capture);

  sh_node_type_base(&extend, "ShaderNodeNPR_ImageExtend"_ustr, SH_NODE_NPR_IMAGE_EXTEND);
  extend.enum_name_legacy = "NPR_IMAGE_EXTEND";
  extend.ui_name = "Image Extend";
  extend.ui_description = "Expand the processing region of a captured image";
  extend.nclass = NODE_CLASS_OP_VECTOR;
  extend.get_extra_info = npr::experimental_info;
  extend.add_ui_poll = npr_shader_nodes_poll;
  extend.initfunc = [](bNodeTree *, bNode *node) { node->custom1 = 8; };
  extend.declare = [](NodeDeclarationBuilder &b) {
    b.add_input<decl::Image>("Image"_ustr).hide_value();
    b.add_output<decl::Image>("Image"_ustr);
  };
  extend.draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
    layout.prop(ptr, "radius", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  };
  extend.gpu_fn = npr::image_input;
  bke::node_register_type(extend);

  sh_node_type_base(&region, "ShaderNodeNPR_RegionInfo"_ustr, SH_NODE_NPR_REGION_INFO);
  region.enum_name_legacy = "NPR_REGION_INFO";
  region.ui_name = "Region Info";
  region.ui_description = "Visible source and target of the current computation pixel";
  region.nclass = NODE_CLASS_INPUT;
  region.add_ui_poll = npr_shader_nodes_poll;
  region.declare = [](NodeDeclarationBuilder &b) {
    b.add_input<decl::Image>("Image"_ustr).hide_value().description(
        "Read the region of this image, or the current processing region when unconnected");
    b.add_output<decl::Bool>("Is Surface"_ustr);
    b.add_output<decl::Bool>("Is Extended"_ustr);
    b.add_output<decl::Vector>("Source UV"_ustr);
    b.add_output<decl::Vector>("Target UV"_ustr);
    b.add_output<decl::Vector>("Offset"_ustr);
    b.add_output<decl::Float>("Distance"_ustr);
  };
  region.gpu_fn = [](GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *in,
                     GPUNodeStack *out) -> int {
    return GPU_stack_link(mat, node, "npr_region_info", in, out);
  };
  bke::node_register_type(region);
}

}  // namespace blender
