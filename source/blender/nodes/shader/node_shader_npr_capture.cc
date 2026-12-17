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
#include "NOD_npr_capture.hh"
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

bool has_capture(const bNodeTree &tree)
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
  Vector<bNode *> roots;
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
          if (step.reference < 0 || plan.steps[id].padding > step.padding) {
            step.reference = step.inputs.size();
            step.padding = plan.steps[id].padding;
          }
          step.inputs.append(id);
        }
        continue;
      }
      needs_surface |= ELEM(node->type_legacy, SH_NODE_NPR_SCREEN_DISPLACE, SH_NODE_NPR_REFRACTION) ||
                       node->is_type("ShaderNodeForeachLightOutput"_ustr);
      region_info |= node->type_legacy == SH_NODE_NPR_REGION_INFO;
      for (bNodeSocket *socket : node->input_sockets()) {
        for (const bNodeLink *link : socket->directly_linked_links()) {
          if (link->is_used()) {
            pending.append(link->fromnode);
          }
        }
      }
    }
    if (extend) {
      if (step.inputs.size() != 1) {
        plan.error = "Image Extend requires a captured image";
        return -1;
      }
      step.padding += step.radius;
      step.format = plan.steps[step.inputs.first()].format;
    }
    const int index = roots.size();
    if (!extend && &root != output && step.inputs.is_empty() && !region_info &&
        step.scale == 1.0f && step.format == ImageFormat::Color &&
        !root.input_socket(1).is_directly_linked() &&
        root.input_socket(1).default_value_typed<bNodeSocketValueFloat>()->value == 1.0f &&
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
    roots.append(&root);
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
    roots.append(nullptr);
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

void lower(bNodeTree &tree, const int stage)
{
  Compiler compiler(tree);
  const Plan &plan = compiler.plan;
  if (plan.steps.is_empty() && plan.error.empty()) {
    return;
  }
  const int index = stage ? stage : plan.geometry;
  bNode *output = compiler.output;
  if (!output) {
    return;
  }
  if (!plan.error.empty() || index < 0 || index >= plan.steps.size()) {
    bke::node_unlink_node(tree, *output);
    bke::node_free_node(&tree, *output);
    BKE_ntree_update_without_main(tree);
    return;
  }
  bNode *root = compiler.roots[index];
  const Plan::Step &step = plan.steps[index];
  if (root != output) {
    bke::node_remove_socket_links(tree, output->input_socket(2));
    for (int i : IndexRange(2)) {
      bNodeSocket &src = root->input_socket(i);
      bNodeSocket &dst = output->input_socket(i);
      bke::node_remove_socket_links(tree, dst);
      if (src.link) {
        bke::node_add_link(tree, *src.link->fromnode, *src.link->fromsock, *output, dst);
      }
      else if (i == 0) {
        *dst.default_value_typed<bNodeSocketValueRGBA>() = *src.default_value_typed<bNodeSocketValueRGBA>();
      }
      else {
        *dst.default_value_typed<bNodeSocketValueFloat>() = *src.default_value_typed<bNodeSocketValueFloat>();
      }
    }
  }
  output->custom2 = root->runtime->original ?
                        root->runtime->original->input_socket(1).is_logically_linked() :
                        root->input_socket(1).link != nullptr;
  for (const int i : step.inputs.index_range()) {
    bNode *source = compiler.roots[step.inputs[i]];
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
  capture.initfunc = [](bNodeTree *, bNode *node) { node->custom3 = 1.0f; };
  capture.declare = [](NodeDeclarationBuilder &b) {
    b.add_input<decl::Color>("Color"_ustr);
    b.add_input<decl::Float>("Alpha"_ustr).default_value(1.0f).min(0).max(1).subtype(PROP_FACTOR);
    b.add_output<decl::Image>("Image"_ustr);
  };
  capture.draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
    layout.prop(ptr, "image_format", UI_ITEM_NONE, std::nullopt, ICON_NONE);
    layout.prop(ptr, "scale", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  };
  capture.gpu_fn = npr::image_input;
  bke::node_register_type(capture);

  sh_node_type_base(&extend, "ShaderNodeNPR_ImageExtend"_ustr, SH_NODE_NPR_IMAGE_EXTEND);
  extend.enum_name_legacy = "NPR_IMAGE_EXTEND";
  extend.ui_name = "Image Extend";
  extend.ui_description = "Expand the processing region of a captured image";
  extend.nclass = NODE_CLASS_OP_VECTOR;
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
