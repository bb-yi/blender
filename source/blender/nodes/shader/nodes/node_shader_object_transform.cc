#include "node_shader_util.hh"

#include "BLI_math_bits.hh"

#include "DNA_object_types.h"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender {

namespace nodes::node_shader_object_transform_cc {

static void node_declare(NodeDeclarationBuilder &builder)
{
  builder.add_output<decl::Vector>("Location"_ustr).description("World-space origin");
  builder.add_output<decl::Rotation>("Rotation"_ustr).description("World-space rotation");
  builder.add_output<decl::Vector>("Scale"_ustr).description("World-space scale");
  builder.add_output<decl::Matrix>("Object to World"_ustr)
      .description("Transform from local to world space, including shear");
  builder.add_output<decl::Matrix>("World to Object"_ustr)
      .description("Transform from world to local space");
  builder.add_output<decl::Matrix>("Model View"_ustr)
      .description("Transform from local to camera space (View × Model)");
  builder.add_output<decl::Matrix>("Model View Projection"_ustr)
      .description("Transform from local to homogeneous clip space (Projection × View × Model)");
}

static void node_layout(ui::Layout &layout, bContext *, PointerRNA *ptr)
{
  layout.prop(ptr, "object", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);
}

static int node_gpu(
    GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *, GPUNodeStack *out)
{
  auto &forward = GPU_node_get_output(*node, out, "Object to World");
  auto &inverse = GPU_node_get_output(*node, out, "World to Object");
  if (Object *object = reinterpret_cast<Object *>(node->id)) {
    const float uid = uint_as_float(
        GPU_material_referenced_object_ensure(mat, object, GPU_REFERENCED_OBJECT_DATA_TRANSFORM));
    if (!GPU_link(mat, "node_referenced_object_matrix", GPU_constant(&uid), &forward.link)) {
      return false;
    }
    if (inverse.hasoutput &&
        !GPU_link(mat, "node_function_invert_matrix", forward.link, &inverse.link, nullptr))
    {
      return false;
    }
  }
  else if (!GPU_link(mat,
                     "node_object_matrices",
                     GPU_kernel_globals(),
                     GPU_shading_data(),
                     &forward.link,
                     &inverse.link))
  {
    return false;
  }

  auto &model_view = GPU_node_get_output(*node, out, "Model View");
  auto &model_view_projection = GPU_node_get_output(*node, out, "Model View Projection");
  if (model_view.hasoutput || model_view_projection.hasoutput) {
    GPU_material_flag_set(mat, GPU_MATFLAG_VIEW_DEPENDENT);
    if (!GPU_link(mat,
                  "node_model_view_matrices",
                  forward.link,
                  GPU_kernel_globals(),
                  GPU_shading_data(),
                  &model_view.link,
                  &model_view_projection.link))
    {
      return false;
    }
  }
  if (out[0].hasoutput || out[1].hasoutput || out[2].hasoutput) {
    return GPU_link(mat,
                    "node_object_transform_components",
                    forward.link,
                    &out[0].link,
                    &out[1].link,
                    &out[2].link);
  }
  return true;
}

}  // namespace nodes::node_shader_object_transform_cc

void register_node_type_sh_object_transform()
{
  namespace file_ns = nodes::node_shader_object_transform_cc;
  static bke::bNodeType ntype;
  sh_node_type_base(&ntype, "ShaderNodeObjectTransform"_ustr);
  ntype.ui_name = "Object Transform";
  ntype.ui_description =
      "Read the world transform of a selected object or, when empty, the shaded instance";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.default_width = bke::NodeWidth::_200;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = file_ns::node_layout;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_gpu;
  ntype.gpu_uses_referenced_object_data = true;
  bke::node_register_type(ntype);
}

}  // namespace blender
