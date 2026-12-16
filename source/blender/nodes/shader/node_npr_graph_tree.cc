/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>

#include "BKE_context.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "NOD_common.hh"
#include "NOD_npr_graph.hh"
#include "NOD_shader.h"
#include "NOD_socket.hh"
#include "NOD_socket_search_link.hh"
#include "RNA_access.hh"
#include "RNA_prototypes.hh"
#include "UI_interface_c.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"
#include "node_common.h"
#include "node_shader_util.hh"
#include "node_util.hh"

namespace blender {
namespace nodes::npr_graph {

ImageFormat image_format(const bNodeTree &tree)
{
  tree.ensure_topology_cache();
  const auto outputs = tree.nodes_by_type("ShaderNodeNPR_Output"_ustr);
  return outputs.is_empty() ? ImageFormat::Color : ImageFormat(outputs.first()->custom1);
}

struct DependencyResolver {
  using Image = Dependencies::Image;
  using Step = Dependencies::Step;
  Dependencies &graph;

  /* A group definition can occur more than once in the dependency graph. */
  struct Scope {
    const bNode *caller = nullptr;
    Scope *parent = nullptr;
    Map<const bNode *, std::unique_ptr<Scope>> children;
    Map<const bNode *, int> producers;
    Set<const bNodeSocket *> visiting;
  };

  /* Both image links and parameter defaults follow the same group instance path. */
  Image resolve(Scope &scope, const bNodeSocket *input, const bNodeSocket **parameter = nullptr)
  {
    if (parameter && input && input->type == (*parameter)->type) {
      *parameter = input;
    }
    if (!input || !input->is_directly_linked()) {
      return {};
    }
    if (!scope.visiting.add(input)) {
      graph.valid = false;
      return {};
    }
    const bNodeLink &link = *input->directly_linked_links().first();
    Image image;
    if (link.is_used()) {
      image = resolve_output(scope, *link.fromnode, *link.fromsock, parameter);
    }
    scope.visiting.remove(input);
    return image;
  }

