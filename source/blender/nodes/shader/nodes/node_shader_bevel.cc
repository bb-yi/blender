/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

#include "NOD_rna_define.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender {

namespace nodes::node_shader_bevel_cc {

enum BevelFlag : short {
  HardBevel = 1 << 0,
  IncludeOtherObjects = 1 << 1,
};

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Float>("Radius"_ustr).default_value(0.05f).min(0.0f).max(1000.0f);
  b.add_input<decl::Vector>("Normal"_ustr).hide_value();
  b.add_output<decl::Vector>("Normal"_ustr);
}

static void node_shader_buts_bevel(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  layout.prop(ptr, "samples", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
  const Scene *scene = C ? CTX_data_scene(C) : nullptr;
  if (scene && StringRef(scene->r.engine) == RE_engine_id_BLENDER_EEVEE) {
    layout.prop(ptr, "hard_bevel", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
    layout.prop(ptr, "include_other_objects", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
  }
}

static void node_rna(StructRNA *srna)
{
  RNA_def_node_boolean(srna,
                       "hard_bevel",
                       "Hard Bevel",
                       "Round only sharp edges using the closest neighboring face in EEVEE",
                       NOD_inline_boolean_accessors(custom2, HardBevel),
                       false);
  RNA_def_node_boolean(srna,
                       "include_other_objects",
                       "Other Objects",
                       "Include visible surfaces of nearby objects in the EEVEE bevel",
                       NOD_inline_boolean_accessors(custom2, IncludeOtherObjects),
                       false);
}

static void node_shader_init_bevel(bNodeTree * /*ntree*/, bNode *node)
{
  node->custom1 = 4; /* samples */
}

static void node_init_api(const bContext *C, PointerRNA *ptr)
{
  const Scene *scene = CTX_data_scene(C);
  if (scene && StringRef(scene->r.engine) == RE_engine_id_BLENDER_EEVEE) {
    ptr->data_as<bNode>()->custom1 = 16;
  }
}

static int gpu_shader_bevel(GPUMaterial *mat,
                            bNode *node,
                            bNodeExecData * /*execdata*/,
                            GPUNodeStack *in,
                            GPUNodeStack *out)
{
  if (!in[1].link) {
    GPU_link(mat, "world_normals_get", GPU_shading_data(), &in[1].link);
  }

  GPU_material_flag_set(mat, GPU_MATFLAG_RAYCAST);
  GPU_material_hiz_data_set(mat);

  const int samples = node->custom1;
  const int hard = (node->custom2 & HardBevel) != 0;
  const int include_others = (node->custom2 & IncludeOtherObjects) != 0;
  return GPU_stack_link(mat,
                        node,
                        "node_bevel",
                        in,
                        out,
                        GPU_constant(&samples),
                        GPU_constant(&hard),
                        GPU_constant(&include_others),
                        GPU_kernel_globals(),
                        GPU_shading_data());
}

NODE_SHADER_MATERIALX_BEGIN
#ifdef WITH_MATERIALX
{
  /* NOTE: This node isn't supported by MaterialX. */
  return get_input_link("Normal", NodeItem::Type::Vector3);
}
#endif
NODE_SHADER_MATERIALX_END

}  // namespace nodes::node_shader_bevel_cc

/* node type definition */
void register_node_type_sh_bevel()
{
  namespace file_ns = nodes::node_shader_bevel_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeBevel"_ustr, SH_NODE_BEVEL);
  ntype.ui_name = "Bevel";
  ntype.ui_description =
      "Generates normals with round corners.\nCycles traces true bevel rays; Eevee uses a "
      "screen-space approximation based on visible surfaces";
  ntype.enum_name_legacy = "BEVEL";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = file_ns::node_shader_buts_bevel;
  ntype.initfunc = file_ns::node_shader_init_bevel;
  ntype.initfunc_api = file_ns::node_init_api;
  ntype.gpu_fn = file_ns::gpu_shader_bevel;
  ntype.materialx_fn = file_ns::node_shader_materialx;

  bke::node_register_type(ntype);
  file_ns::node_rna(ntype.rna_ext.srna);
}

}  // namespace blender
