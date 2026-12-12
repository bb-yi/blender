/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <bit>
#include <cmath>

#include "node_shader_util.hh"
#include "node_util.hh"

#include "BKE_node_runtime.hh"
#include "BLI_string_utf8.hh"
#include "NOD_rna_define.hh"
#include "NOD_shader.h"
#include "NOD_shader_numeric.hh"
#include "NOD_socket.hh"
#include "NOD_socket_search_link.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender::nodes::shader_numeric {

NODE_STORAGE_FUNCS(NodeShaderNumeric)

static std::optional<Type> socket_type(const bNodeSocket &socket)
{
  const int subtype = socket.typeinfo->subtype;
  switch (socket.type) {
    case SOCK_FLOAT:
      return Float;
    case SOCK_BOOLEAN:
      return Bool;
    case SOCK_RGBA:
      return Color;
    case SOCK_INT:
      return subtype == PROP_UNSIGNED ? UInt : Int;
    case SOCK_INT_VECTOR: {
      const int size = socket.default_value_typed<bNodeSocketValueIntVector>()->dimensions;
      const Type base = subtype == PROP_UNSIGNED ? UInt : subtype == PROP_BOOL_VECTOR ? Bool : Int;
      return vector_type(base, size ? size : 3);
    }
    case SOCK_VECTOR: {
      const int size = socket.default_value_typed<bNodeSocketValueVector>()->dimensions;
      return vector_type(Float, size ? size : 3);
    }
    default:
      return std::nullopt;
  }
}

const char *validation_error(const bNode &node)
{
  const NodeShaderNumeric &data = node_storage(node);
  if (node.is_type("ShaderNodeSwizzle"_ustr)) {
    const StringRef mask(data.mask);
    if (mask.is_empty() || mask.size() > 4) {
      return N_("Use one to four components");
    }
    for (const char c : mask) {
      if (c == '0' || c == '1') {
        continue;
      }
      if (component_index(c) < 0) {
        return N_("Use xyzw, rgba, 0 or 1");
      }
      if (component_index(c) >= width(data.input_type)) {
        return N_("Component exceeds input dimensions");
      }
    }
  }
  else if (node.is_type("ShaderNodeAppend"_ustr)) {
    if (scalar(data.input_type) != scalar(data.input_type_b)) {
      return N_("Use Cast to match input types");
    }
    if (width(data.input_type) + width(data.input_type_b) > 4) {
      return N_("Combined vector exceeds four components");
    }
  }
  else if (data.mode == Bitcast && (scalar(data.input_type) == Bool || data.target_type == Bool)) {
    return N_("Boolean values require Numeric mode");
  }
  return nullptr;
}

Type result_type(const bNode &node)
{
  const NodeShaderNumeric &data = node_storage(node);
  if (node.is_type("ShaderNodeCast"_ustr)) {
    return vector_type(data.target_type, width(data.input_type));
  }
  const int size = node.is_type("ShaderNodeSwizzle"_ustr) ?
                       int(strlen(data.mask)) :
                       width(data.input_type) + width(data.input_type_b);
  return vector_type(data.input_type, std::clamp(size, 1, 4));
}

static void declare_socket(NodeDeclarationBuilder &b, int type, UString name, bool output)
{
  const Type base = scalar(type);
  const int size = width(type);
  if (type == Color) {
    b.add_input<decl::Color>(name);
  }
  else if (size == 1) {
    if (base == Int || base == UInt) {
      auto &decl = output ? b.add_output<decl::Int>(name) : b.add_input<decl::Int>(name);
      if (base == UInt) {
        decl.subtype(PROP_UNSIGNED).min(0);
      }
    }
    else {
      const auto socket = base == Float ? SOCK_FLOAT : SOCK_BOOLEAN;
      if (output) {
        b.add_output(socket, name);
      }
      else {
        b.add_input(socket, name);
      }
    }
  }
  else if (base == Float) {
    auto &decl = output ? b.add_output<decl::Vector>(name) : b.add_input<decl::Vector>(name);
    decl.dimensions(size);
  }
  else {
    auto &decl = output ? b.add_output<decl::IntVector>(name) : b.add_input<decl::IntVector>(name);
    decl.dimensions(size);
    if (base == UInt) {
      decl.subtype(PROP_UNSIGNED).min(0);
    }
    if (base == Bool) {
      decl.subtype(PROP_BOOL_VECTOR).min(0).max(1);
    }
  }
}

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNode *node = b.node_or_null();
  if (!node) {
    return;
  }
  const NodeShaderNumeric &data = node_storage(*node);
  const bool append = node->is_type("ShaderNodeAppend"_ustr);
  declare_socket(b, data.input_type, append ? "A"_ustr : "Value"_ustr, false);
  if (append) {
    declare_socket(b, data.input_type_b, "B"_ustr, false);
  }
  declare_socket(b, result_type(*node), "Result"_ustr, true);
}

