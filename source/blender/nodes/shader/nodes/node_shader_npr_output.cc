/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "node_shader_util.hh"
#include "node_util.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender {

namespace nodes::node_shader_npr_output_cc {

class NPRColorOrImage : public decl::Color {
 public:
  static constexpr eNodeSocketDatatype static_socket_type = SOCK_RGBA;
  using Builder = decl::ColorBuilder;

  bool can_connect(const bNodeSocket &socket) const override
  {
    if (decl::Color::can_connect(socket)) {
      return true;
    }
    return this->in_out != socket.in_out && socket.type == SOCK_IMAGE;
  }
};

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<NPRColorOrImage>("Color"_ustr).hide_value();
  b.add_input<decl::Float>("Alpha"_ustr).default_value(1.0f).min(0).max(1).subtype(PROP_FACTOR);
  if (const bNodeTree *tree = b.tree_or_null()) {
    tree->ensure_interface_cache();
    for (const bNodeTreeInterfaceSocket *socket : tree->interface_outputs()) {
      const std::string name = socket->name();
      b.add_input<NPRColorOrImage>(UString(name), UString(socket->identifier)).hide_value();
      b.add_input<decl::Float>(UString(name + " Alpha"), UString(std::string(socket->identifier) + "_alpha"))
          .default_value(1.0f).min(0).max(1).subtype(PROP_FACTOR);
    }
  }
}

static bool input_link_is_image(const bNode &node)
{
  const bNodeSocket *color_input = node.inputs.first();
  return color_input != nullptr && color_input->link != nullptr &&
         color_input->link->fromsock != nullptr && color_input->link->fromsock->type == SOCK_IMAGE;
}

static int node_shader_gpu_npr_output(GPUMaterial *mat,
                                      bNode *node,
                                      bNodeExecData * /*execdata*/,
                                      GPUNodeStack *in,
                                      GPUNodeStack * /*out*/)
{
  if (const uint32_t mask = GPU_material_npr_pass_outputs(mat)) {
    GPU_material_flag_set(mat, GPU_MATFLAG_FILTER_MATERIAL);
    for (const int i : IndexRange(node->input_sockets().size() / 2)) {
      if (i >= 32 || !(mask & (1u << i))) {
        continue;
      }
      GPUNodeStack &color = in[i * 2];
      GPUNodeStack &alpha = in[i * 2 + 1];
      GPUNodeLink *value = color.link ? color.link : GPU_constant(color);
      const bNodeLink *link = node->input_socket(i * 2).link;
      if (link && link->fromsock->type == SOCK_IMAGE) {
        GPUNodeLink *sample_alpha = nullptr;
        const float zero[3] = {};
        if (!GPU_link(mat, "npr_image_sample_view", value, GPU_constant(zero),
                      GPU_kernel_globals(), GPU_shading_data(), &value, &sample_alpha)) {
          return false;
        }
        /* Inlining may fold a connected Value into a default. The authored link still
         * replaces image opacity, while an unconnected factor modulates it. */
        const bNode &original = node->runtime->original ? *node->runtime->original : *node;
        if (!original.input_socket(i * 2 + 1).is_logically_linked()) {
          GPUNodeLink *opacity = alpha.link ? alpha.link : GPU_constant(alpha);
          if (!GPU_link(mat, "math_multiply", sample_alpha, opacity, GPU_constant(zero), &alpha.link)) {
            return false;
          }
        }
      }
      GPUNodeLink *result = nullptr;
      if (!GPU_link(mat, "node_output_filter", value, alpha.link ? alpha.link : GPU_constant(alpha), &result)) {
        return false;
      }
      GPU_material_output_filter_item(mat, i, result);
    }
    return true;
  }
  GPUNodeLink *outlink_npr = nullptr;
  if (!in[0].link) {
    return true;
  }

  const eNodeSocketDatatype input_socket_type = input_link_is_image(*node) ?
                                                   SOCK_IMAGE :
                                                   eNodeSocketDatatype(in[0].sockettype);
  switch (input_socket_type) {
    case SOCK_FLOAT:
    case SOCK_INT:
    case SOCK_BOOLEAN:
      GPU_link(mat, "npr_output_float", in[0].link, &outlink_npr);
      break;
    case SOCK_VECTOR:
      GPU_link(mat, "npr_output_vec3", in[0].link, &outlink_npr);
      break;
    case SOCK_IMAGE:
      GPU_link(mat, "npr_output_texture_handle", in[0].link,
               GPU_kernel_globals(), GPU_shading_data(), &outlink_npr);
      break;
    default:
      GPU_link(mat, "npr_output", in[0].link, &outlink_npr);
      break;
  }

  if (outlink_npr != nullptr) {
    /* The GPU tree is already inlined, including group sockets and reroutes. */
    const bNodeLink *link = node->inputs.first()->link;
    if (link && link->fromnode->type_legacy == SH_NODE_NPR_SCREEN_DISPLACE) {
      GPU_material_npr_features_add(mat, GPU_MAT_NPR_SCREEN_DISPLACE);
    }
    GPU_material_output_npr(mat, outlink_npr);
  }
  return true;
}

