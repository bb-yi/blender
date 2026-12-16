/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

namespace blender {
namespace nodes::node_shader_decal_info_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_output<decl::Vector>("UV"_ustr);
  b.add_output<decl::Vector>("Generated"_ustr);
  b.add_output<decl::Vector>("Position"_ustr);
  b.add_output<decl::Vector>("Surface Normal"_ustr);
  b.add_output<decl::Vector>("Tangent"_ustr);
  b.add_output<decl::Vector>("Bitangent"_ustr);
  b.add_output<decl::Vector>("Direction"_ustr);
  b.add_output<decl::Float>("Facing"_ustr);
  b.add_output<decl::Float>("Edge Distance"_ustr);
  b.add_output<decl::Float>("Depth"_ustr);
  b.add_output<decl::Float>("Screen Size"_ustr);
  b.add_output<decl::Float>("Random"_ustr);
}

static int gpu_fn(GPUMaterial *mat,
                  bNode *node,
                  bNodeExecData * /*execdata*/,
                  GPUNodeStack *in,
                  GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_OBJECT_INFO);
  if (!GPU_stack_link(mat, node, "node_decal_info", in, out, GPU_kernel_globals(), GPU_shading_data())) {
    return false;
  }
  /* Bump evaluates its height graph at neighboring texture coordinates. */
  for (int i = 0; i < 3; i++) {
    node_shader_gpu_bump_tex_coord(mat, node, &out[i].link);
  }
  return true;
}

}  // namespace nodes::node_shader_decal_info_cc

void register_node_type_sh_decal_info()
{
  namespace file_ns = nodes::node_shader_decal_info_cc;
  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeDecalInfo"_ustr, SH_NODE_DECAL_INFO);
  ntype.ui_name = "Decal Info";
  ntype.ui_description = "Projection coordinates, surface orientation and distances for EEVEE decals";
  ntype.enum_name_legacy = "DECAL_INFO";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.gpu_fn = file_ns::gpu_fn;
  bke::node_register_type(ntype);
}

}  // namespace blender