void update_types(bNodeTree &tree)
{
  /* Inlining has already resolved the declarations. Its new node IDs and folded links no
   * longer describe the editable graph, including implicit conversions on vec4 adapters. */
  if (tree.flag & NTREE_IS_GPU_SHADER_INTERNAL) {
    return;
  }
  tree.ensure_topology_cache();
  if (tree.nodes_by_type("ShaderNodeSwizzle"_ustr).is_empty() &&
      tree.nodes_by_type("ShaderNodeAppend"_ustr).is_empty() &&
      tree.nodes_by_type("ShaderNodeCast"_ustr).is_empty())
  {
    return;
  }
  /* Declarations can replace sockets while walking the graph. Keep the order and links,
   * whose endpoints are remapped by update_node_declaration_and_sockets. */
  Vector<bNode *> order(tree.toposort_left_to_right());
  Map<const bNode *, Vector<bNodeLink *, 2>> incoming;
  Set<const bNode *> input_adapters;
  for (bNodeLink *link : tree.all_links()) {
    /* An adapter feeding a migrated port inherits the old destination's implicit conversion.
     * E.g. Color -> XYZ must still drop alpha before appending the separate W. Once detached
     * from that port it behaves like any other operation. */
    if (is_operation(*link->fromnode) &&
        node_storage(*link->fromnode).interface_owner == link->tonode->identifier)
    {
      input_adapters.add(link->fromnode);
    }
    if (is_operation(*link->tonode) || link->tonode->is_reroute()) {
      incoming.lookup_or_add_default(link->tonode).append(link);
    }
  }
  for (bNode *node : order) {
    if (!is_operation(*node)) {
      continue;
    }
    NodeShaderNumeric &data = node_storage(*node);
    int a = data.input_type, b = data.input_type_b;
    bool has_a = false, has_b = false;
    const auto *links = incoming.lookup_ptr(node);
    if (links && !input_adapters.contains(node)) {
      for (bNodeLink *link : *links) {
        const bNodeLink *origin = link;
        int steps = 0;
        while (origin->fromnode->is_reroute() && steps++ < order.size()) {
          const auto *upstream = incoming.lookup_ptr(origin->fromnode);
          if (!upstream) {
            break;
          }
          origin = upstream->first();
        }
        if (origin->fromnode->is_reroute()) {
          continue;
        }
        if (const auto type = socket_type(*origin->fromsock)) {
          if (link->tosock == node->inputs.first()) {
            a = *type;
            has_a = true;
          }
          else {
            b = *type;
            has_b = true;
          }
        }
      }
    }
    if (node->is_type("ShaderNodeAppend"_ustr) && has_a != has_b) {
      int &unlinked = has_a ? b : a;
      unlinked = vector_type(has_a ? a : b, width(unlinked));
    }
    if (a != data.input_type || b != data.input_type_b) {
      data.input_type = a;
      data.input_type_b = b;
      update_node_declaration_and_sockets(tree, *node);
    }
    if (const char *error = validation_error(*node)) {
      std::lock_guard lock(tree.runtime->shader_node_errors_mutex);
      tree.runtime->shader_node_errors.lookup_or_add_default(node->identifier).add(
          {NodeWarningType::Error, IFACE_(error)});
    }
  }
}

/* Keep the exact representation of all four lanes through the inliner, including NaNs and
 * unsigned values that cannot be represented by an editable socket default. */
