/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include <sstream>

#include "node_exec.hh"
#include "node_shader_util.hh"
#include "node_util.hh"

#include "BKE_context.hh"
#include "BKE_node_runtime.hh"

#include "BLO_read_write.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_image_types.h"
#include "DNA_node_types.h"
#include "DNA_space_types.h"

#include "BLI_listbase.hh"
#include "BLI_memory_utils.hh"
#include "BLI_set.hh"
#include "BLI_string.hh"
#include "CLG_log.h"

#include "intern/gpu_node_graph.hh"

#include "NOD_sync_sockets.hh"

#include "RNA_access.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender {

namespace nodes::node_shader_parallax_cc {

static CLG_LogRef LOG = {"node.shader.parallax"};
static constexpr const char *parallax_helper_filename = "gpu_shader_material_parallax.glsl";
static constexpr const char *parallax_plane_wrapper_filename =
    "__node_parallax_plane_offset_runtime.glsl";
static constexpr const char *parallax_plane_wrapper_name = "node_parallax_plane_offset_runtime";
static constexpr const char *parallax_plane_normal_wrapper_name =
    "node_parallax_plane_offset_normal_runtime";
static thread_local Set<std::string> active_height_helper_keys;
static thread_local Vector<const bNode *> active_height_helper_nodes;

static int effective_mode(const int mode)
{
  const int value = mode & 0xff;
  switch (value) {
    case SHD_PARALLAX_PLANE_OFFSET:
    case SHD_PARALLAX_OCCLUSION:
    case SHD_PARALLAX_RELIEF:
    case SHD_PARALLAX_SECANT_RELIEF:
      return value;
    default:
      return SHD_PARALLAX_OCCLUSION;
  }
}

static bool node_use_shadow(const bNode &node)
{
  const NodeShaderParallax *data = static_cast<const NodeShaderParallax *>(node.storage);
  return data && data->use_shadow != 0;
}

static bool mode_uses_refinement(const int mode)
{
  return mode == SHD_PARALLAX_RELIEF || mode == SHD_PARALLAX_SECANT_RELIEF;
}

static void node_declare(NodeDeclarationBuilder &b)
{
  b.is_function_node();
  const bNode *node = b.node_or_null();
  const int mode = effective_mode(node ? node->custom1 : SHD_PARALLAX_OCCLUSION);
  const bool uses_height_source = mode != SHD_PARALLAX_PLANE_OFFSET;
  const bool uses_refinement = mode_uses_refinement(mode);
  const bool uses_shadow = uses_height_source && node && node_use_shadow(*node);

  const bool world = uses_height_source && node && node->custom2 == 1;
  b.add_input<decl::Closure>("Height Source"_ustr)
      .description("Closure Output or Image to Closure source sampled as height")
      .available(uses_height_source);
  b.add_input<decl::Vector>("UV"_ustr).default_input_type(NODE_DEFAULT_INPUT_POSITION_FIELD);
  b.add_input<decl::Float>("Scale"_ustr)
      .default_value(0.05f)
      .min(-FLT_MAX)
      .max(FLT_MAX)
      .description("Parallax displacement amount in UV space")
      .available(!world);
  b.add_input<decl::Float>("Height"_ustr)
      .default_value(0.05f)
      .min(0.0f)
      .subtype(PROP_DISTANCE)
      .description("Inward thickness of the height field in world units")
      .available(world);
  b.add_input<decl::Float>("Offset"_ustr)
      .min(-1.0f)
      .max(1.0f)
      .description("Bias applied before clamping height to the unit interval")
      .available(uses_height_source);
  b.add_input<decl::Float>("Min Steps"_ustr)
      .default_value(8.0f)
      .min(1.0f)
      .max(128.0f)
      .available(uses_height_source);
  b.add_input<decl::Float>("Max Steps"_ustr)
      .default_value(32.0f)
      .min(1.0f)
      .max(128.0f)
      .available(uses_height_source);
  b.add_input<decl::Float>("Refinement Steps"_ustr)
      .default_value(2.0f)
      .min(0.0f)
      .max(8.0f)
      .available(uses_refinement);
  b.add_input<decl::Vector>("Sun Direction (World Space)"_ustr)
      .default_value({0.0f, 0.0f, 1.0f})
      .description("Direction towards the light, including Light Evaluation Direction")
      .available(uses_shadow);
  b.add_output<decl::Vector>("UV"_ustr).description("Parallax-adjusted UV coordinates");
  b.add_output<decl::Vector>("Normal"_ustr).description("World normal from the height field");
  b.add_output<decl::Float>("Shadow"_ustr)
      .description("Height field visibility towards the light")
      .available(uses_shadow);
  b.add_output<decl::Float>("Depth Offset"_ustr)
      .description("View Z change for Material Output Depth Offset")
      .available(world);
}

static const char *node_uv_map(const bNode &node)
{
  const NodeShaderParallax *data = static_cast<const NodeShaderParallax *>(node.storage);
  return data ? data->uv_map : "";
}

static void node_layout(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  layout.prop(ptr, "mode", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
  bNode *node = static_cast<bNode *>(ptr->data);
  if (node && effective_mode(node->custom1) != SHD_PARALLAX_PLANE_OFFSET) {
    layout.prop(ptr, "space", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
    layout.prop(ptr, "use_shadow", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
  }

  PointerRNA obptr = CTX_data_pointer_get(C, "active_object");
  Object *object = static_cast<Object *>(obptr.data);
  if (object && object->type == OB_MESH) {
    Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
    if (depsgraph) {
      Object *object_eval = DEG_get_evaluated(depsgraph, object);
      PointerRNA dataptr = RNA_id_pointer_create(object_eval->data);
      layout.prop_search(ptr, "uv_map", &dataptr, "uv_layers", "", ICON_GROUP_UVS);
      return;
    }
  }

  layout.prop(ptr, "uv_map", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_GROUP_UVS);
}

static void node_init(bNodeTree * /*ntree*/, bNode *node)
{
  node->custom1 = SHD_PARALLAX_OCCLUSION;
  node->custom2 = 0;
  node->storage = MEM_new<NodeShaderParallax>("NodeShaderParallax");
}

static void node_blend_read_storage(bNodeTree & /*ntree*/,
                                    bNode &node,
                                    BlendDataReader & /*reader*/)
{
  if (node.storage == nullptr) {
    node.storage = MEM_new<NodeShaderParallax>("NodeShaderParallax");
  }
}

static const bNodeSocket *find_node_input_socket_by_identifier(const bNode &node,
                                                               const StringRef identifier)
{
  for (const bNodeSocket *socket : node.input_sockets()) {
    if (identifier == socket->identifier) {
      return socket;
    }
  }
  return nullptr;
}

static const bNodeSocket *find_closure_output_socket_by_name(const bNode &node,
                                                             const StringRef name)
{
  if (!node.is_type("NodeClosureOutput"_ustr) || node.storage == nullptr) {
    return nullptr;
  }

  const auto &storage = *static_cast<const NodeClosureOutput *>(node.storage);
  for (const int i : IndexRange(storage.output_items.items_num)) {
    const NodeClosureOutputItem &item = storage.output_items.items[i];
    if (item.name != nullptr && name == item.name) {
      return &node.input_socket(i);
    }
  }
  return nullptr;
}

static const bNode *find_localized_copy_of_original_node(const bNodeTree &tree,
                                                         const bNode &original_node)
{
  for (const bNode *node : tree.all_nodes()) {
    if (node->runtime->original == &original_node) {
      return node;
    }
  }
  return nullptr;
}

static const bNodeLink *find_used_direct_link(const bNodeSocket &socket)
{
  for (const bNodeLink *link : socket.directly_linked_links()) {
    if (link->is_used()) {
      return link;
    }
  }
  return nullptr;
}

static const bNodeLink *find_any_direct_link(const bNodeSocket &socket)
{
  for (const bNodeLink *link : socket.directly_linked_links()) {
    if (link->fromnode != nullptr) {
      return link;
    }
  }
  return nullptr;
}

static bool closure_output_has_required_height_signature(const bNode &closure_output_node,
                                                         std::string &r_error)
{
  if (!closure_output_node.is_type("NodeClosureOutput"_ustr) ||
      closure_output_node.storage == nullptr)
  {
    r_error = "Height Source must be a Closure Output or Image to Closure node";
    return false;
  }

  const auto &storage = *static_cast<const NodeClosureOutput *>(closure_output_node.storage);

  bool has_uv = false;
  for (const int i : IndexRange(storage.input_items.items_num)) {
    const NodeClosureInputItem &item = storage.input_items.items[i];
    if (item.name != nullptr && STREQ(item.name, "UV") && item.socket_type == SOCK_VECTOR) {
      has_uv = true;
      break;
    }
  }
  if (!has_uv) {
    r_error = "Closure Output must expose a Vector input item named 'UV'";
    return false;
  }

  const bNodeSocket *height_socket = find_closure_output_socket_by_name(closure_output_node,
                                                                        "Height");
  if (height_socket == nullptr || height_socket->type != SOCK_FLOAT) {
    r_error = "Closure Output must expose a Float output item named 'Height'";
    return false;
  }

  return true;
}

static void mark_node_upstream_for_height_helper(const bNode &node,
                                                 Set<const bNode *> &r_visited_nodes);

static void mark_socket_upstream_for_height_helper(const bNodeSocket &socket,
                                                   Set<const bNode *> &r_visited_nodes)
{
  for (const bNodeLink *link : socket.directly_linked_links()) {
    if (!link->is_used() || link->fromnode == nullptr) {
      continue;
    }
    mark_node_upstream_for_height_helper(*link->fromnode, r_visited_nodes);
  }
}

static void mark_node_upstream_for_height_helper(const bNode &node,
                                                 Set<const bNode *> &r_visited_nodes)
{
  const bNode *node_to_mark = &node;
  const bNode *node_original = node.runtime->original ? node.runtime->original : &node;
  if (const bNode *localized_node = find_localized_copy_of_original_node(node.owner_tree(),
                                                                         *node_original))
  {
    node_to_mark = localized_node;
  }

  if (!r_visited_nodes.add(node_to_mark)) {
    return;
  }
  const_cast<bNode &>(*node_to_mark).runtime->need_exec = 1;
  for (const bNodeSocket *input_socket : node_to_mark->input_sockets()) {
    mark_socket_upstream_for_height_helper(*input_socket, r_visited_nodes);
  }
}

struct HeightHelper {
  std::string helper_name;
  std::string uv_global_name;
  std::string sub_function_name;
  bool uses_image = false;
};

static GPUNodeStack *find_input_stack_by_identifier(const bNode &node,
                                                    GPUNodeStack *in,
                                                    const StringRef identifier)
{
  if (in == nullptr) {
    return nullptr;
  }
  int input_index = 0;
  for (const bNodeSocket *socket : node.input_sockets()) {
    if (identifier == socket->identifier) {
      return &in[input_index];
    }
    input_index++;
  }
  return nullptr;
}

static bool resolve_height_source_link(const bNode &node, const bNodeLink *&r_link)
{
  r_link = nullptr;
  const bNodeSocket *height_socket = find_node_input_socket_by_identifier(node, "Height Source");
  if ((height_socket == nullptr || !height_socket->is_directly_linked()) && node.runtime->original)
  {
    height_socket = find_node_input_socket_by_identifier(*node.runtime->original, "Height Source");
  }
  if (height_socket == nullptr || !height_socket->is_directly_linked()) {
    return false;
  }
  r_link = find_used_direct_link(*height_socket);
  return r_link != nullptr && r_link->fromnode != nullptr;
}

static bool build_closure_output_height_helper(GPUMaterial *mat,
                                               const bNode &node,
                                               const bNodeLink &height_link,
                                               const StringRef wrapper_filename,
                                               const StringRef helper_name,
                                               const StringRef uv_global_name,
                                               HeightHelper &r_helper,
                                               std::string &r_error)
{
  const bNode *logical_node = node.runtime->original ? node.runtime->original : &node;
  const bNode *eval_node = &node;
  if (const bNode *localized_node = find_localized_copy_of_original_node(node.owner_tree(),
                                                                         *logical_node))
  {
    eval_node = localized_node;
  }

  const std::string helper_key = std::to_string(reinterpret_cast<uintptr_t>(eval_node));
  if (!active_height_helper_keys.add(helper_key)) {
    r_error = "Recursive Parallax Height Source dependency detected on node '" +
              std::string(logical_node->name) + "'";
    return false;
  }
  active_height_helper_nodes.append(logical_node);
  const auto release_active_helper = [&]() {
    active_height_helper_keys.remove(helper_key);
    active_height_helper_nodes.pop_last();
  };
  bool active_helper_released = false;
  BLI_SCOPED_DEFER([&]() {
    if (!active_helper_released) {
      release_active_helper();
    }
  });

  const bNode *closure_output_node = height_link.fromnode;
  const bNode *closure_output_original = closure_output_node->runtime->original ?
                                             closure_output_node->runtime->original :
                                             closure_output_node;
  if (const bNode *localized_node = find_localized_copy_of_original_node(node.owner_tree(),
                                                                         *closure_output_original))
  {
    closure_output_node = localized_node;
  }

  std::string closure_error;
  if (!closure_output_has_required_height_signature(*closure_output_node, closure_error)) {
    r_error = "Height Source Closure Output is missing required closure items: " + closure_error;
    return false;
  }

  const bNodeSocket *height_socket = find_closure_output_socket_by_name(*closure_output_node,
                                                                        "Height");
  const bNodeLink *height_source_link = find_any_direct_link(*height_socket);
  const bNodeSocket *sample_socket = height_socket;

  bNodeExecContext context = {};
  bNodeTree *helper_tree = const_cast<bNodeTree *>(&closure_output_node->owner_tree());

  /* Snapshot need_exec BEFORE building the helper exec tree; ntreeShaderBeginExecTree_internal
   * resets every node's need_exec to 1, so a later snapshot would restore all-1s and corrupt the
   * calling compile (see the GLSL closure callback helper for details). */
  Vector<int> previous_need_exec;
  for (bNode &tree_node : helper_tree->nodes) {
    previous_need_exec.append(tree_node.runtime->need_exec);
  }
  BLI_SCOPED_DEFER([&]() {
    int node_index = 0;
    for (bNode &tree_node : helper_tree->nodes) {
      tree_node.runtime->need_exec = previous_need_exec[node_index++];
    }
  });

  bNodeTreeExec *exec = ntreeShaderBeginExecTree_internal(
      &context, helper_tree, bke::NODE_INSTANCE_KEY_BASE);
  if (exec == nullptr) {
    r_error = "Could not build a helper shader tree for Parallax Height Source";
    return false;
  }
  BLI_SCOPED_DEFER([&]() { ntreeShaderEndExecTree_internal(exec); });

  for (bNode &tree_node : helper_tree->nodes) {
    tree_node.runtime->need_exec = 0;
  }

  Set<const bNode *> visited_nodes;
  if (const bke::bNodeZoneType *closure_zone_type = bke::zone_type_by_node_type(
          NODE_CLOSURE_OUTPUT))
  {
    if (bNode *closure_input_node = closure_zone_type->get_corresponding_input(
            *helper_tree, const_cast<bNode &>(*closure_output_node)))
    {
      mark_node_upstream_for_height_helper(*closure_input_node, visited_nodes);
    }
  }
  if (height_source_link != nullptr && height_source_link->fromnode != nullptr) {
    mark_node_upstream_for_height_helper(*height_source_link->fromnode, visited_nodes);
  }
  else {
    mark_socket_upstream_for_height_helper(*height_socket, visited_nodes);
  }

  GPU_material_closure_uv_source_push(mat, StringRefNull(uv_global_name), GPU_VEC3);
  BLI_SCOPED_DEFER([&]() { GPU_material_closure_uv_source_pop(mat); });
  const std::string uv_dx_global_name = uv_global_name + "_dx";
  const std::string uv_dy_global_name = uv_global_name + "_dy";
  GPU_material_closure_uv_gradient_source_push(
      mat, StringRefNull(uv_dx_global_name), StringRefNull(uv_dy_global_name));
  BLI_SCOPED_DEFER([&]() { GPU_material_closure_uv_gradient_source_pop(mat); });

  ntreeExecGPUNodes(exec, mat, nullptr);

  bNodeStack *height_stack = node_get_socket_stack(exec->stack,
                                                   const_cast<bNodeSocket *>(sample_socket));
  GPUNodeLink *height_gpu_link = (height_stack != nullptr) ?
                                     static_cast<GPUNodeLink *>(height_stack->data) :
                                     nullptr;
  if (height_gpu_link == nullptr && height_stack != nullptr) {
    height_gpu_link = GPU_constant(height_stack->vec);
  }
  if (height_gpu_link == nullptr) {
    r_error = "Could not evaluate Parallax Height Source Height";
    return false;
  }

  release_active_helper();
  active_helper_released = true;

  const char *sub_function_name = GPU_material_split_sub_function(
      mat, GPU_FLOAT, &height_gpu_link, StringRefNull(wrapper_filename));
  r_helper.helper_name = helper_name;
  r_helper.uv_global_name = uv_global_name;
  r_helper.sub_function_name = sub_function_name;
  r_helper.uses_image = false;
  return true;
}

static bool build_image_height_helper(GPUMaterial *mat,
                                      const bNodeLink &height_link,
                                      const StringRef helper_name,
                                      HeightHelper &r_helper,
                                      GPUNodeStack *height_stack)
{
  bNode *image_node = height_link.fromnode;
  const auto *data = static_cast<const NodeShaderImageToClosure *>(image_node->storage);
  std::string error;
  if (!height_stack || !data || data->texture_type != IMA_IMAGE_TO_CLOSURE_TEXTURE_2D ||
      !node_shader_image_to_closure_bind(mat, *image_node, *height_stack, error))
  {
    return false;
  }
  r_helper.helper_name = helper_name;
  r_helper.uses_image = true;
  return true;
}

static GPUNodeStack *ensure_uv_stack(GPUMaterial *mat, bNode *node, GPUNodeStack *in)
{
  GPUNodeStack *uv_stack = find_input_stack_by_identifier(*node, in, "UV");
  if (uv_stack != nullptr && uv_stack->link == nullptr) {
    uv_stack->link = GPU_attribute(
        mat, CD_AUTO_FROM_NAME, node->custom2 ? node_uv_map(*node) : "");
    node_shader_gpu_bump_tex_coord(mat, node, &uv_stack->link);
  }
  return uv_stack;
}

static void set_fallback_outputs(GPUMaterial *mat,
                                 bNode *node,
                                 GPUNodeStack *in,
                                 GPUNodeStack *out)
{
  static float zero_value[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  static float one_value[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  if (out == nullptr) {
    return;
  }
  GPUNodeStack *uv_stack = ensure_uv_stack(mat, node, in);
  if (uv_stack != nullptr && uv_stack->link != nullptr) {
    out[0].link = uv_stack->link;
  }
  else {
    out[0].link = GPU_constant(zero_value);
  }
  if (!out[1].end) {
    GPU_link(mat, "world_normals_get", GPU_shading_data(), &out[1].link);
  }
  if (!out[2].end) {
    out[2].link = GPU_constant(one_value);
    if (!out[3].end) {
      out[3].link = GPU_constant(zero_value);
    }
  }
}

static std::string build_height_helper_block(const HeightHelper &helper)
{
  if (helper.uses_image) {
    return "";
  }

  std::stringstream ss;
  ss << "float " << helper.sub_function_name << "(KernelGlobals kg, ShadingData sd);\n";
  ss << "\n";
  ss << "float3 " << helper.uv_global_name << " = float3(0.0);\n";
  ss << "float2 " << helper.uv_global_name << "_dx = float2(0.0);\n";
  ss << "float2 " << helper.uv_global_name << "_dy = float2(0.0);\n\n";
  ss << "float " << helper.helper_name
     << "(KernelGlobals kg, ShadingData sd, float3 uv, float2 uv_dx, float2 uv_dy)\n{\n";
  ss << "  " << helper.uv_global_name << " = uv;\n";
  ss << "  " << helper.uv_global_name << "_dx = uv_dx;\n";
  ss << "  " << helper.uv_global_name << "_dy = uv_dy;\n";
  ss << "  return " << helper.sub_function_name << "(kg, sd);\n}\n\n";
  return ss.str();
}

/* Only the height callback and the active sockets vary between images and closures. */
static std::string build_wrapper_source(const StringRef name,
                                        const HeightHelper &helper,
                                        const int mode,
                                        const bool world,
                                        const bool normal,
                                        const bool depth,
                                        const bool shadow)
{
  std::stringstream ss;
  ss << build_height_helper_block(helper);
  const char *sampler = helper.uses_image ? "sampler2D height_image, " : "";
  if (helper.uses_image) {
    ss << "#define PX_SAMPLE(p) saturate(parallax_height_image(height_image, p, dx, dy) + bias)\n";
  }
  else {
    ss << "#define PX_SAMPLE(p) saturate(" << helper.helper_name
       << "(kg, sd, float3(p, uv.z), dx, dy) + bias)\n";
  }
  ss << "void " << name << "(" << sampler
     << "float3 uv, float scale, float bias, float minimum, float maximum, ";
  if (mode_uses_refinement(mode)) {
    ss << "float refinement, ";
  }
  ss << "float4 tangent, KernelGlobals kg, _ref(ShadingData, sd), out float3 hit";
  if (normal) {
    ss << ", out float3 normal";
  }
  if (depth) {
    ss << ", out float offset";
  }
  if (shadow) {
    ss << ", out float4 params, out float4 gradients, out float3 axis_u, out float3 axis_v,"
          " out float3 axis_n, out float center";
  }
  ss << ")\n{\n  const bool world = " << (world ? "true" : "false") << ";\n";
  if (!shadow) {
    ss << "  float3 axis_u, axis_v, axis_n;\n";
  }
  ss << R"GLSL(
  float3 eye;
  float camera_z;
  bool valid = parallax_frame(kg, sd, tangent, uv, world, axis_u, axis_v, axis_n, eye, camera_z);
  float2 dx, dy;
  parallax_uv_gradients(uv, dx, dy);
  hit = uv;
)GLSL";
  if (normal) {
    ss << "  normal = axis_n;\n";
  }
  if (depth) {
    ss << "  offset = 0.0f;\n";
  }
  if (shadow) {
    ss << "  params = float4(0.0f); gradients = float4(dx, dy); center = 1.0f;\n";
  }
  ss << R"GLSL(
  if (!valid || scale == 0.0f || (world && scale < 0.0f)) {
    return;
  }
  float cosine = max(abs(dot(eye, axis_n)), 1.0e-5f);
  float2 travel = -scale * float2(dot(eye, axis_u), dot(eye, axis_v)) / cosine;
  float count = parallax_steps(minimum, maximum, cosine);
  float lo = 0.0f;
  float hi = 0.0f;
  float start_height = PX_SAMPLE(uv.xy);
  float a = start_height - 1.0f;
  float b = a;
  float t = -a;
  if (a < 0.0f && dot(travel, travel) > 0.0f) {
    for (int i = 1; i <= 128; ++i) {
      hi = float(i) / count;
      b = PX_SAMPLE(uv.xy + travel * hi) - (1.0f - hi);
      if (b >= 0.0f || float(i) >= count) {
        break;
      }
      lo = hi;
      a = b;
    }
)GLSL";
  if (mode_uses_refinement(mode)) {
    ss << R"GLSL(
    for (int j = 0; j < 8; ++j) {
      if (float(j) >= floor(refinement + 0.5f) || b == 0.0f) {
        break;
      }
      float w = 0.5f;
)GLSL";
    if (mode == SHD_PARALLAX_SECANT_RELIEF) {
      ss << R"GLSL(
      float candidate = -a / max(b - a, 1.0e-7f);
      if (candidate > 0.05f && candidate < 0.95f) {
        w = candidate;
      }
)GLSL";
    }
    ss << R"GLSL(
      float mid = mix(lo, hi, w);
      float residual = PX_SAMPLE(uv.xy + travel * mid) - (1.0f - mid);
      if (residual >= 0.0f) {
        hi = mid;
        b = residual;
      }
      else {
        lo = mid;
        a = residual;
      }
      if (abs(residual) <= 1.0e-5f) {
        break;
      }
    }
)GLSL";
  }
  ss << R"GLSL(
    t = b == 0.0f ? hi : mix(lo, hi, saturate(-a / max(b - a, 1.0e-7f)));
    hit.xy += travel * t;
  }
)GLSL";
  if (depth) {
    ss << "  offset = -scale * t * camera_z / cosine;\n";
  }
  if (shadow) {
    ss << "  params = float4(scale, bias, minimum, maximum);\n";
  }
  if (normal || shadow) {
    ss << (shadow ? "  " : "  float ")
       << "center = all(equal(hit.xy, uv.xy)) ? start_height : PX_SAMPLE(hit.xy);\n";
  }
  if (normal) {
    ss << R"GLSL(
  float2 step_uv = max(sqrt(dx * dx + dy * dy), float2(1.0e-4f));
  float du = PX_SAMPLE(hit.xy + float2(step_uv.x, 0.0f)) - center;
  float dv = PX_SAMPLE(hit.xy + float2(0.0f, step_uv.y)) - center;
  normal = parallax_safe_normalize(axis_n - scale *
      (axis_u * (du / step_uv.x) + axis_v * (dv / step_uv.y)));
)GLSL";
  }
  ss << "}\n";
  if (shadow) {
    ss << "void " << name << "_shadow(" << sampler << R"GLSL(float3 sun, float3 uv,
    float4 params, float4 gradients, float3 axis_u, float3 axis_v, float3 axis_n,
    float center, KernelGlobals kg, _ref(ShadingData, sd), out float visibility)
{
  visibility = 1.0f;
  if (params.x == 0.0f || dot(sun, sun) == 0.0f) {
    return;
  }
  float3 L = parallax_safe_normalize(sun);
  float cosine = dot(L, axis_n);
  if (cosine <= 1.0e-5f) {
    visibility = 0.0f;
    return;
  }
  float bias = params.y;
  float2 dx = gradients.xy;
  float2 dy = gradients.zw;
  float count = parallax_steps(params.z, params.w, cosine);
  float2 slope = params.x * float2(dot(L, axis_u), dot(L, axis_v)) / cosine;
  if (center >= 1.0f || dot(slope, slope) == 0.0f) {
    return;
  }
  float dh = (1.0f - center) / count;
  for (int i = 1; i < 128; ++i) {
    if (float(i) >= count) {
      break;
    }
    float rise = float(i) * dh;
    if (PX_SAMPLE(uv.xy + slope * rise) > center + rise) {
      visibility = 0.0f;
      break;
    }
  }
}
)GLSL";
  }
  ss << "#undef PX_SAMPLE\n";
  return ss.str();
}
static std::string build_plane_offset_wrapper_source()
{
  std::stringstream ss;
  ss << "void " << parallax_plane_wrapper_name
     << "(float3 uv_in, float scale, float4 tangent, KernelGlobals kg, _ref(ShadingData, sd), out "
        "float3 uv_out)\n";
  ss << "{\n";
  ss << "  float3 normal_tmp;\n";
  ss << "  node_parallax_plane_offset(uv_in, scale, tangent, kg, sd, uv_out, normal_tmp);\n";
  ss << "}\n\n";
  ss << "void " << parallax_plane_normal_wrapper_name;
  ss << "(float3 uv_in, float scale, float4 tangent, KernelGlobals kg, _ref(ShadingData, sd), out "
        "float3 uv_out, ";
  ss << "out float3 normal_out)\n";
  ss << "{\n";
  ss << "  node_parallax_plane_offset(uv_in, scale, tangent, kg, sd, uv_out, normal_out);\n";
  ss << "}\n";
  return ss.str();
}

