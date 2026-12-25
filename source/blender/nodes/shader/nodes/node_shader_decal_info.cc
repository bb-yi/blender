/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "node_shader_util.hh"

#include "DNA_customdata_types.h"

namespace blender {
namespace nodes::node_shader_decal_info_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_output<decl::Vector>("UV"_ustr).description("Projected XY coordinates or source mesh UVs");
  b.add_output<decl::Vector>("Generated"_ustr).description("Normalized position in the projection box");
  b.add_output<decl::Vector>("Position"_ustr).description("World position of the receiving surface");
  b.add_output<decl::Vector>("Surface Normal"_ustr).description("Receiver normal before bump mapping");
  b.add_output<decl::Vector>("Tangent"_ustr).description("Projected U direction on the surface");
  b.add_output<decl::Vector>("Bitangent"_ustr).description("Projected V direction on the surface");
  b.add_output<decl::Vector>("Direction"_ustr)
      .short_label("Projection Direction"_ustr)
      .description("World direction of the local negative Z axis");
  b.add_output<decl::Float>("Facing"_ustr).description("Cosine of the projection incidence angle");
  b.add_output<decl::Float>("Edge Distance"_ustr)
      .short_label("UV Edge Distance"_ustr)
      .description("Normalized distance from the UV border (0) to the center (1)");
  b.add_output<decl::Float>("Depth"_ustr)
      .short_label("Projection Depth"_ustr)
      .description("Depth from the near (0) to the far (1) face of the projection box");
  b.add_output<decl::Float>("Screen Size"_ustr).description("Relative extent of the box on screen");
  b.add_output<decl::Float>("Random"_ustr).description("Random value per projector instance");
  b.add_output<decl::Float>("Surface Edge Distance"_ustr)
      .subtype(PROP_DISTANCE)
      .description("Distance in world units to the nearest box edge along the receiver tangent plane");
  b.add_output<decl::Color>("Scene Color"_ustr)
      .description("Underlying shaded color before this final-color decal is composited");
}

static int gpu_fn(GPUMaterial *mat,
                  bNode *node,
                  bNodeExecData * /*execdata*/,
                  GPUNodeStack *in,
                  GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_OBJECT_INFO);
  const float4 zero(0.0f);
  GPUNodeLink *uv = (out[0].hasoutput || out[8].hasoutput) ?
                        GPU_attribute(mat, CD_AUTO_FROM_NAME, "") :
                        GPU_constant(zero);
  GPUNodeLink *orco = out[1].hasoutput ? GPU_attribute(mat, CD_ORCO, "") : GPU_constant(zero);
  GPUNodeLink *tangent = (out[4].hasoutput || out[5].hasoutput) ?
                             GPU_attribute(mat, CD_TANGENT, "") :
                             GPU_constant(zero);
  if (!GPU_stack_link(mat, node, "node_decal_info", in, out, GPU_kernel_globals(),
                      GPU_shading_data(), uv, orco, tangent)) {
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
