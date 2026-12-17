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
  b.add_input<decl::Float>("Alpha"_ustr).default_value(1.0f).min(0).max(1).subtype(PROP_FACTOR)
      .description("Output opacity. For an image input, an unlinked factor scales its opacity");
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
  const bool local = GPU_material_npr_capture_stage(mat) != 0;
  GPUNodeLink *outlink_npr = nullptr;
  if (!in[0].link) {
    in[0].link = GPU_constant(in[0]);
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
    /* World NPR has its own background transmittance convention. */
    if (!GPU_material_get_material(mat)) {
      GPU_material_output_npr(mat, outlink_npr);
      return true;
    }
    /* Capture preserves the entire RGBA value. At the final surface a color wire
     * supplies RGB and the explicit alpha socket supplies opacity. Direct image
     * connections retain their own opacity unless explicitly overridden. */
    const bNode *original = node->runtime->original;
    const float replace_alpha = float(original && original->type_legacy == SH_NODE_NPR_OUTPUT &&
                                      (input_socket_type != SOCK_IMAGE ||
                                       original->input_socket(1).is_logically_linked()));
    const bNodeLink *link = node->inputs.first()->link;
    const float premultiply = local ? 0.0f : 1.0f;
    const float premultiplied = float(input_socket_type == SOCK_IMAGE && link &&
                                      link->fromnode->type_legacy == SH_NODE_NPR_REFRACTION);
    GPUNodeLink *alpha = in[1].link ? in[1].link : GPU_constant(in[1]);
    if (!GPU_link(mat, "npr_rgba", outlink_npr, alpha, GPU_constant(&replace_alpha),
                  GPU_constant(&premultiply), GPU_constant(&premultiplied), &outlink_npr)) {
      return false;
    }
    if (local) {
      GPU_material_flag_set(mat, GPU_MATFLAG_FILTER_MATERIAL);
      GPU_material_output_filter_item(mat, 0, outlink_npr);
      return true;
    }
    /* The GPU tree is already inlined, including group sockets and reroutes. */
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
  ntype.get_extra_info = node_shader_experimental_info;
  ntype.add_ui_poll = npr_shader_nodes_poll;
  ntype.gpu_fn = file_ns::displace_gpu;
  bke::node_register_type(ntype);
}

}  // namespace blender