static void add_plane_offset_wrapper_source(GPUMaterial *mat)
{
  const Vector<StringRefNull> dependencies = {parallax_helper_filename};
  const std::string wrapper_source = build_plane_offset_wrapper_source();
  GPU_material_generated_source_add(
      mat, parallax_plane_wrapper_filename, dependencies, wrapper_source.c_str());
}

static Vector<GPUNodeStack> input_stack_with_tangent(GPUMaterial *mat,
                                                     const bNode &node,
                                                     GPUNodeStack *in)
{
  Vector<GPUNodeStack> stack;
  if (in != nullptr) {
    for (int i = 0; !in[i].end; i++) {
      stack.append(in[i]);
    }
  }

  GPUNodeStack tangent = {};
  tangent.type = GPU_VEC4;
  tangent.value = float4(0.0f, 0.0f, 0.0f, 1.0f);
  tangent.link = GPU_attribute(mat, CD_TANGENT, node_uv_map(node));
  tangent.hasinput = true;
  tangent.sockettype = SOCK_VECTOR;
  stack.append(tangent);

  GPUNodeStack end = {};
  end.end = true;
  stack.append(end);
  return stack;
}

/* GPU code generation preserves insertion order. A link from Light Evaluation causes the
 * iteration to start before this node is visited. Move the hit and only its dependencies
 * ahead of that iteration, unless they need a zone value themselves. */