static void displace_declare(NodeDeclarationBuilder &b)
{
  b.add_input<NPRColorOrImage>("Image"_ustr).hide_value().description(
      "NPR image or color. Defaults to Combined Color");
  b.add_input<decl::Vector>("Displacement"_ustr).description(
      "Screen direction and distance. Positive X moves right and positive Y moves up");
  b.add_input<decl::Float>("Scale"_ustr).default_value(1.0f);
  b.add_input<decl::Float>("Mask"_ustr).default_value(1.0f).min(0.0f).max(1.0f).subtype(PROP_FACTOR);
  b.add_output<decl::Color>("Color"_ustr);
}

static void displace_init(bNodeTree * /*tree*/, bNode *node)
{
  node->custom1 = SHD_IMG_SAMPLE_OFFSET_PIXEL;
  node->custom2 = SHD_SCREEN_DISPLACE_SILHOUETTE | SHD_SCREEN_DISPLACE_OCCLUSION;
  node->custom3 = 16.0f;
}

static void displace_buttons(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "space", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  layout.prop(ptr, "max_distance", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  layout.prop(ptr, "affect_silhouette", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  layout.prop(ptr, "depth_occlusion", UI_ITEM_NONE, std::nullopt, ICON_NONE);
}

static int displace_gpu(GPUMaterial *mat,
                        bNode *node,
                        bNodeExecData * /*execdata*/,
                        GPUNodeStack *in,
                        GPUNodeStack *out)
{
  if (!in[0].link) {
    GPU_link(mat, "npr_displace_combined", &in[0].link);
  }
  else if (input_link_is_image(*node)) {
    GPU_link(mat, "npr_output_texture_handle", in[0].link,
             GPU_kernel_globals(), GPU_shading_data(), &in[0].link);
  }
  in[0].type = GPU_VEC4;
  const float options[3] = {float(node->custom1 == SHD_IMG_SAMPLE_OFFSET_UV),
                            float(bool(node->custom2 & SHD_SCREEN_DISPLACE_SILHOUETTE)),
                            float(bool(node->custom2 & SHD_SCREEN_DISPLACE_OCCLUSION))};
  return GPU_stack_link(mat, node, "npr_screen_displace", in, out,
                        GPU_uniform(&node->custom3), GPU_constant(options), GPU_shading_data());
}

}  // namespace nodes::node_shader_npr_output_cc

void register_node_type_sh_npr_output()
{
  namespace file_ns = nodes::node_shader_npr_output_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeNPR_Output"_ustr, SH_NODE_NPR_OUTPUT);
  ntype.enum_name_legacy = "NPR_OUTPUT";
  ntype.ui_name = "NPR Output";
  ntype.ui_description = "Output color from the NPR shader tree";
  ntype.nclass = NODE_CLASS_OUTPUT;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
    layout.prop(ptr, "image_format", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  };
  ntype.add_ui_poll = npr_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_npr_output;

  bke::node_register_type(ntype);
}

void register_node_type_sh_npr_screen_displace()
{
  namespace file_ns = nodes::node_shader_npr_output_cc;
  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeNPR_ScreenDisplace"_ustr, SH_NODE_NPR_SCREEN_DISPLACE);
  ntype.enum_name_legacy = "NPR_SCREEN_DISPLACE";
  ntype.ui_name = "Screen Displace";
  ntype.ui_description = "Displace opaque surface color and silhouette in screen space before NPR Output";
  ntype.nclass = NODE_CLASS_DISTORT;
  ntype.declare = file_ns::displace_declare;
  ntype.initfunc = file_ns::displace_init;
  ntype.draw_buttons = file_ns::displace_buttons;
  ntype.add_ui_poll = npr_shader_nodes_poll;
  ntype.gpu_fn = file_ns::displace_gpu;
  bke::node_register_type(ntype);
}

}  // namespace blender