static uint32_t cast_lane(const NodeShaderNumeric &data, const uint32_t bits)
{
  const Type from = scalar(data.input_type);
  const Type to = Type(data.target_type);
  if (data.mode == Bitcast || from == to) {
    return bits;
  }
  if (to == Bool) {
    return from == Float ? std::bit_cast<float>(bits) != 0.0f : bits != 0;
  }
  if (to == Float) {
    const float value = from == Int ? float(std::bit_cast<int>(bits)) : float(bits);
    return std::bit_cast<uint32_t>(value);
  }
  if (from != Float) {
    return bits;
  }
  const double value = std::bit_cast<float>(bits);
  if (std::isnan(value)) {
    return 0;
  }
  if (to == UInt) {
    return uint32_t(std::clamp(value, 0.0, double(UINT32_MAX)));
  }
  return uint32_t(int(std::clamp(value, double(INT32_MIN), double(INT32_MAX))));
}

uint4 evaluate(const bNode &node, const uint4 &a, const uint4 &b)
{
  const NodeShaderNumeric &data = node_storage(node);
  const int size_a = width(data.input_type);
  uint4 result(0);
  for (const int i : IndexRange(width(result_type(node)))) {
    if (node.is_type("ShaderNodeSwizzle"_ustr)) {
      const int index = component_index(data.mask[i]);
      const uint32_t one = scalar(data.input_type) == Float ? std::bit_cast<uint32_t>(1.0f) : 1;
      result[i] = index >= 0 ? a[index] : (data.mask[i] == '1' ? one : 0);
    }
    else if (node.is_type("ShaderNodeAppend"_ustr)) {
      result[i] = i < size_a ? a[i] : b[i - size_a];
    }
    else {
      result[i] = cast_lane(data, a[i]);
    }
  }
  return result;
}

static std::string lane(const std::string &name, const int type, const int index)
{
  return width(type) == 1 ? name : name + "." + "xyzw"[index];
}

static std::string convert_component(const NodeShaderNumeric &data, const std::string &v)
{
  const Type from = scalar(data.input_type);
  const Type to = Type(data.target_type);
  if (from == to) {
    return v;
  }
  if (data.mode == Bitcast && (from == Float || to == Float)) {
    const char *fn = from == Float ? (to == UInt ? "floatBitsToUint" : "floatBitsToInt") :
                                     (from == UInt ? "uintBitsToFloat" : "intBitsToFloat");
    return std::string(fn) + "(" + v + ")";
  }
  if (to == Bool) {
    return "bool(" + v + ")";
  }
  if (to == Float) {
    return "float(" + v + ")";
  }
  if (from != Float) {
    return std::string(to == Int ? "int(" : "uint(") + v + ")";
  }
  /* The first representable float above INT_MAX/UINT_MAX is a power of two. */
  if (to == UInt) {
    return "(isnan(" + v + ") || " + v + " <= 0.0 ? 0u : " + v +
           " >= 4294967296.0 ? 4294967295u : uint(" + v + "))";
  }
  return "(isnan(" + v + ") ? 0 : " + v + " <= -2147483648.0 ? (-2147483647 - 1) : " + v +
         " >= 2147483648.0 ? 2147483647 : int(" + v + "))";
}

static int gpu_operation(GPUMaterial *mat, bNode *node, bNodeExecData *, GPUNodeStack *in,
                         GPUNodeStack *out)
{
  if (validation_error(*node)) {
    return 0;
  }
  const NodeShaderNumeric &data = node_storage(*node);
  const bool append = node->is_type("ShaderNodeAppend"_ustr);
  const bool swizzle = node->is_type("ShaderNodeSwizzle"_ustr);
  const std::string operation = append ? "append" : swizzle ? "swizzle" : "cast";
  std::string name = "node_numeric_" + operation + "_" + std::to_string(data.input_type);
  if (swizzle) {
    name += "_" + std::string(data.mask);
  }
  else if (append) {
    name += "_" + std::to_string(data.input_type_b);
  }
  else {
    name += "_" + std::to_string(data.target_type) + "_" + std::to_string(data.mode);
  }
  const std::string file = name + ".glsl";
  const std::string output_type = glsl_name(out[0].type);
  std::string source = "void " + name + "(" + glsl_name(in[0].type) + " a";
  if (append) {
    source += std::string(", ") + glsl_name(in[1].type) + " b";
  }
  source += ", out " + output_type + " result)\n{\n  result = " + output_type + "(";
  if (append) {
    source += "a, b";
  }
  else {
    for (const int i : IndexRange(width(result_type(*node)))) {
      if (i > 0) {
        source += ", ";
      }
      if (swizzle) {
        const int index = component_index(data.mask[i]);
        source += index < 0 ? std::string(1, data.mask[i]) : lane("a", data.input_type, index);
      }
      else {
        source += convert_component(data, lane("a", data.input_type, i));
      }
    }
  }
  source += ");\n}\n";
  GPU_material_generated_source_add(mat, file, {}, source, true);
  return GPU_stack_link_custom(mat, node, name, file, GPU_CUSTOM_NODE_DEPENDENCY_NONE, in, out);
}