static void schedule_view_hit(GPUMaterial *mat, GPUNode *hit)
{
  Set<GPUNode *> needed;
  needed.add(hit);
  Vector<GPUNode *> ordered;
  for (GPUNode *current = hit; current; current = current->prev) {
    if (current->zone_index != -1) {
      if (STREQ(current->name, "LIGHT_ITER_BEGIN") && !needed.contains(current)) {
        auto &nodes = gpu_material_node_graph(mat)->nodes;
        while (!ordered.is_empty()) {
          GPUNode *move = ordered.pop_last();
          BLI_remlink(&nodes, move);
          BLI_insertlinkbefore(&nodes, current, move);
        }
      }
      return;
    }
    if (!needed.contains(current)) {
      continue;
    }
    ordered.append(current);
    for (GPUInput &input : current->inputs) {
      if (input.source == GPU_SOURCE_OUTPUT && input.link && input.link->output) {
        needed.add(input.link->output->node);
      }
    }
  }
}

static int gpu_shader_parallax(GPUMaterial *mat,
                               bNode *node,
                               bNodeExecData * /*execdata*/,
                               GPUNodeStack *in,
                               GPUNodeStack *out)
{
  if (!active_height_helper_nodes.is_empty() &&
      !GPU_material_closure_uv_source_get(mat).is_empty())
  {
    const bNode *logical_node = node->runtime->original ? node->runtime->original : node;
    for (const bNode *active_logical_node : active_height_helper_nodes) {
      if (active_logical_node == logical_node) {
        set_fallback_outputs(mat, node, in, out);
        return 1;
      }
    }
  }

  const std::string unique_suffix = std::to_string(node->identifier);
  const std::string wrapper_name = "node_parallax_" + unique_suffix;
  const std::string wrapper_filename = "__node_parallax_" + unique_suffix + ".glsl";
  const std::string helper_name = "parallax_height_sample_" + unique_suffix;
  const std::string uv_global_name = "parallax_height_uv_" + unique_suffix;
  const int mode = effective_mode(node->custom1);
  const bool use_normal = out[1].hasoutput;
  const bool world = node->custom2 && mode != SHD_PARALLAX_PLANE_OFFSET;
  const bool depth = world && out[3].hasoutput;
  const bool shadow = mode != SHD_PARALLAX_PLANE_OFFSET && node_use_shadow(*node) &&
                      out[2].hasoutput;

  GPU_material_flag_set(mat, GPU_MATFLAG_OBJECT_INFO);
  for (const int i : node->input_sockets().index_range()) {
    if (!node->input_socket(i).is_available()) {
      in[i].type = GPU_NONE;
    }
  }
  if (mode == SHD_PARALLAX_PLANE_OFFSET) {
    ensure_uv_stack(mat, node, in);
    add_plane_offset_wrapper_source(mat);
    Vector<GPUNodeStack> inputs = input_stack_with_tangent(mat, *node, in);
    out[2].type = out[3].type = GPU_NONE;
    if (!use_normal) {
      out[1].type = GPU_NONE;
    }
    return GPU_stack_link_custom(mat,
                                 node,
                                 use_normal ? parallax_plane_normal_wrapper_name :
                                              parallax_plane_wrapper_name,
                                 parallax_plane_wrapper_filename,
                                 GPU_CUSTOM_NODE_DEPENDENCY_SHADING_CONTEXT,
                                 inputs.data(),
                                 out);
  }

  const bNodeLink *height_link = nullptr;
  if (!resolve_height_source_link(*node, height_link)) {
    CLOG_WARN(
        &LOG, "Parallax node '%s' is missing a Height Source; passing UV through", node->name);
    set_fallback_outputs(mat, node, in, out);
    return 1;
  }

  GPUNodeStack *height_stack = find_input_stack_by_identifier(*node, in, "Height Source");
  HeightHelper height_helper;
  if (height_link->fromnode->is_type("ShaderNodeImageToClosure"_ustr)) {
    if (!build_image_height_helper(mat, *height_link, helper_name, height_helper, height_stack)) {
      CLOG_WARN(&LOG,
                "Parallax node '%s' requires a 2D Image to Closure source or a valid Closure "
                "Output source; passing UV through",
                node->name);
      set_fallback_outputs(mat, node, in, out);
      return 1;
    }
  }
  else if (height_link->fromnode->is_type("NodeClosureOutput"_ustr)) {
    std::string error;
    if (!build_closure_output_height_helper(mat,
                                            *node,
                                            *height_link,
                                            wrapper_filename,
                                            helper_name,
                                            uv_global_name,
                                            height_helper,
                                            error))
    {
      CLOG_WARN(&LOG, "Parallax node '%s': %s; passing UV through", node->name, error.c_str());
      set_fallback_outputs(mat, node, in, out);
      return 1;
    }
    if (height_stack != nullptr) {
      height_stack->type = GPU_NONE;
      height_stack->link = nullptr;
    }
  }
  else {
    CLOG_WARN(&LOG,
              "Parallax node '%s' Height Source must be Image to Closure or Closure Output; "
              "passing UV through",
              node->name);
    set_fallback_outputs(mat, node, in, out);
    return 1;
  }

  ensure_uv_stack(mat, node, in);

  const std::string source = build_wrapper_source(
      wrapper_name, height_helper, mode, world, use_normal, depth, shadow);
  const Vector<StringRefNull> dependencies = {parallax_helper_filename};
  GPU_material_generated_source_add(mat, wrapper_filename.c_str(), dependencies, source.c_str());

  /* The view intersection must not depend on a LightIndex, even when its visibility does. */
  Vector<GPUNodeStack> inputs = input_stack_with_tangent(mat, *node, in);
  GPUNodeStack *sun = find_input_stack_by_identifier(*node, in, "Sun Direction (World Space)");
  inputs[sun - in].type = GPU_NONE;
  Vector<GPUNodeStack> hit;
  hit.append(out[0]);
  if (use_normal) {
    hit.append(out[1]);
  }
  if (depth) {
    hit.append(out[3]);
  }
  const int first_extra = hit.size();
  if (shadow) {
    for (GPUType type : {GPU_VEC4, GPU_VEC4, GPU_VEC3, GPU_VEC3, GPU_VEC3, GPU_FLOAT}) {
      GPUNodeStack extra = {};
      extra.type = type;
      hit.append(extra);
    }
  }
  GPUNodeStack end = {};
  end.end = true;
  hit.append(end);
  if (!GPU_stack_link_custom(mat,
                             node,
                             wrapper_name.c_str(),
                             wrapper_filename.c_str(),
                             GPU_CUSTOM_NODE_DEPENDENCY_SHADING_CONTEXT,
                             inputs.data(),
                             hit.data()))
  {
    return 0;
  }
  out[0].link = hit[0].link;
  if (use_normal) {
    out[1].link = hit[1].link;
  }
  if (depth) {
    out[3].link = hit[first_extra - 1].link;
  }
  if (!shadow) {
    return 1;
  }

  if (sun->link) {
    schedule_view_hit(mat, hit[0].link->output->node);
  }
  Vector<GPUNodeStack> lighting;
  for (int i = 0; !in[i].end; ++i) {
    GPUNodeStack entry = {};
    entry.type = GPU_NONE;
    if (&in[i] == sun) {
      entry = *sun;
    }
    if (&in[i] == height_stack && height_helper.uses_image) {
      std::string error;
      if (!node_shader_image_to_closure_bind(mat, *height_link->fromnode, entry, error)) {
        return 0;
      }
    }
    lighting.append(entry);
  }
  lighting.append(hit[0]);
  for (int i = first_extra; !hit[i].end; ++i) {
    lighting.append(hit[i]);
  }
  lighting.append(end);
  GPUNodeStack visibility[] = {out[2], end};
  const std::string shadow_name = wrapper_name + "_shadow";
  if (!GPU_stack_link_custom(mat,
                             node,
                             shadow_name.c_str(),
                             wrapper_filename.c_str(),
                             GPU_CUSTOM_NODE_DEPENDENCY_SHADING_CONTEXT,
                             lighting.data(),
                             visibility))
  {
    return 0;
  }
  out[2].link = visibility[0].link;
  return 1;
}

