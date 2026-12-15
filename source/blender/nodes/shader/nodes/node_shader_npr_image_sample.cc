/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender {

namespace nodes::node_shader_npr_image_sample_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Image>("Image"_ustr).hide_value();
  b.add_input<decl::Vector>("Offset"_ustr, "Vector"_ustr).hide_value();
  b.add_output<decl::Color>("Color"_ustr);
  b.add_output<decl::Float>("Alpha"_ustr);
}

static void node_shader_buts(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr,
              "offset_type",
              ui::ITEM_R_SPLIT_EMPTY_NAME | ui::ITEM_R_EXPAND,
              std::nullopt,
              ICON_NONE);
}

static int node_shader_gpu_npr_image_sample(GPUMaterial *mat,
                                            bNode *node,
                                            bNodeExecData * /*execdata*/,
                                            GPUNodeStack *in,
                                            GPUNodeStack *out)
{
  const char *shader_name;
  switch (node->custom1) {
    case SHD_IMG_SAMPLE_OFFSET_PIXEL:
      shader_name = "npr_image_sample_texel";
      break;
    case SHD_IMG_SAMPLE_OFFSET_UV:
      shader_name = "npr_image_sample_uv";
      break;
    default:
      shader_name = "npr_image_sample_view";
      break;
  }
  return GPU_stack_link(mat, node, shader_name, in, out, GPU_kernel_globals(), GPU_shading_data());
}

}  // namespace nodes::node_shader_npr_image_sample_cc

void register_node_type_sh_npr_image_sample()
{
  namespace file_ns = nodes::node_shader_npr_image_sample_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeNPR_ImageSample"_ustr, SH_NODE_NPR_IMAGE_SAMPLE);
  ntype.enum_name_legacy = "NPR_IMAGE_SAMPLE";
  ntype.ui_name = "Image Sample";
  ntype.ui_description = "Sample an NPR or Filter image handle with an optional offset";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = file_ns::node_shader_buts;
  ntype.add_ui_poll = filter_or_npr_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_npr_image_sample;

  bke::node_register_type(ntype);
}

void register_node_type_sh_npr_image_passes()
{
  static bke::bNodeType extend, blur;
  sh_node_type_base(&extend, "ShaderNodeNPR_ImageExtend"_ustr, SH_NODE_NPR_IMAGE_EXTEND);
  extend.enum_name_legacy = "NPR_IMAGE_EXTEND";
  extend.ui_name = "Image Extend";
  extend.ui_description = "Extend visible NPR pixels into a transparent band around the object";
  extend.declare = [](nodes::NodeDeclarationBuilder &b) {
    b.add_input<nodes::decl::Image>("Image"_ustr).hide_value().description(
        "Previous local pass, or the object's NPR color when unconnected");
    b.add_input<nodes::decl::Float>("Opacity"_ustr).default_value(1.0f).min(0).max(1).subtype(PROP_FACTOR);
    b.add_output<nodes::decl::Image>("Image"_ustr);
  };
  sh_node_type_base(&blur, "ShaderNodeNPR_ImageBlur"_ustr, SH_NODE_NPR_IMAGE_BLUR);
  blur.enum_name_legacy = "NPR_IMAGE_BLUR";
  blur.ui_name = "Image Blur";
  blur.ui_description = "Filter the local NPR image along one screen axis";
  blur.declare = [](nodes::NodeDeclarationBuilder &b) {
    b.add_input<nodes::decl::Image>("Image"_ustr).hide_value().description(
        "Previous local pass, or the object's NPR color when unconnected");
    b.add_output<nodes::decl::Image>("Image"_ustr);
  };
  for (bke::bNodeType *type : {&extend, &blur}) {
    type->nclass = NODE_CLASS_DISTORT;
    type->add_ui_poll = npr_shader_nodes_poll;
    type->initfunc = [](bNodeTree *, bNode *node) {
      node->custom1 = node->type_legacy == SH_NODE_NPR_IMAGE_EXTEND ? 8 : 1;
    };
    type->draw_buttons = [](ui::Layout &layout, bContext *, PointerRNA *ptr) {
      if (static_cast<bNode *>(ptr->data)->type_legacy == SH_NODE_NPR_IMAGE_BLUR) {
        layout.prop(ptr, "axis", ui::ITEM_R_EXPAND, std::nullopt, ICON_NONE);
      }
      layout.prop(ptr, "radius", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
    };
    bke::node_register_type(*type);
  }
}

}  // namespace blender
