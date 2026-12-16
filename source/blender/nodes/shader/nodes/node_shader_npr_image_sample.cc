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
    case 3:
      shader_name = "npr_image_sample_fetch";
      break;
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

  static bke::bNodeType sdf;
  sh_node_type_base(&sdf, "ShaderNodeFilterSDFSample"_ustr);
  sdf.ui_name = "SDF Sample";
  sdf.ui_description = "Read signed distance and contour directions on the source pixel grid";
  sdf.nclass = NODE_CLASS_INPUT;
  sdf.add_ui_poll = filter_eevee_shader_nodes_poll;
  sdf.declare = [](nodes::NodeDeclarationBuilder &b) {
    b.add_input<nodes::decl::Image>("SDF"_ustr).hide_value();
    b.add_input<nodes::decl::Vector>("UV"_ustr).hide_value();
    b.add_output<nodes::decl::Float>("Distance"_ustr);
    b.add_output<nodes::decl::Vector>("Normal"_ustr);
    b.add_output<nodes::decl::Vector>("Tangent"_ustr);
    b.add_output<nodes::decl::Bool>("Inside"_ustr);
  };
  sdf.gpu_fn = [](GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *in,
                  GPUNodeStack *out) -> int {
    const float has_uv = in[1].link ? 1.0f : 0.0f;
    return GPU_stack_link(mat, node, "filter_sdf_sample", in, out, GPU_kernel_globals(),
                          GPU_shading_data(), GPU_constant(&has_uv));
  };
  bke::node_register_type(sdf);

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

}  // namespace blender