  Image resolve_output(Scope &scope,
                       const bNode &node,
                       const bNodeSocket &output,
                       const bNodeSocket **parameter)
  {
    if (node.is_reroute()) {
      return resolve(scope, node.inputs.first(), parameter);
    }
    if (node.is_muted()) {
      const bNodeSocket *input = output.internal_link_input();
      return resolve(scope, input ? input : node.inputs.first(), parameter);
    }
    if (node.is_group_input() && scope.caller) {
      return resolve(*scope.parent,
                     scope.caller->input_by_identifier(output.identifier_ustr()),
                     parameter);
    }
    if (node.is_group()) {
      for (const Scope *s = &scope; s; s = s->parent) {
        if (s->caller && s->caller->id == node.id) {
          graph.valid = false;
          return {};
        }
      }
      const auto *group = reinterpret_cast<const bNodeTree *>(node.id);
      if (!group) {
        graph.valid = false;
        return {};
      }
      group->ensure_topology_cache();
      const bNode *end = group->group_output_node();
      auto &child = scope.children.lookup_or_add_default(&node);
      if (!child) {
        child = std::make_unique<Scope>();
        child->parent = &scope;
        child->caller = &node;
      }
      return resolve(*child,
                     end ? end->input_by_identifier(output.identifier_ustr()) : nullptr,
                     parameter);
    }
    if (parameter) {
      graph.valid = false;
      return {};
    }
    if (node.type_legacy == NPR_GRAPH_INPUT) {
      return {0, 0};
    }
    const bool extend = node.type_legacy == NPR_GRAPH_IMAGE_EXTEND;
    if ((!extend && (node.type_legacy != NPR_GRAPH_PASS || !node.id)) || output.index() >= 32) {
      graph.valid = false;
      return {};
    }
    int index = scope.producers.lookup_default(&node, -1);
    if (index < 0) {
      Step step;
      step.node = &node;
      if (extend) {
        const bNodeSocket *radius = &node.input_socket(1);
        resolve(scope, radius, &radius);
        step.radius = radius->default_value_typed<bNodeSocketValueInt>()->value;
        if (step.radius <= 0) {
          return resolve(scope, node.inputs.first());
        }
        step.radius = std::min(step.radius, 128);
      }
      for (const bNodeSocket *socket : node.input_sockets()) {
        Image image;
        if (socket->type == SOCK_IMAGE) {
          image = resolve(scope, socket);
        }
        else if (!extend) {
          resolve(scope, socket, &socket);
        }
        else {
          continue;
        }
        step.sockets.append(socket);
        step.inputs.append(image);
      }
      if (extend && step.inputs.first().producer < 0) {
        graph.valid = false;
        return {};
      }
      index = graph.steps.size();
      scope.producers.add(&node, index);
      graph.steps.append(std::move(step));
    }
    graph.steps[index].outputs |= 1u << output.index();
    return {index, output.index()};
  }
};

Dependencies::Dependencies(bNodeTree &graph)
{
  graph.ensure_topology_cache();
  const bNode *end = nullptr;
  for (const bNode *node : graph.nodes_by_type("NPRGraphNodeOutput"_ustr)) {
    if (!node->is_muted() && (!end || (node->flag & NODE_DO_OUTPUT))) {
      end = node;
    }
  }
  steps.append_as();
  steps[0].outputs = 1;
  if (!end) {
    return;
  }
  DependencyResolver resolver{*this};
  DependencyResolver::Scope root;
  result = resolver.resolve(root, end->inputs.first());
  if (!valid) {
    return;
  }
  /* Only a primary, full-resolution surface pass can run in the geometry draw. A shared
   * upstream pass has one step even when multiple group outputs lead back to it. */
  for (const int i : steps.index_range().drop_front(1)) {
    const Step &step = steps[i];
    const bNode &node = *step.node;
    if (node.type_legacy != NPR_GRAPH_PASS || step.outputs != 1 || node.custom1 != 0 ||
        node.custom3 != 1.0f ||
        std::ranges::any_of(step.inputs, [](Image image) { return image.producer > 0; }))
    {
      continue;
    }
    const auto *shader = reinterpret_cast<const bNodeTree *>(node.id);
    shader->ensure_topology_cache();
    if (image_format(*shader) == ImageFormat::Color &&
        shader->nodes_by_type("ShaderNodeNPR_PassInput"_ustr).is_empty() &&
        shader->nodes_by_type("ShaderNodeNPR_RegionInfo"_ustr).is_empty())
    {
      geometry = i;
      break;
    }
  }
}

static void context_tree(const bContext *C, bke::bNodeTreeType *, bNodeTree **tree,
                         ID **id, ID **from)
{
  Object *ob = CTX_data_active_object(C);
  Material *mat = ob ? BKE_object_material_get(ob, ob->actcol) : nullptr;
  bNodeTree *binding = mat ? npr_binding_get(mat->nodetree) : nullptr;
  *tree = binding && binding->type == NTREE_NPR_GRAPH ? binding : nullptr;
  *id = mat ? &mat->id : nullptr;
  *from = ob ? &ob->id : nullptr;
}

static bool poll(const bke::bNodeType *, const bNodeTree *tree, const char **)
{
  return tree->type == NTREE_NPR_GRAPH;
}

static void declare_pass(NodeDeclarationBuilder &b)
{
  const bNode *node = b.node_or_null();
  if (!node) {
    return;
  }
  const auto *tree = reinterpret_cast<const bNodeTree *>(node->id);
  b.add_output<decl::Image>("Image"_ustr);
  if (tree) {
    node_group_declare(b);
    auto &execution = b.add_panel("Execution"_ustr, -2).default_closed(true);
    execution.add_layout([](ui::Layout &layout, bContext *, PointerRNA *ptr) {
      layout.prop(ptr, "region", UI_ITEM_NONE, std::nullopt, ICON_NONE);
      layout.prop(ptr, "reference", UI_ITEM_NONE, std::nullopt, ICON_NONE);
      layout.prop(ptr, "resolution", UI_ITEM_NONE, std::nullopt, ICON_NONE);
      layout.prop(ptr, "scale", UI_ITEM_NONE, std::nullopt, ICON_NONE);
    });
  }
}

static int gpu_pass_input(GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *,
                          GPUNodeStack *out)
{
  for (const int i : node->output_sockets().index_range()) {
    const float index = float(i);
    const int type = node->output_socket(i).type;
    const char *function = type == SOCK_IMAGE ? "node_filter_graph_input" :
                           type == SOCK_VECTOR ? "npr_parameter_vector" :
                           type == SOCK_RGBA ? "npr_parameter_color" : "npr_parameter_value";
    GPU_link(mat, function, GPU_constant(&index), &out[i].link);
  }
  return true;
}

static void draw_pass(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  template_id(&layout, C, ptr, "node_tree", "node.npr_pass_new", nullptr, nullptr);
}

}  // namespace nodes::npr_graph

void register_node_tree_type_npr_graph()
{
  auto *type = MEM_new<bke::bNodeTreeType>(__func__);
  type->type = NTREE_NPR_GRAPH;
  type->idname = "NPRGraphNodeTree"_ustr;
  type->group_idname = "NPRGraphNodeGroup"_ustr;
  type->ui_name = N_("NPR Graph");
  type->ui_icon = ICON_MATERIAL;
  type->ui_description = N_("Process local images with material NPR passes");
  type->get_from_context = nodes::npr_graph::context_tree;
  type->update = [](bNodeTree *tree) { ntree_update_reroute_nodes(tree); };
  type->validate_link = [](eNodeSocketDatatype src, eNodeSocketDatatype dst) {
    return src == dst;
  };
  type->valid_socket_type = [](bke::bNodeTreeType *, bke::bNodeSocketType *socket) {
    return ELEM(socket->type, SOCK_IMAGE, SOCK_FLOAT, SOCK_INT, SOCK_BOOLEAN, SOCK_VECTOR, SOCK_RGBA);
  };
  type->rna_ext.srna = RNA_NPRGraphNodeTree;
  bke::node_tree_type_add(*type);
}

void register_node_types_npr_graph()
{
  using namespace nodes;
  static bke::bNodeType input, output, pass, group, pass_input, extend, region;
  bke::node_type_base(input, "NPRGraphNodeInput"_ustr, NPR_GRAPH_INPUT);
  input.enum_name_legacy = "NPR_GRAPH_INPUT";
  input.ui_name = "NPR Graph Input";
  input.ui_description = "Visible surface before NPR shading";
  input.nclass = NODE_CLASS_INPUT;
  input.declare = [](NodeDeclarationBuilder &b) { b.add_output<decl::Image>("Image"_ustr); };
  bke::node_type_base(output, "NPRGraphNodeOutput"_ustr, NPR_GRAPH_OUTPUT);
  output.enum_name_legacy = "NPR_GRAPH_OUTPUT";
  output.ui_name = "NPR Graph Output";
  output.ui_description = "Final material image";
  output.nclass = NODE_CLASS_OUTPUT;
  output.declare = [](NodeDeclarationBuilder &b) { b.add_input<decl::Image>("Image"_ustr).hide_value(); };
  bke::node_type_base(pass, "NPRGraphNodePass"_ustr, NPR_GRAPH_PASS);
  pass.enum_name_legacy = "NPR_GRAPH_PASS";
  pass.ui_name = "NPR Pass";
  pass.ui_description = "Evaluate a shared NPR tree with this pass's inputs";
  pass.nclass = NODE_CLASS_SHADER;
  pass.initfunc = [](bNodeTree *, bNode *node) { node->custom3 = 1.0f; node->width = 230.0f; };
  pass.declare = npr_graph::declare_pass;
  pass.draw_buttons = npr_graph::draw_pass;
  bke::node_type_base(extend, "NPRGraphNodeImageExtend"_ustr, NPR_GRAPH_IMAGE_EXTEND);
  extend.enum_name_legacy = "NPR_GRAPH_IMAGE_EXTEND";
  extend.ui_name = "Image Extend";
  extend.ui_description = "Extend the computation region with transparent pixels";
  extend.nclass = NODE_CLASS_DISTORT;
  extend.declare = [](NodeDeclarationBuilder &b) {
    b.add_input<decl::Image>("Image"_ustr).hide_value();
    b.add_input<decl::Int>("Radius"_ustr).min(0).max(128).default_value(16).subtype(PROP_PIXEL);
    b.add_output<decl::Image>("Image"_ustr);
  };
  for (bke::bNodeType *type : {&input, &output, &pass, &extend}) {
    type->poll = npr_graph::poll;
    type->insert_link = node_insert_link_default;
    type->gather_link_search_ops = search_link_ops_for_basic_node;
    bke::node_register_type(*type);
  }
  bke::node_type_base_custom(group, "NPRGraphNodeGroup", "Group", "GROUP", NODE_CLASS_GROUP);
  group.type_legacy = NODE_GROUP;
  group.poll = npr_graph::poll;
  group.poll_instance = node_group_poll_instance;
  group.insert_link = node_insert_link_default;
  group.ui_description_fn = node_group_ui_description;
  group.rna_ext.srna = RNA_struct_find("NPRGraphNodeGroup");
  RNA_struct_blender_type_set(group.rna_ext.srna, &group);
  group.labelfunc = node_group_label;
  group.declare = node_group_declare;
  bke::node_register_type(group);

  sh_node_type_base(&pass_input, "ShaderNodeNPR_PassInput"_ustr, SH_NODE_NPR_PASS_INPUT);
  pass_input.enum_name_legacy = "NPR_PASS_INPUT";
  pass_input.ui_name = "Pass Input";
  pass_input.ui_description = "Images and parameters supplied by the calling NPR pass";
  pass_input.nclass = NODE_CLASS_INPUT;
  pass_input.add_ui_poll = npr_shader_nodes_poll;
  pass_input.declare = declare_tree_inputs;
  pass_input.gpu_fn = npr_graph::gpu_pass_input;
  bke::node_register_type(pass_input);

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
