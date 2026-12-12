/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <array>

#include "BKE_anim_data.hh"
#include "BKE_node_runtime.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string.hh"
#include "DNA_anim_types.h"
#include "NOD_shader.h"
#include "NOD_shader_numeric.hh"
#include "NOD_socket.hh"
#include "NOD_sync_sockets.hh"

#include "node_shader_glsl_interface.hh"

namespace blender {
namespace glsl_interface {

struct Endpoint {
  bNode *node;
  bNodeSocket *socket;
  bool muted;
  int sort_id;
};

struct Migration {
  nodes::GLSLVectorPort port;
  float4 value = float4(0.0f);
  std::array<Vector<Endpoint>, 2> links;
  Vector<bNode *, 2> remove;
  /* The old socket on the public side of each adapter. A link inside a Closure can have
   * both endpoints replaced in the same operation. */
  std::array<Vector<bNodeSocket *, 1>, 2> exposed;
  std::array<bNodeSocket *, 2> target = {};
  std::array<bNodeSocket *, 2> external = {};
  bool passthrough = false;
  bool was_color = false;
};

static Vector<Endpoint> peers(bNodeSocket &socket)
{
  Vector<Endpoint> result;
  for (bNodeLink *link : socket.directly_linked_links()) {
    result.append({socket.is_input() ? link->fromnode : link->tonode,
                   socket.is_input() ? link->fromsock : link->tosock,
                   link->is_muted(),
                   link->multi_input_sort_id});
  }
  return result;
}

static float4 read_default(const bNodeSocket &socket, const bNodeSocket *w)
{
  if (socket.type == SOCK_RGBA) {
    return float4(socket.default_value_typed<bNodeSocketValueRGBA>()->value);
  }
  float4 value(socket.default_value_typed<bNodeSocketValueVector>()->value);
  if (w) {
    value.w = w->default_value_typed<bNodeSocketValueFloat>()->value;
  }
  return value;
}

static void write_default(bNodeSocket &socket, bNodeSocket *w, const float4 &value)
{
  if (socket.type == SOCK_RGBA) {
    copy_v4_v4(socket.default_value_typed<bNodeSocketValueRGBA>()->value, value);
  }
  else {
    copy_v4_v4(socket.default_value_typed<bNodeSocketValueVector>()->value, value);
  }
  if (w) {
    w->default_value_typed<bNodeSocketValueFloat>()->value = value.w;
  }
}

static bool animated(bNodeTree &tree, const bNode &node)
{
  const std::string prefix = "nodes[\"" + BLI_str_escape(node.name) + "\"].";
  bool found = false;
  BKE_fcurves_id_cb(&tree.id, [&](ID *, const FCurve *curve) {
    found |= curve->rna_path().startswith(prefix);
  });
  return found;
}

/* Only collapse an adapter if its operation and private connections are still intact. Links on
 * its public side can have changed in the meantime, and are read from the current graph. */
static void find_inverse(const bNode &owner, const bool native, Migration &change)
{
  auto &xyz = change.links[0];
  auto &w = change.links[1];
  const bool input = change.port.direction == SOCK_IN;
  const auto owned = [&](const Endpoint &end, const UString id) {
    return !end.muted && end.node->is_type(id) && !end.node->is_muted() &&
           static_cast<const NodeShaderNumeric *>(end.node->storage)->interface_owner ==
               owner.identifier;
  };
  const auto split = [&](const Endpoint &end, const char *mask) {
    if (!owned(end, "ShaderNodeSwizzle"_ustr)) {
      return false;
    }
    const auto &data = *static_cast<const NodeShaderNumeric *>(end.node->storage);
    return ELEM(data.input_type, nodes::shader_numeric::Vec4, nodes::shader_numeric::Color) &&
           STREQ(data.mask, mask);
  };
  if (xyz.is_empty()) {
    return;
  }
  bNode &first = *xyz.first().node;
  if (!native && input && xyz.size() == 1 && owned(xyz.first(), "ShaderNodeAppend"_ustr) &&
      first.output_socket(0).directly_linked_links().size() == 1 &&
      first.input_socket(0).type == SOCK_VECTOR &&
      first.input_socket(0).default_value_typed<bNodeSocketValueVector>()->dimensions == 3 &&
      first.input_socket(1).type == SOCK_FLOAT)
  {
    change.value = read_default(first.input_socket(0), &first.input_socket(1));
    change.exposed[0] = {&first.input_socket(0)};
    change.exposed[1] = {&first.input_socket(1)};
    xyz = peers(first.input_socket(0));
    w = peers(first.input_socket(1));
    change.remove.append(&first);
  }
  else if (native && !input && xyz.size() == 1 && w.size() == 1 &&
           owned(xyz.first(), "ShaderNodeAppend"_ustr) && !w.first().muted &&
           w.first().node == &first && xyz.first().socket == &first.input_socket(0) &&
           w.first().socket == &first.input_socket(1))
  {
    xyz = peers(first.output_socket(0));
    change.exposed[0] = {&first.output_socket(0)};
    change.exposed[1].clear();
    w.clear();
    change.remove.append(&first);
  }
  else if (native && input && xyz.size() == 1 && w.size() == 1 && split(xyz.first(), "xyz") &&
           split(w.first(), "w") && xyz.first().socket->directly_linked_links().size() == 1 &&
           w.first().socket->directly_linked_links().size() == 1)
  {
    bNode &second = *w.first().node;
    auto a = peers(first.input_socket(0));
    auto b = peers(second.input_socket(0));
    if (a.size() == 1 && b.size() == 1 && a.first().socket == b.first().socket &&
        a.first().muted == b.first().muted)
    {
      xyz = std::move(a);
      change.exposed[0] = {&first.input_socket(0), &second.input_socket(0)};
      change.exposed[1].clear();
      w.clear();
      change.remove.append(&first);
      change.remove.append(&second);
    }
  }
  else if (!native && !input) {
    std::array<Vector<Endpoint>, 2> consumers;
    for (const Endpoint &end : xyz) {
      const int i = split(end, "xyz") ? 0 : split(end, "w") ? 1 : -1;
      if (i < 0) {
        return;
      }
      consumers[i].extend(peers(end.node->output_socket(0)));
    }
    change.exposed[0].clear();
    for (const Endpoint &end : xyz) {
      change.exposed[split(end, "xyz") ? 0 : 1].append(&end.node->output_socket(0));
      change.remove.append(end.node);
    }
    change.links = std::move(consumers);
  }
}

static void connect(bNodeTree &tree, bNode &node, bNodeSocket &socket, const Endpoint &end)
{
  bNodeLink &link = socket.is_input() ?
                        bke::node_add_link(tree, *end.node, *end.socket, node, socket) :
                        bke::node_add_link(tree, node, socket, *end.node, *end.socket);
  SET_FLAG_FROM_TEST(link.flag, end.muted, NODE_LINK_MUTED);
  link.multi_input_sort_id = end.sort_id;
}

static void prepare_adapters(bNodeTree &tree, const bool native, Migration &change, int &row)
{
  using namespace nodes::shader_numeric;
  const auto &port = change.port;
  bNode &owner = *port.owner;
  const bool input = port.direction == SOCK_IN;
  const auto &sockets = change.target;
  if (input) {
    write_default(*sockets[0], native ? nullptr : sockets[1], change.value);
  }
  change.external = sockets;
  if (!change.remove.is_empty() || change.passthrough) {
    return;
  }
  if (change.links[0].is_empty() && change.links[1].is_empty()) {
    return;
  }
  const auto adapter = [&](const char *mask) -> bNode & {
    bNode &node = *bke::node_add_node(
        nullptr, tree, mask ? "ShaderNodeSwizzle"_ustr : "ShaderNodeAppend"_ustr);
    node.parent = owner.parent;
    node.location[0] = owner.location[0] + (input ? -220.0f : owner.width + 60.0f);
    node.location[1] = owner.location[1] - 205.0f * row++;
    node.flag &= ~NODE_SELECT;
    auto &data = *static_cast<NodeShaderNumeric *>(node.storage);
    data.interface_owner = owner.identifier;
    data.input_type = mask ? (change.was_color ? Color : Vec4) : Vec3;
    data.input_type_b = Float;
    if (mask) {
      STRNCPY(data.mask, mask);
    }
    nodes::update_node_declaration_and_sockets(tree, node);
    return node;
  };
  if (native == input) {
    bNode &append = adapter(nullptr);
    bNodeSocket *a = append.inputs.first(), *b = append.inputs.last();
    write_default(*a, b, change.value);
    if (input) {
      change.external = {a, b};
      bke::node_add_link(tree, append, *append.outputs.first(), owner, *sockets[0]);
    }
    else {
      bke::node_add_link(tree, owner, *sockets[0], append, *a);
      bke::node_add_link(tree, owner, *sockets[1], append, *b);
      change.external[0] = append.outputs.first();
    }
  }
  else {
    for (const int i : IndexRange(2)) {
      const auto &links = change.links[input ? 0 : i];
      if (links.is_empty()) {
        continue;
      }
      bNode &swizzle = adapter(i == 0 ? "xyz" : "w");
      if (input) {
        write_default(*swizzle.inputs.first(), nullptr, change.value);
        change.external[i] = swizzle.inputs.first();
        bke::node_add_link(tree, swizzle, *swizzle.outputs.first(), owner, *sockets[i]);
      }
      else {
        bke::node_add_link(tree, owner, *sockets[0], swizzle, *swizzle.inputs.first());
        change.external[i] = swizzle.outputs.first();
      }
    }
  }
}

}  // namespace glsl_interface

bool node_shader_glsl_function_set_interface(bNodeTree &tree,
                                             bNode &node,
                                             const int mode,
                                             std::string &error)
{
  using namespace glsl_interface;
  auto &storage = *static_cast<NodeShaderGLSLFunction *>(node.storage);
  if (storage.interface_mode == mode) {
    return true;
  }
  tree.ensure_topology_cache();
  Vector<nodes::GLSLVectorPort> ports;
  Vector<nodes::GLSLClosureLayout> zones;
  if (!nodes::glsl_interface_layout(tree, node, mode, ports, zones, error)) {
    return false;
  }
  if (!ports.is_empty() && animated(tree, node)) {
    error = "Cannot change the vec4 interface of '" + std::string(node.name) +
            "' while it has animation or drivers";
    return false;
  }
  /* Complete all fallible checks and snapshot external sockets before freeing any socket. */
  const bool native = mode == SHD_GLSL_FUNCTION_INTERFACE_NATIVE;
  Vector<Migration> changes;
  VectorSet<bNodeLink *> unlink;
  for (const auto &port : ports) {
    bNode &owner = *port.owner;
    if (&owner != &node && animated(tree, owner)) {
      error = "Cannot migrate animated Closure sockets on '" + std::string(owner.name) + "'";
      return false;
    }
    bNodeSocket *main = bke::node_find_socket(owner, port.direction, port.identifier);
    bNodeSocket *w = native ? bke::node_find_socket(owner, port.direction, port.w_identifier) :
                              nullptr;
    if (!main || !ELEM(main->type, SOCK_VECTOR, SOCK_RGBA) ||
        (native && (!w || w->type != SOCK_FLOAT)))
    {
      error = "Refresh the GLSL parameters before changing the vec4 interface";
      return false;
    }
    Migration change{port};
    change.was_color = main->type == SOCK_RGBA;
    if (port.direction == SOCK_IN) {
      change.value = read_default(*main, w);
    }
    for (bNodeSocket *socket : {main, w}) {
      if (!socket) {
        continue;
      }
      for (bNodeLink *link : socket->directly_linked_links()) {
        if (!(link->flag & NODE_LINK_VALID)) {
          error = "Resolve the invalid link on '" + std::string(socket->name) + "' first";
          return false;
        }
        unlink.add(link);
      }
      change.exposed[socket == w].append(socket);
      change.links[socket == w] = peers(*socket);
    }
    find_inverse(owner, native, change);
    for (const bNode *adapter : change.remove) {
      if (animated(tree, *adapter)) {
        error = "Cannot remove animated vec4 adapter '" + std::string(adapter->name) + "'";
        return false;
      }
    }
    changes.append(std::move(change));
  }
  /* Resolve both ends before the declaration refresh. In particular, never keep a pointer to
   * a deleted W socket or to a removed adapter as the destination of another migration. */
  using PortIndex = std::pair<int, int>;
  Map<bNodeSocket *, PortIndex> migrated;
  for (const int index : changes.index_range()) {
    for (const int lane : IndexRange(2)) {
      for (bNodeSocket *socket : changes[index].exposed[lane]) {
        migrated.add(socket, {index, lane});
      }
    }
  }
  struct InternalLink {
    PortIndex from, to;
    bool muted;
  };
  Vector<InternalLink> internal;
  for (const int index : changes.index_range()) {
    Migration &change = changes[index];
    for (const int lane : IndexRange(2)) {
      for (Endpoint &end : change.links[lane]) {
        if (const PortIndex *peer = migrated.lookup_ptr(end.socket)) {
          if (change.port.direction == SOCK_OUT) {
            internal.append({{index, lane}, *peer, end.muted});
          }
          end.socket = nullptr;
        }
      }
    }
  }
  /* An unmodified pass-through needs no split/pack pair in either layout. */
  for (const InternalLink &link : internal) {
    Migration &from = changes[link.from.first], &to = changes[link.to.first];
    if (link.from.second != 0 || link.to.second != 0 || !from.remove.is_empty() ||
        !to.remove.is_empty() || from.links[0].size() != 1 || to.links[0].size() != 1)
    {
      continue;
    }
    if (native && (from.links[1].size() != 1 || to.links[1].size() != 1 ||
                   !to.exposed[1].contains(from.exposed[1].first()->directly_linked_sockets().first()) ||
                   from.links[1].first().muted != link.muted))
    {
      continue;
    }
    from.passthrough = to.passthrough = true;
  }
  for (bNodeLink *link : unlink) {
    bke::node_remove_link(&tree, *link);
  }
  storage.interface_mode = mode;
  if (changes.is_empty()) {
    return true;
  }
  nodes::update_node_declaration_and_sockets(tree, node);
  for (const auto &zone : zones) {
    nodes::apply_closure_signature(tree, *zone.entry, *zone.exit, zone.signature, false);
  }
  tree.ensure_topology_cache();
  for (Migration &change : changes) {
    const auto &port = change.port;
    bNode &owner = *port.owner;
    for (const int lane : IndexRange(native ? 1 : 2)) {
      if (port.target_index >= 0) {
        const int i = port.target_index + lane;
        change.target[lane] = port.direction == SOCK_IN ? &owner.input_socket(i) :
                                                         &owner.output_socket(i);
      }
      else {
        change.target[lane] = bke::node_find_socket(
            owner, port.direction, lane == 0 ? port.identifier : port.w_identifier);
      }
    }
  }
  int input_row = 0, output_row = 0;
  for (Migration &change : changes) {
    for (bNode *adapter : change.remove) {
      bke::node_remove_node(nullptr, tree, *adapter, false, false);
    }
    prepare_adapters(tree, native, change, change.port.direction == SOCK_IN ? input_row : output_row);
  }
  tree.ensure_topology_cache();
  /* Cache owners before adding links invalidates the topology cache. */
  Map<bNodeSocket *, bNode *> owners;
  for (const Migration &change : changes) {
    for (bNodeSocket *socket : change.external) {
      if (socket) {
        owners.add(socket, &socket->owner_node());
      }
    }
  }
  for (const Migration &change : changes) {
    for (const int lane : IndexRange(2)) {
      const bool duplicate = !native && change.port.direction == SOCK_IN &&
                             change.remove.is_empty() && !change.passthrough;
      bNodeSocket *socket = change.external[lane];
      for (const Endpoint &end : change.links[duplicate ? 0 : lane]) {
        if (end.socket) {
          connect(tree, *owners.lookup(socket), *socket, end);
        }
      }
    }
  }
  for (const InternalLink &link : internal) {
    const Migration &from = changes[link.from.first], &to = changes[link.to.first];
    if (from.passthrough && link.from.second == 1) {
      continue;
    }
    const bool duplicate = !native && to.remove.is_empty();
    for (const int lane : IndexRange(duplicate ? 2 : 1)) {
      bNodeSocket *src = from.external[from.passthrough ? lane : link.from.second];
      bNodeSocket *dst = to.external[duplicate ? lane : link.to.second];
      connect(tree, *owners.lookup(src), *src, {owners.lookup(dst), dst, link.muted, 0});
    }
  }
  return true;
}

}  // namespace blender
