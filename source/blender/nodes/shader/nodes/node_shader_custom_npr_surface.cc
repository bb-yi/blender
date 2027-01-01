/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_custom_npr_surface_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNode *node = b.node_or_null();
  const bNodeTree *ntree = b.tree_or_null();
  const bool is_gpu_internal = ntree && (ntree->flag & NTREE_IS_GPU_SHADER_INTERNAL);
  const bool is_translucent = node && node->custom1 == 2;

  b.add_input<decl::Color>("Direct Shading"_ustr)
      .default_value({0.0f, 0.0f, 0.0f, 1.0f})
      .description(
          "Manually computed stylized direct lighting result; replaces physical analytic direct "
          "lighting");
  b.add_input<decl::Color>("Diffuse Color"_ustr)
      .default_value({0.8f, 0.8f, 0.8f, 1.0f})
      .description(
          "True 1.0 surface diffuse albedo for receiving and bouncing indirect GI, emissive "
          "meshes, and HDRI");
  b.add_input<decl::Float>("Indirect Diffuse"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(100.0f);
  b.add_input<decl::Color>("Specular Color"_ustr).default_value({0.04f, 0.04f, 0.04f, 1.0f});
  b.add_input<decl::Float>("Roughness"_ustr)
      .default_value(0.25f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR);
  b.add_input<decl::Float>("Indirect Reflection"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(100.0f);
  b.add_input<decl::Float>("Transmission"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR);
  b.add_input<decl::Color>("Transmission Color"_ustr).default_value({1.0f, 1.0f, 1.0f, 1.0f});
  b.add_input<decl::Float>("Transmission Roughness"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .available(!is_translucent);
  b.add_input<decl::Float>("IOR"_ustr)
      .default_value(1.45f)
      .min(1.0f)
      .max(1000.0f)
      .available(!is_translucent);
  b.add_input<decl::Vector>("Normal"_ustr).hide_value();
  b.add_input<decl::Float>("Alpha"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR);
  b.add_input<decl::Float>("Weight"_ustr).default_value(1.0f).available(is_gpu_internal);
  b.add_output<decl::Shader>("Shader"_ustr);
}

static void node_layout(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "transmission_mode", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
}

static int node_gpu(GPUMaterial *mat,
                    bNode *node,
                    bNodeExecData * /*execdata*/,
                    GPUNodeStack *in,
                    GPUNodeStack *out)
{
  if (!in[10].link) {
    GPU_link(mat, "world_normals_get", GPU_shading_data(), &in[10].link);
  }

  GPU_material_principled_npr_v2_set(mat);

  eGPUMaterialFlag flags = GPU_MATFLAG_DIFFUSE;
  if (in[5].socket_not_zero()) {
    flags |= GPU_MATFLAG_GLOSSY | GPU_MATFLAG_REFLECTION_MAYBE_COLORED;
  }
  if (in[6].socket_not_zero()) {
    if (node->custom1 == 2) {
      flags |= GPU_MATFLAG_TRANSLUCENT;
    }
    else {
      flags |= GPU_MATFLAG_REFRACT | GPU_MATFLAG_REFRACTION_MAYBE_COLORED;
    }
  }
  if (in[11].link || in[11].socket_not_one()) {
    flags |= GPU_MATFLAG_TRANSPARENT;
  }
  GPU_material_flag_set(mat, flags);

  float mode = float(node->custom1);
  return GPU_stack_link(mat,
                        node,
                        "node_custom_npr_surface",
                        in,
                        out,
                        GPU_constant(&mode),
                        GPU_kernel_globals(),
                        GPU_shading_data());
}

static const bNodeSocket *node_internally_linked_input(const bNodeTree & /*tree*/,
                                                       const bNode &node,
                                                       const bNodeSocket & /*output*/)
{
  /* The shader tree implicitly converts the bypassed color to emission. */
  return node.input_by_identifier("Direct Shading"_ustr);
}

}  // namespace nodes::node_shader_custom_npr_surface_cc

void register_node_type_sh_custom_npr_surface()
{
  namespace file_ns = nodes::node_shader_custom_npr_surface_cc;

  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeCustomNPRSurface"_ustr, SH_NODE_CUSTOM_NPR_SURFACE);
  ntype.ui_name = "Custom NPR Surface";
  ntype.ui_description =
      "Combine manual stylized direct shading with physical indirect GI, reflections, and "
      "refraction";
  ntype.enum_name_legacy = "CUSTOM_NPR_SURFACE";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = file_ns::node_declare;
  ntype.internally_linked_input = file_ns::node_internally_linked_input;
  ntype.draw_buttons = file_ns::node_layout;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gather_link_search_ops = search_link_ops_for_shader_bsdf_node;
  ntype.gpu_fn = file_ns::node_gpu;
  ntype.default_width = bke::NodeWidth::_220;
  bke::node_register_type(ntype);
}

}  // namespace blender
