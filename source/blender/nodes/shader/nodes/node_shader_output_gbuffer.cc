/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_context.hh"
#include "BKE_node_runtime.hh"

#include "BLT_translation.hh"

#include "DNA_material_types.h"

#include "RNA_access.hh"

#include "UI_interface_c.hh"
#include "UI_interface_layout.hh"

#include "node_shader_util.hh"

namespace blender {
namespace nodes::node_shader_output_gbuffer_cc {

static bool add_ui_poll(const bContext *context)
{
  return eevee_shader_nodes_poll(context) &&
         (object_shader_nodes_poll(context) || world_shader_nodes_poll(context));
}

static bool node_poll(const bke::bNodeType *type,
                      const bNodeTree *tree,
                      const char **r_disabled_hint)
{
  if (!sh_node_poll_default(type, tree, r_disabled_hint)) {
    return false;
  }
  if (const ID *owner = tree->owner_id) {
    if (owner->id_type() == ID_WO ||
        (owner->id_type() == ID_MA &&
         id_cast<const Material *>(owner)->eevee_domain == MA_EEVEE_DOMAIN_SURFACE))
    {
      return true;
    }
  }
  *r_disabled_hint = RPT_("G-buffer Output requires a material or World node tree");
  return false;
}

static void node_declare(NodeDeclarationBuilder &b)
{
  b.use_custom_socket_order();
  b.add_input<decl::Color>("Final Color"_ustr, "Color"_ustr)
      .hide_value()
      .description("Scene-linear RGB that overrides this surface's shading. "
                   "Use Coverage to control which pixels are written");
  b.add_input<decl::Float>("Depth"_ustr)
      .hide_value()
      .description(
          "Positive distance along the camera forward axis in Blender units. In the "
          "World, zero depth displays Final Color behind finite surfaces");
  b.add_input<decl::Vector>("Normal"_ustr)
      .hide_value()
      .description("Default shading normal as a signed Blender world-space direction");
  b.add_default_layout();
  b.add_panel("Advanced"_ustr)
      .default_closed(true)
      .add_input<decl::Float>("Coverage"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Pixels with a value below 0.5 leave space for other surfaces");

  PanelDeclarationBuilder &pbr = b.add_panel("PBR"_ustr)
                                     .default_closed(true)
                                     .description("Connect a PBR input to shade this surface "
                                                  "when Final Color is unconnected");
  pbr.add_input<decl::Color>("Base Color"_ustr)
      .default_value({0.8f, 0.8f, 0.8f, 1.0f})
      .description("Surface color used for diffuse reflection, metallic reflection, and transmission");
  pbr.add_input<decl::Float>("Roughness"_ustr)
      .default_value(0.5f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Microfacet roughness for specular reflection and transmission");
  pbr.add_input<decl::Float>("Metallic"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Blend between dielectric and metallic reflection");
  pbr.add_input<decl::Float>("Specular IOR Level"_ustr)
      .default_value(0.5f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Specular reflection intensity adjustment, with 0.5 preserving the IOR response");
  pbr.add_input<decl::Float>("IOR"_ustr)
      .default_value(1.5f)
      .min(1.0f)
      .max(1000.0f)
      .description("Index of refraction for specular reflection and transmission");
  pbr.add_input<decl::Float>("Transmission Weight"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Blend between transmission and the other base surface components");
  pbr.add_input<decl::Color>("Emission Color"_ustr)
      .default_value({0.0f, 0.0f, 0.0f, 1.0f})
      .description("Color of light emitted by the surface");
  pbr.add_input<decl::Float>("Emission Strength"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(1000000.0f)
      .description("Strength of the light emitted by the surface")
      .translation_context(BLT_I18NCONTEXT_AMOUNT);
}

static void node_draw(ui::Layout &layout, bContext *context, PointerRNA *ptr)
{
  const bNode &node = *static_cast<bNode *>(ptr->data);
  const bNodeTree &tree = node.owner_tree();
  tree.ensure_topology_cache();
  const bNodeSocket *color = node.input_by_identifier("Color"_ustr);
  const bool has_color = color != nullptr && color->is_available() &&
                         color->is_logically_linked();
  bool has_pbr = false;
  for (const bNodeSocket *input : node.input_sockets()) {
    const SocketDeclaration *declaration = input->runtime->declaration;
    if (input->is_available() && input->is_logically_linked() && declaration &&
        declaration->parent && declaration->parent->name == "PBR"_ustr)
    {
      has_pbr = true;
    }
  }
  layout.label(has_color ? "Final Color" : has_pbr ? "PBR" : "Material Surface", 0);
  if (CTX_wm_space_node(context) && world_shader_nodes_poll(context)) {
    ui::template_id(&layout, context, ptr, "surface_material", nullptr, nullptr, nullptr);
  }
}

static int node_gpu(GPUMaterial *mat,
                    bNode *node,
                    bNodeExecData * /*execdata*/,
                    GPUNodeStack *in,
                    GPUNodeStack * /*out*/)
{
  auto output = [&](UString name, const char *function, eGPUMaterialGBufferOutput channel) {
    GPUNodeStack &input = GPU_node_get_input(*node, in, name.ref());
    GPUNodeLink *link = input.link;
    if (channel == GPU_GBUFFER_COVERAGE && !link && std::get<float>(input.value) < 0.5f) {
      link = GPU_uniform(input);
    }
    if (link) {
      GPUNodeLink *result = nullptr;
      GPU_link(mat, function, link, &result);
      GPU_material_output_gbuffer(mat, channel, result);
    }
  };

  output("Color"_ustr, "node_output_gbuffer_color", GPU_GBUFFER_COLOR);
  output("Depth"_ustr, "node_output_material_depth_offset", GPU_GBUFFER_DEPTH);
  output("Normal"_ustr, "node_output_material_displacement", GPU_GBUFFER_NORMAL);
  output("Coverage"_ustr, "node_output_material_depth_offset", GPU_GBUFFER_COVERAGE);
  return true;
}

}  // namespace nodes::node_shader_output_gbuffer_cc

void register_node_type_sh_output_gbuffer()
{
  namespace file_ns = nodes::node_shader_output_gbuffer_cc;
  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeOutputGBuffer"_ustr, SH_NODE_OUTPUT_GBUFFER);
  ntype.ui_name = "G-buffer Output";
  ntype.ui_description = "Set depth, shading normal, and final color or PBR surface in Eevee";
  ntype.enum_name_legacy = "OUTPUT_GBUFFER";
  ntype.nclass = NODE_CLASS_OUTPUT;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = file_ns::node_draw;
  ntype.poll = file_ns::node_poll;
  ntype.add_ui_poll = file_ns::add_ui_poll;
  ntype.gpu_fn = file_ns::node_gpu;

  bke::node_register_type(ntype);
}

}  // namespace blender