static bool node_insert_link(bke::NodeInsertLinkParams &params)
{
  if (params.link.tonode != &params.node || params.link.tosock->type != SOCK_CLOSURE ||
      params.link.fromnode == nullptr || !params.link.fromnode->is_type("NodeClosureOutput"_ustr))
  {
    return true;
  }
  if (params.C == nullptr) {
    return true;
  }
  SpaceNode *snode = CTX_wm_space_node(params.C);
  if (snode == nullptr || snode->edittree != &params.ntree) {
    return true;
  }

  bNode &closure_output_node = *params.link.fromnode;
  const bke::bNodeZoneType *closure_zone_type = bke::zone_type_by_node_type(NODE_CLOSURE_OUTPUT);
  if (closure_zone_type == nullptr) {
    return true;
  }
  bNode *closure_input_node = closure_zone_type->get_corresponding_input(params.ntree,
                                                                         closure_output_node);
  if (closure_input_node == nullptr) {
    return true;
  }

  sync_sockets_closure(
      *snode, *closure_input_node, closure_output_node, nullptr, params.link.fromsock);
  return true;
}

}  // namespace nodes::node_shader_parallax_cc

void register_node_type_sh_parallax()
{
  namespace file_ns = nodes::node_shader_parallax_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeParallax"_ustr, SH_NODE_PARALLAX);
  ntype.ui_name = "Parallax";
  ntype.ui_description = "Offset UV coordinates from a closure-backed height source";
  ntype.enum_name_legacy = "PARALLAX";
  ntype.nclass = NODE_CLASS_OP_VECTOR;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = file_ns::node_layout;
  ntype.initfunc = file_ns::node_init;
  ntype.add_ui_poll = object_or_npr_eevee_shader_nodes_poll;
  ntype.default_width = 150;
  ntype.minwidth = 120;
  bke::node_type_storage(
      ntype, "NodeShaderParallax", node_free_standard_storage, node_copy_standard_storage);
  ntype.blend_data_read_storage_content = file_ns::node_blend_read_storage;
  ntype.gpu_fn = file_ns::gpu_shader_parallax;
  ntype.insert_link = file_ns::node_insert_link;

  bke::node_register_type(ntype);
}

}  // namespace blender