static void draw(ui::Layout &layout, bContext *, PointerRNA *ptr)
{
  const bNode &node = *static_cast<const bNode *>(ptr->data);
  if (!node.input_socket(0).is_directly_linked()) {
    layout.prop(ptr, "input_type", UI_ITEM_NONE, "", ICON_NONE);
  }
  if (node.is_type("ShaderNodeAppend"_ustr)) {
    if (!node.input_socket(1).is_directly_linked()) {
      layout.prop(ptr, "input_type_b", UI_ITEM_NONE, "", ICON_NONE);
    }
  }
  else if (node.is_type("ShaderNodeSwizzle"_ustr)) {
    layout.prop(ptr, "mask", UI_ITEM_NONE, "", ICON_NONE);
  }
  else {
    layout.prop(ptr, "mode", UI_ITEM_NONE, "", ICON_NONE);
    layout.prop(ptr, "target_type", UI_ITEM_NONE, IFACE_("To"), ICON_NONE);
  }
  if (const char *error = validation_error(node)) {
    layout.label(IFACE_(error), ICON_ERROR);
  }
}

static void gather_search(GatherLinkSearchOpParams &params)
{
  const auto type = socket_type(params.other_socket());
  if (!type) {
    return;
  }
  const bool output = params.in_out() == SOCK_OUT;
  const UString id = params.node_type().idname;
  const bool append = id == "ShaderNodeAppend"_ustr;
  if (append && ((output && width(*type) == 1) || (!output && width(*type) == 4))) {
    return;
  }
  params.add_item(output ? IFACE_("Result") : IFACE_("Value"), [=](LinkSearchOpParams &p) {
    bNode &node = p.add_node(id);
    auto &data = node_storage(node);
    data.input_type = *type;
    if (append) {
      data.input_type_b = scalar(*type);
      if (output) {
        data.input_type = vector_type(*type, width(*type) - 1);
      }
    }
    else if (id == "ShaderNodeSwizzle"_ustr) {
      STRNCPY_UTF8(data.mask, "xyzw");
      data.mask[width(*type)] = '\0';
    }
    else if (output) {
      data.target_type = scalar(*type);
    }
    p.update_and_connect_available_socket(node, output ? "Result"_ustr : append ? "A"_ustr : "Value"_ustr);
  });
}

