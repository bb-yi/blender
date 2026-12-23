/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_camera_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.use_custom_socket_order();
  b.add_output<decl::Vector>("View Vector"_ustr)
      .description("Normalized camera-space position with positive Z pointing into the scene");
  b.add_output<decl::Float>("View Z Depth"_ustr);
  b.add_output<decl::Float>("View Distance"_ustr);
  b.add_output<decl::Vector>("View Direction"_ustr)
      .description("World-space viewing ray pointing into the scene (EEVEE only)");
  b.add_output<decl::Vector>("Screen UV"_ustr)
      .dimensions(2)
      .description("Normalized window coordinates with the origin at the lower left (EEVEE only)");
  b.add_output<decl::Vector>("Camera Position"_ustr)
      .description("World-space origin of the camera (EEVEE only)");
  b.add_output<decl::Bool>("Is Orthographic"_ustr)
      .description("Whether the camera uses orthographic projection (EEVEE only)");

  PanelDeclarationBuilder &matrices = b.add_panel("Matrices"_ustr);
  matrices.add_output<decl::Matrix>("Camera Matrix"_ustr)
      .description("World to camera space, with the camera looking down negative Z (EEVEE only)");
  matrices.add_output<decl::Matrix>("Projection Matrix"_ustr)
      .description("Camera to homogeneous clip space for perspective and orthographic cameras "
                   "(EEVEE only)");
  matrices.add_output<decl::Matrix>("View Projection"_ustr)
      .description("World to homogeneous clip space (EEVEE only)");
  matrices.add_output<decl::Matrix>("Inverse Camera Matrix"_ustr)
      .description("Camera to world space (EEVEE only)");
  matrices.add_output<decl::Matrix>("Inverse Projection Matrix"_ustr)
      .description("Homogeneous clip to camera space (EEVEE only)");
  matrices.add_output<decl::Matrix>("Inverse View Projection"_ustr)
      .description("Homogeneous clip to world space (EEVEE only)");
}

static int gpu_shader_camera(GPUMaterial *mat,
                             bNode *node,
                             bNodeExecData * /*execdata*/,
                             GPUNodeStack *in,
                             GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_VIEW_DEPENDENT);
  return GPU_stack_link(mat, node, "camera", in, out, GPU_kernel_globals(), GPU_shading_data());
}

NODE_SHADER_MATERIALX_BEGIN
#ifdef WITH_MATERIALX
{
  /* NOTE: This node doesn't have an implementation in MaterialX. */
  return get_output_default(socket_out_->identifier, NodeItem::Type::Any);
}
#endif
NODE_SHADER_MATERIALX_END

}  // namespace nodes::node_shader_camera_cc

void register_node_type_sh_camera()
{
  namespace file_ns = nodes::node_shader_camera_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeCameraData"_ustr, SH_NODE_CAMERA);
  ntype.ui_name = "Camera Data";
  ntype.ui_description =
      "Retrieve information about the camera and how it relates to the current shading point's "
      "position";
  ntype.enum_name_legacy = "CAMERA";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.default_width = bke::NodeWidth::_220;
  ntype.declare = file_ns::node_declare;
  ntype.gpu_fn = file_ns::gpu_shader_camera;
  ntype.materialx_fn = file_ns::node_shader_materialx;

  bke::node_register_type(ntype);
}

}  // namespace blender
