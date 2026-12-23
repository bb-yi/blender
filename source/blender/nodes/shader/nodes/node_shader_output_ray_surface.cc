/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_output_ray_surface_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Shader>("Surface"_ustr)
      .description("Optional EEVEE path tracing material for reflections, refraction, indirect "
                   "light and traced shadows. Overrides Material Output Surface when connected");
}

static int node_shader_gpu_output_ray_surface(GPUMaterial *mat,
                                              bNode * /*node*/,
                                              bNodeExecData * /*execdata*/,
                                              GPUNodeStack *in,
                                              GPUNodeStack * /*out*/)
{
  if (in[0].link) {
    GPUNodeLink *outlink_surface = nullptr;
    GPU_link(mat, "node_output_material_surface", in[0].link, &outlink_surface);
    GPU_material_output_surface(mat, outlink_surface);
  }
  return true;
}

}  // namespace nodes::node_shader_output_ray_surface_cc

void register_node_type_sh_output_ray_surface()
{
  namespace file_ns = nodes::node_shader_output_ray_surface_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeOutputRaySurface"_ustr, SH_NODE_OUTPUT_RAY_SURFACE);
  ntype.ui_name = "Ray Surface Output";
  ntype.ui_description =
      "Output an EEVEE path tracing surface material for reflections, refraction, indirect light "
      "and traced shadows";
  ntype.enum_name_legacy = "OUTPUT_RAY_SURFACE";
  ntype.nclass = NODE_CLASS_OUTPUT;
  ntype.declare = file_ns::node_declare;
  ntype.add_ui_poll = object_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_output_ray_surface;

  bke::node_register_type(ntype);
}

}  // namespace blender