static const EnumPropertyItem types[] = {
    {Float, "FLOAT", 0, "Float", ""},
    {Vec2, "VEC2", 0, "Vector 2D", ""},
    {Vec3, "VEC3", 0, "Vector 3D", ""},
    {Vec4, "VEC4", 0, "Vector 4D", ""},
    {Int, "INT", 0, "Integer", ""},
    {IVec2, "IVEC2", 0, "Integer 2D", ""},
    {IVec3, "IVEC3", 0, "Integer 3D", ""},
    {IVec4, "IVEC4", 0, "Integer 4D", ""},
    {UInt, "UINT", 0, "Unsigned", ""},
    {UVec2, "UVEC2", 0, "Unsigned 2D", ""},
    {UVec3, "UVEC3", 0, "Unsigned 3D", ""},
    {UVec4, "UVEC4", 0, "Unsigned 4D", ""},
    {Bool, "BOOL", 0, "Boolean", ""},
    {BVec2, "BVEC2", 0, "Boolean 2D", ""},
    {BVec3, "BVEC3", 0, "Boolean 3D", ""},
    {BVec4, "BVEC4", 0, "Boolean 4D", ""},
    {Color, "COLOR", 0, "Color", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

static void node_rna(StructRNA *srna, const UString id)
{
  const bool swizzle = id == "ShaderNodeSwizzle"_ustr;
  RNA_def_node_enum(srna, "input_type", "Input Type", "", types,
                    NOD_storage_enum_accessors(input_type), swizzle ? Vec3 : Float);
  PropertyRNA *prop = RNA_def_property(srna, "error_message", PROP_STRING, PROP_NONE);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Error", "Input or operation validation error");
  RNA_def_property_string_funcs_runtime(prop, [](PointerRNA *ptr, PropertyRNA *) -> std::string {
    const char *error = validation_error(*static_cast<const bNode *>(ptr->data));
    return error ? error : "";
  }, nullptr, nullptr, nullptr, nullptr);
  if (swizzle) {
    prop = RNA_def_property(srna, "mask", PROP_STRING, PROP_NONE);
    RNA_def_property_string_funcs_runtime(
        prop,
        [](PointerRNA *ptr, PropertyRNA *) -> std::string {
          return node_storage(*static_cast<const bNode *>(ptr->data)).mask;
        },
        nullptr,
        [](PointerRNA *ptr, PropertyRNA *, const std::string &value) {
          auto &data = node_storage(*static_cast<bNode *>(ptr->data));
          STRNCPY_UTF8(data.mask, value.c_str());
        },
        nullptr, nullptr);
    RNA_def_property_ui_text(prop, "Mask", "One to four components from xyzw or rgba, 0 or 1");
    RNA_def_property_string_default(prop, "xyz");
    RNA_def_property_update_runtime(prop, rna_Node_socket_update);
    RNA_def_property_update_notifier(prop, NC_NODE | NA_EDITED);
  }
  else if (id == "ShaderNodeAppend"_ustr) {
    RNA_def_node_enum(srna, "input_type_b", "Input B Type", "", types,
                      NOD_storage_enum_accessors(input_type_b), Float);
  }
  else {
    static const EnumPropertyItem modes[] = {
        {Numeric, "NUMERIC", 0, "Numeric", "Convert component values"},
        {Bitcast, "BITCAST", 0, "Bitcast", "Reinterpret each 32-bit component"},
        {0, nullptr, 0, nullptr, nullptr},
    };
    static const EnumPropertyItem targets[] = {
        types[Float], types[Int], types[UInt], types[Bool], {0, nullptr, 0, nullptr, nullptr}};
    RNA_def_node_enum(srna, "mode", "Mode", "", modes, NOD_storage_enum_accessors(mode), Numeric);
    RNA_def_node_enum(srna, "target_type", "Target Type", "", targets,
                      NOD_storage_enum_accessors(target_type), Float);
  }
}

static void register_operation(bke::bNodeType &ntype, const UString id, const char *name,
                               const char *description)
{
  sh_node_type_base(&ntype, id);
  ntype.ui_name = name;
  ntype.ui_description = description;
  ntype.nclass = id == "ShaderNodeCast"_ustr ? NODE_CLASS_CONVERTER : NODE_CLASS_OP_VECTOR;
  ntype.declare = node_declare;
  ntype.initfunc = [](bNodeTree *, bNode *node) {
    auto *data = MEM_new<NodeShaderNumeric>(__func__);
    node->storage = data;
    if (node->is_type("ShaderNodeSwizzle"_ustr)) {
      data->input_type = Vec3;
    }
  };
  bke::node_type_storage(ntype, "NodeShaderNumeric", node_free_standard_storage,
                         node_copy_standard_storage);
  ntype.gpu_fn = gpu_operation;
  ntype.draw_buttons = draw;
  ntype.gather_link_search_ops = gather_search;
  ntype.add_ui_poll = object_filter_or_npr_eevee_shader_nodes_poll;
  bke::node_register_type(ntype);
  node_rna(ntype.rna_ext.srna, id);
}

}  // namespace blender::nodes::shader_numeric

namespace blender {

const char *nodes::shader_numeric_link_error(const bNodeLink &link)
{
  if (!shader_numeric::is_operation(*link.tonode)) {
    return nullptr;
  }
  if (!shader_numeric::socket_type(*link.fromsock)) {
    return TIP_("Expected a numeric scalar, vector or color");
  }
  if (const char *error = shader_numeric::validation_error(*link.tonode)) {
    return TIP_(error);
  }
  return nullptr;
}

void register_node_type_sh_numeric()
{
  static bke::bNodeType swizzle, append, cast;
  using nodes::shader_numeric::register_operation;
  register_operation(swizzle, "ShaderNodeSwizzle"_ustr, "Swizzle", "Select and reorder components");
  register_operation(append, "ShaderNodeAppend"_ustr, "Append", "Join components into a vector");
  register_operation(cast, "ShaderNodeCast"_ustr, "Cast", "Convert or reinterpret numeric values");
}

}  // namespace blender
