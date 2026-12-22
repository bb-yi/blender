/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Intermediate node graph for generating GLSL shaders.
 */

#include <cctype>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <variant>

#include "MEM_guardedalloc.h"

#include "DNA_node_types.h"

#include "BLI_assert.hh"
#include "BLI_ghash.hh"
#include "BLI_listbase.hh"
#include "BLI_memory_utils.hh"
#include "BLI_stack.hh"
#include "BLI_string.hh"
#include "BLI_utildefines.hh"

#include "BKE_image.hh"
#include "BKE_node.hh"
#include "BKE_node_runtime.hh"

#include "GPU_texture.hh"
#include "GPU_vertex_format.hh"

#include "gpu_material_library.hh"
#include "gpu_node_graph.hh"

namespace blender {

/* Node Link Functions */

static GPUInputConstantData gpu_input_constant_data_from_link(const GPUNodeLink *link,
                                                              const GPUType type)
{
  switch (type) {
    case GPU_FLOAT:
      return *std::get<const float *>(link->data);
    case GPU_VEC2:
      return float2(std::get<const float *>(link->data));
    case GPU_VEC3:
      return float3(std::get<const float *>(link->data));
    case GPU_VEC4:
      return float4(std::get<const float *>(link->data));
    case GPU_MAT3:
      return float3x3(std::get<const float *>(link->data));
    case GPU_MAT4:
      return float4x4(std::get<const float *>(link->data));
    case GPU_INT:
      return *std::get<const int *>(link->data);
    case GPU_INT2:
      return int2(std::get<const int *>(link->data));
    case GPU_INT3:
      return int3(std::get<const int *>(link->data));
    case GPU_INT4:
      return int4(std::get<const int *>(link->data));
    case GPU_UINT:
      return *std::get<const uint32_t *>(link->data);
    case GPU_UINT2:
      return uint2(std::get<const uint32_t *>(link->data));
    case GPU_UINT3:
      return uint3(std::get<const uint32_t *>(link->data));
    case GPU_UINT4:
      return uint4(std::get<const uint32_t *>(link->data));
    case GPU_BOOL:
      return *std::get<const bool *>(link->data);
    default:
      break;
  }

  BLI_assert_unreachable();
  return {};
}

Span<float> gpu_constant_to_float_span(const GPUInputConstantData &data, const GPUType type)
{
  switch (type) {
    case GPU_FLOAT:
      return Span<float>(&std::get<float>(data), 1);
    case GPU_VEC2: {
      const float2 &value = std::get<float2>(data);
      return Span<float>(&value.x, 2);
    }
    case GPU_VEC3: {
      const float3 &value = std::get<float3>(data);
      return Span<float>(&value.x, 3);
    }
    case GPU_VEC4: {
      const float4 &value = std::get<float4>(data);
      return Span<float>(&value.x, 4);
    }
    case GPU_MAT3:
      return Span<float>(std::get<float3x3>(data).base_ptr(), 9);
    case GPU_MAT4:
      return Span<float>(std::get<float4x4>(data).base_ptr(), 16);
    default:
      break;
  }

  BLI_assert_unreachable();
  return {};
}

Span<int> gpu_constant_to_int_span(const GPUInputConstantData &data, const GPUType type)
{
  switch (type) {
    case GPU_INT:
      return Span<int>(&std::get<int>(data), 1);
    case GPU_INT2: {
      const int2 &value = std::get<int2>(data);
      return Span<int>(&value.x, 2);
    }
    case GPU_INT3: {
      const int3 &value = std::get<int3>(data);
      return Span<int>(&value.x, 3);
    }
    case GPU_INT4: {
      const int4 &value = std::get<int4>(data);
      return Span<int>(&value.x, 4);
    }
    default:
      break;
  }

  BLI_assert_unreachable();
  return {};
}

Span<uint32_t> gpu_constant_to_uint_span(const GPUInputConstantData &data, const GPUType type)
{
  switch (type) {
    case GPU_UINT:
      return Span<uint32_t>(&std::get<uint32_t>(data), 1);
    case GPU_UINT2: {
      const uint2 &value = std::get<uint2>(data);
      return Span<uint32_t>(&value.x, 2);
    }
    case GPU_UINT3: {
      const uint3 &value = std::get<uint3>(data);
      return Span<uint32_t>(&value.x, 3);
    }
    case GPU_UINT4: {
      const uint4 &value = std::get<uint4>(data);
      return Span<uint32_t>(&value.x, 4);
    }
    default:
      break;
  }

  BLI_assert_unreachable();
  return {};
}

bool gpu_constant_to_bool(const GPUInputConstantData &data)
{
  return std::get<bool>(data);
}

static GPUNodeLink *gpu_node_link_create()
{
  GPUNodeLink *link = MEM_new<GPUNodeLink>("GPUNodeLink");
  link->users++;

  return link;
}

static void gpu_node_link_free(GPUNodeLink *link)
{
  link->users--;

  if (link->users < 0) {
    fprintf(stderr, "gpu_node_link_free: negative refcount\n");
  }

  if (link->users == 0) {
    if (link->link_type == GPU_NODE_LINK_OUTPUT && link->output) {
      link->output->link = nullptr;
    }
    if (link->link_type == GPU_NODE_LINK_FUNCTION_CALL && link->function_call) {
      MEM_delete(link->function_call);
    }
    MEM_delete(link);
  }
}

void gpu_node_link_discard(GPUNodeLink *link)
{
  if (link == nullptr) {
    return;
  }
  BLI_assert(link->users == 1);
  gpu_node_link_free(link);
}

/* Node Functions */

static GPUNode *gpu_node_create(StringRefNull name, const bool use_static_function = true)
{
  GPUNode *node = MEM_new_zeroed<GPUNode>("GPUNode");

  BLI_strncpy(node->name, name.c_str(), sizeof(node->name));
  node->dependency_name[0] = '\0';
  node->use_static_function = use_static_function;
  node->zone_index = -1;
  node->is_zone_end = false;
  node->skip_call = false;

  return node;
}

static void gpu_node_free(GPUNode *node);

static bool gpu_material_texture_state_is_valid(const GPUMaterialTexture &tex)
{
  const int data_source_count = (tex.ima != nullptr) + (tex.colorband != nullptr) +
                                (tex.sky != nullptr);
  if (data_source_count != 1) {
    return false;
  }
  if (tex.sampler_name[0] == '\0') {
    return false;
  }
  if (tex.use_3d_lut_strip) {
    return tex.ima != nullptr && tex.colorband == nullptr && tex.sky == nullptr &&
           tex.tiled_mapping_name[0] == '\0' && tex.lut_3d_width > 0 &&
           tex.lut_3d_height > 0 && tex.lut_3d_depth > 0;
  }
  return tex.lut_3d_width == 0 && tex.lut_3d_height == 0 && tex.lut_3d_depth == 0;
}

static void gpu_node_input_link(GPUNode *node, GPUNodeLink *link, const GPUType type)
{
  GPUInput *input;
  GPUNode *outnode;
  const char *name;

  if (link->link_type == GPU_NODE_LINK_OUTPUT) {
    outnode = link->output->node;
    name = outnode->name;
    input = outnode->inputs.first();

    if (STR_ELEM(name,
                 "set_value",
                 "set_int",
                 "set_uint",
                 "set_uint2",
                 "set_uint3",
                 "set_uint4",
                 "set_vec2",
                 "set_rgb",
                 "set_rgba") &&
        (input->type == type))
    {
      input = MEM_dupalloc(outnode->inputs.first());

      switch (input->source) {
        case GPU_SOURCE_ATTR:
          input->attr->users++;
          break;
        case GPU_SOURCE_UNIFORM_ATTR:
          input->uniform_attr->users++;
          break;
        case GPU_SOURCE_LAYER_ATTR:
          input->layer_attr->users++;
          break;
        case GPU_SOURCE_TEX:
          input->texture->users++;
          break;
        case GPU_SOURCE_TEX_TILED_MAPPING:
          /* Already handled by GPU_SOURCE_TEX. */
          break;
        case GPU_SOURCE_FUNCTION_CALL:
          if (input->function_call) {
            input->function_call = BLI_strdup(input->function_call);
          }
          break;
        default:
          break;
      }

      if (input->link) {
        input->link->users++;
      }

      BLI_addtail(&node->inputs, input);
      return;
    }
  }

  input = MEM_new<GPUInput>("GPUInput");
  input->node = node;
  input->type = type;

  switch (link->link_type) {
    case GPU_NODE_LINK_OUTPUT:
      input->source = GPU_SOURCE_OUTPUT;
      input->link = link;
      link->users++;
      break;
    case GPU_NODE_LINK_IMAGE:
    case GPU_NODE_LINK_IMAGE_TILED:
    case GPU_NODE_LINK_IMAGE_SKY:
    case GPU_NODE_LINK_COLORBAND:
      input->source = GPU_SOURCE_TEX;
      input->texture = link->texture;
      break;
    case GPU_NODE_LINK_IMAGE_TILED_MAPPING:
      input->source = GPU_SOURCE_TEX_TILED_MAPPING;
      input->texture = link->texture;
      break;
    case GPU_NODE_LINK_ATTR:
      input->source = GPU_SOURCE_ATTR;
      input->attr = link->attr;
      /* Fail-safe handling if the same attribute is used with different data-types for
       * some reason (only really makes sense with float/vec2/vec3/vec4 though). This
       * can happen if mixing the generic Attribute node with specialized ones. */
      if (input->attr->gputype == GPU_NONE ||
          gpu_type_element_count(input->attr->gputype) < gpu_type_element_count(type))
      {
        input->attr->gputype = type;
      }
      break;
    case GPU_NODE_LINK_UNIFORM_ATTR:
      input->source = GPU_SOURCE_UNIFORM_ATTR;
      input->uniform_attr = link->uniform_attr;
      break;
    case GPU_NODE_LINK_LAYER_ATTR:
      input->source = GPU_SOURCE_LAYER_ATTR;
      input->layer_attr = link->layer_attr;
      break;
    case GPU_NODE_LINK_KERNEL_GLOBALS:
      input->source = GPU_SOURCE_KERNEL_GLOBALS;
      break;
    case GPU_NODE_LINK_SHADING_DATA:
      input->source = GPU_SOURCE_SHADING_DATA;
      break;
    case GPU_NODE_LINK_CONSTANT:
      input->source = ELEM(type, GPU_CLOSURE, GPU_TEX_HANDLE) ? GPU_SOURCE_STRUCT :
                                                                GPU_SOURCE_CONSTANT;
      break;
    case GPU_NODE_LINK_UNIFORM:
      input->source = GPU_SOURCE_UNIFORM;
      input->uniform_source_index = link->uniform_source_index;
      break;
    case GPU_NODE_LINK_DIFFERENTIATE_FLOAT_FN:
      input->source = GPU_SOURCE_FUNCTION_CALL;
      input->function_call = BLI_sprintfN("dF_branch_incomplete(%s(kg, sd), %g, $OUT)",
                                          link->differentiate_float.function_name,
                                          link->differentiate_float.filter_width);
      break;
    case GPU_NODE_LINK_FUNCTION_CALL:
      input->source = GPU_SOURCE_FUNCTION_CALL;
      input->function_call = BLI_strdup(link->function_call);
      break;
    default:
      break;
  }

  if (ELEM(input->source, GPU_SOURCE_CONSTANT, GPU_SOURCE_UNIFORM)) {
    input->constant_data = gpu_input_constant_data_from_link(link, type);
  }

  if (link->link_type != GPU_NODE_LINK_OUTPUT) {
    if (link->link_type == GPU_NODE_LINK_FUNCTION_CALL && link->function_call) {
      MEM_delete(link->function_call);
    }
    MEM_delete(link);
  }
  BLI_addtail(&node->inputs, input);
}

GPUNodeLink *GPU_shading_data()
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_SHADING_DATA;
  return link;
}

GPUNodeLink *GPU_kernel_globals()
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_KERNEL_GLOBALS;
  return link;
}

GPUNodeLink *GPU_constant(const float *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_CONSTANT;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_uniform(const float *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_UNIFORM;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_constant(const int *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_CONSTANT;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_uniform(const int *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_UNIFORM;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_constant(const uint32_t *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_CONSTANT;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_uniform(const uint32_t *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_UNIFORM;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_constant(const bool *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_CONSTANT;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_uniform(const bool *num)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_UNIFORM;
  link->data = num;
  return link;
}

GPUNodeLink *GPU_constant(const GPUNodeStack &stack)
{
  return std::visit(
      [](const auto &value) -> GPUNodeLink * {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          /* Use fallback for sockets with no constant representation. */
          static const float4 dummy(0.0f);
          return GPU_constant(dummy);
        }
        else if constexpr (std::is_arithmetic_v<T>) {
          return GPU_constant(&value);
        }
        else if constexpr (is_same_any_v<T, float3x3, float4x4>) {
          return GPU_constant(value.base_ptr());
        }
        else {
          return GPU_constant(value);
        }
      },
      stack.value);
}

GPUNodeLink *GPU_uniform(const GPUNodeStack &stack)
{
  return std::visit(
      [](const auto &value) -> GPUNodeLink * {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          /* Use fallback for sockets with no constant representation. */
          static const float4 dummy(0.0f);
          return GPU_uniform(dummy);
        }
        else if constexpr (std::is_arithmetic_v<T>) {
          return GPU_uniform(&value);
        }
        else if constexpr (is_same_any_v<T, float3x3, float4x4>) {
          return GPU_uniform(value.base_ptr());
        }
        else {
          return GPU_uniform(value);
        }
      },
      stack.value);
}

GPUNodeLink *GPU_uniform_from_socket(GPUMaterial *material,
                                    const bNodeSocket *socket,
                                    const float *num)
{
  GPUNodeLink *link = GPU_uniform(num);
  link->uniform_source_index = GPU_material_uniform_source_register(material, socket);
  return link;
}

GPUNodeLink *GPU_uniform_from_socket(GPUMaterial *material,
                                    const bNodeSocket *socket,
                                    const GPUNodeStack &stack)
{
  GPUNodeLink *link = GPU_uniform(stack);
  link->uniform_source_index = GPU_material_uniform_source_register(material, socket);
  return link;
}

const char *GPU_material_set_function(GPUType type)
{
  switch (type) {
    case GPU_FLOAT:
      return "set_value";
    case GPU_INT:
      return "set_int";
    case GPU_INT2:
      return "set_int2";
    case GPU_INT3:
      return "set_int3";
    case GPU_INT4:
      return "set_int4";
    case GPU_UINT:
      return "set_uint";
    case GPU_UINT2:
      return "set_uint2";
    case GPU_UINT3:
      return "set_uint3";
    case GPU_UINT4:
      return "set_uint4";
    case GPU_BOOL:
      return "set_bool";
    case GPU_VEC2:
      return "set_vec2";
    case GPU_VEC3:
      return "set_rgb";
    case GPU_VEC4:
      return "set_rgba";
    case GPU_MAT4:
      return "set_float4x4";
    default:
      return nullptr;
  }
}

/**
 * Link stack uniform buffer.
 * This is called for the input/output sockets that are not connected.
 */
static GPUNodeLink *gpu_uniformbuffer_link(GPUMaterial *mat,
                                           const bNode *node,
                                           GPUNodeStack *stack,
                                           const int index,
                                           const eNodeSocketInOut in_out)
{
  bNodeSocket *socket;

  if (in_out == SOCK_IN) {
    socket = static_cast<bNodeSocket *>(BLI_findlink(&node->inputs, index));
  }
  else {
    socket = static_cast<bNodeSocket *>(BLI_findlink(&node->outputs, index));
  }

  BLI_assert(socket != nullptr);
  BLI_assert(socket->in_out == in_out);

  if (socket->flag & SOCK_HIDE_VALUE) {
    return nullptr;
  }

  if (!ELEM(socket->type, SOCK_BOOLEAN, SOCK_INT, SOCK_FLOAT, SOCK_INT_VECTOR, SOCK_VECTOR, SOCK_RGBA)) {
    return nullptr;
  }

  GPUNodeLink *link = GPU_uniform(*stack);
  link->uniform_source_index = GPU_material_uniform_source_register(mat, socket);

  if (in_out == SOCK_IN) {
    GPU_link(mat, GPU_material_set_function(stack->type), link, &stack->link);
  }

  return link;
}

static bool gpu_node_input_socket(
    GPUMaterial *material, const bNode *bnode, GPUNode *node, GPUNodeStack *sock, const int index)
{
  if (sock->link) {
    gpu_node_input_link(node, sock->link, sock->type);
    return true;
  }
  else if (ELEM(sock->type, GPU_TEX1D_ARRAY, GPU_TEX2D, GPU_TEX2D_ARRAY, GPU_TEX3D, GPU_TEXCUBE)) {
    BLI_assert_msg(0, "Sampler GPU socket requires a texture link");
    return false;
  }
  else if ((material != nullptr) &&
           (gpu_uniformbuffer_link(material, bnode, sock, index, SOCK_IN) != nullptr))
  {
    gpu_node_input_link(node, sock->link, sock->type);
    return true;
  }
  else {
    gpu_node_input_link(node, GPU_constant(*sock), sock->type);
    return true;
  }
}

static void gpu_node_output(GPUNode *node, const GPUType type, GPUNodeLink **link)
{
  GPUOutput *output = MEM_new_zeroed<GPUOutput>("GPUOutput");

  output->type = type;
  output->node = node;

  if (link) {
    *link = output->link = gpu_node_link_create();
    output->link->link_type = GPU_NODE_LINK_OUTPUT;
    output->link->output = output;

    /* NOTE: the caller owns the reference to the link, GPUOutput
     * merely points to it, and if the node is destroyed it will
     * set that pointer to nullptr */
  }

  BLI_addtail(&node->outputs, output);
}

/* Uniform Attribute Functions */

static int uniform_attr_sort_cmp(const void *a, const void *b)
{
  const GPUUniformAttr *attr_a = static_cast<const GPUUniformAttr *>(a),
                       *attr_b = static_cast<const GPUUniformAttr *>(b);

  int cmps = strcmp(attr_a->name, attr_b->name);
  if (cmps != 0) {
    return cmps > 0 ? 1 : 0;
  }

  return (attr_a->use_dupli && !attr_b->use_dupli);
}

static uint uniform_attr_list_hash(const void *key)
{
  const GPUUniformAttrList *attrs = static_cast<const GPUUniformAttrList *>(key);
  return attrs->hash_code;
}

static bool uniform_attr_list_cmp(const void *a, const void *b)
{
  const GPUUniformAttrList *set_a = static_cast<const GPUUniformAttrList *>(a),
                           *set_b = static_cast<const GPUUniformAttrList *>(b);

  if (set_a->hash_code != set_b->hash_code || set_a->count != set_b->count) {
    return true;
  }

  GPUUniformAttr *attr_a = set_a->list.first(), *attr_b = set_b->list.first();

  for (; attr_a && attr_b; attr_a = attr_a->next, attr_b = attr_b->next) {
    if (!STREQ(attr_a->name, attr_b->name) || attr_a->use_dupli != attr_b->use_dupli) {
      return true;
    }
  }

  return attr_a || attr_b;
}

GHash *GPU_uniform_attr_list_hash_new(const char *info)
{
  return BLI_ghash_new(uniform_attr_list_hash, uniform_attr_list_cmp, info);
}

void GPU_uniform_attr_list_copy(GPUUniformAttrList *dest, const GPUUniformAttrList *src)
{
  dest->count = src->count;
  dest->hash_code = src->hash_code;
  BLI_duplicatelist(&dest->list, &src->list);
}

void GPU_uniform_attr_list_free(GPUUniformAttrList *set)
{
  set->count = 0;
  set->hash_code = 0;
  set->list.free_no_destruct();
}

void gpu_node_graph_finalize_uniform_attrs(GPUNodeGraph *graph)
{
  GPUUniformAttrList *attrs = &graph->uniform_attrs;
  BLI_assert(attrs->count == attrs->list.count());

  /* Sort the attributes by name to ensure a stable order. */
  BLI_listbase_sort(&attrs->list, uniform_attr_sort_cmp);

  /* Compute the indices and the hash code. */
  int next_id = 0;
  attrs->hash_code = 0;

  for (GPUUniformAttr &attr : attrs->list) {
    attr.id = next_id++;
    attrs->hash_code ^= BLI_ghashutil_uinthash(attr.hash_code + (1 << (attr.id + 1)));
  }
}

/* Attributes and Textures */

static char attr_prefix_get(const GPUMaterialAttribute *attr)
{
  if (attr->is_default_color) {
    return 'c';
  }
  if (attr->is_hair_length) {
    return 'l';
  }
  if (attr->is_hair_intercept) {
    return 'i';
  }
  switch (attr->type) {
    case CD_TANGENT:
      return 't';
    case CD_AUTO_FROM_NAME:
      return 'a';
    default:
      BLI_assert_msg(0, "GPUVertAttr Prefix type not found : This should not happen!");
      return '\0';
  }
}

static void attr_input_name(GPUMaterialAttribute *attr)
{
  /* NOTE: Replicate changes to mesh_render_data_create() in draw_cache_impl_mesh.cc */
  if (attr->type == CD_ORCO) {
    /* OPTI: orco is computed from local positions, but only if no modifier is present. */
    STRNCPY(attr->input_name, "orco");
  }
  else {
    attr->input_name[0] = attr_prefix_get(attr);
    attr->input_name[1] = '\0';
    if (attr->name[0] != '\0') {
      /* XXX FIXME: see notes in mesh_render_data_create() */
      GPU_vertformat_safe_attr_name(attr->name, &attr->input_name[1], GPU_MAX_SAFE_ATTR_NAME);
    }
  }
}

/** Add a new varying attribute of given type and name. Returns nullptr if out of slots. */
static GPUMaterialAttribute *gpu_node_graph_add_attribute(GPUNodeGraph *graph,
                                                          eCustomDataType type,
                                                          const char *name,
                                                          const bool is_default_color,
                                                          const bool is_hair_length,
                                                          const bool is_hair_intercept)
{
  /* Find existing attribute. */
  int num_attributes = 0;
  GPUMaterialAttribute *attr = graph->attributes.first();
  for (; attr; attr = attr->next) {
    if (attr->type == type && STREQ(attr->name, name) &&
        attr->is_default_color == is_default_color && attr->is_hair_length == is_hair_length &&
        attr->is_hair_intercept == is_hair_intercept)
    {
      break;
    }
    num_attributes++;
  }

  /* Add new requested attribute if it's within GPU limits. */
  if (attr == nullptr && num_attributes < GPU_MAX_ATTR) {
    attr = MEM_new_zeroed<GPUMaterialAttribute>(__func__);
    attr->is_default_color = is_default_color;
    attr->is_hair_length = is_hair_length;
    attr->is_hair_intercept = is_hair_intercept;
    attr->type = type;
    STRNCPY(attr->name, name);
    attr_input_name(attr);
    attr->id = num_attributes;
    BLI_addtail(&graph->attributes, attr);
  }

  if (attr != nullptr) {
    attr->users++;
  }

  return attr;
}

bool gpu_node_graph_capture_attributes(GPUNodeGraph &graph,
                                       Span<const GPUMaterialAttribute *> attributes)
{
  for (const int i : attributes.index_range()) {
    const GPUMaterialAttribute &src = *attributes[i];
    GPUMaterialAttribute *dst = gpu_node_graph_add_attribute(
        &graph, eCustomDataType(src.type), src.name, src.is_default_color, false, false);
    if (!dst) {
      return false;
    }
    dst->surface_layer = i + 1;
    dst->gputype = src.gputype;
  }
  return true;
}

/** Add a new uniform attribute of given type and name. Returns nullptr if out of slots. */
static GPUUniformAttr *gpu_node_graph_add_uniform_attribute(GPUNodeGraph *graph,
                                                            const char *name,
                                                            bool use_dupli)
{
  /* Find existing attribute. */
  GPUUniformAttrList *attrs = &graph->uniform_attrs;
  GPUUniformAttr *attr = attrs->list.first();

  for (; attr; attr = attr->next) {
    if (STREQ(attr->name, name) && attr->use_dupli == use_dupli) {
      break;
    }
  }

  if (attr == nullptr) {
    attr = MEM_new_zeroed<GPUUniformAttr>(__func__);
    STRNCPY(attr->name, name);
    attr->use_dupli = use_dupli;
    attr->hash_code = BLI_ghashutil_strhash_p(attr->name) << 1 | (attr->use_dupli ? 0 : 1);
    attr->id = -1;
    BLI_addtail(&attrs->list, attr);
    attrs->count++;
  }

  if (attr != nullptr) {
    attr->users++;
  }

  return attr;
}

/** Add a new uniform attribute of given type and name. Returns nullptr if out of slots. */
static GPULayerAttr *gpu_node_graph_add_layer_attribute(GPUNodeGraph *graph, const char *name)
{
  /* Find existing attribute. */
  ListBaseT<GPULayerAttr> *attrs = &graph->layer_attrs;
  GPULayerAttr *attr = attrs->first();

  for (; attr; attr = attr->next) {
    if (STREQ(attr->name, name)) {
      break;
    }
  }

  /* Add new requested attribute to the list. */
  if (attr == nullptr) {
    attr = MEM_new_zeroed<GPULayerAttr>(__func__);
    STRNCPY(attr->name, name);
    attr->hash_code = BLI_ghashutil_strhash_p(attr->name);
    BLI_addtail(attrs, attr);
  }

  if (attr != nullptr) {
    attr->users++;
  }

  return attr;
}

static bool gpu_image_user_match(const GPUMaterialTexture *tex, const ImageUser *iuser)
{
  const bool iuser_available = iuser != nullptr;
  if (tex->iuser_available != iuser_available) {
    return false;
  }

  return (tex->iuser_available) ? BKE_image_user_match(tex->iuser, *iuser) : true;
}

static GPUMaterialTexture *gpu_node_graph_add_texture(GPUNodeGraph *graph,
                                                      Image *ima,
                                                      ImageUser *iuser,
                                                      gpu::Texture **colorband,
                                                      gpu::Texture **sky,
                                                      bool is_tiled,
                                                      bool use_3d_lut_strip,
                                                      int lut_3d_width,
                                                      int lut_3d_height,
                                                      int lut_3d_depth,
                                                      GPUSamplerState sampler_state,
                                                      bool use_cube_strip = false,
                                                      const GPUVolumeOptions &options = {})
{
  if (!use_3d_lut_strip) {
    lut_3d_width = 0;
    lut_3d_height = 0;
    lut_3d_depth = 0;
  }
  const int data_source_count = (ima != nullptr) + (colorband != nullptr) + (sky != nullptr);
  BLI_assert(data_source_count == 1);
  BLI_assert(!use_3d_lut_strip || (ima != nullptr && colorband == nullptr && sky == nullptr &&
                                   !is_tiled && lut_3d_width > 0 && lut_3d_height > 0 &&
                                   lut_3d_depth > 0));

  /* Find existing texture. */
  int num_textures = 0;
  GPUMaterialTexture *tex = graph->textures.first();
  for (; tex; tex = tex->next) {
    if (tex->ima == ima && tex->colorband == colorband && tex->sky == sky &&
        tex->use_3d_lut_strip == use_3d_lut_strip && tex->use_cube_strip == use_cube_strip &&
        tex->lut_3d_width == lut_3d_width && tex->lut_3d_height == lut_3d_height &&
        tex->lut_3d_depth == lut_3d_depth &&
        tex->volume_options == options &&
        tex->sampler_state == sampler_state && gpu_image_user_match(tex, iuser))
    {
      break;
    }
    num_textures++;
  }

  /* Add new requested texture. */
  if (tex == nullptr) {
    tex = MEM_new<GPUMaterialTexture>(__func__);
    tex->ima = ima;
    if (iuser != nullptr) {
      tex->iuser = *iuser;
      tex->iuser_available = true;
    }
    tex->colorband = colorband;
    tex->sky = sky;
    tex->use_3d_lut_strip = use_3d_lut_strip;
    tex->use_cube_strip = use_cube_strip;
    tex->lut_3d_width = lut_3d_width;
    tex->lut_3d_height = lut_3d_height;
    tex->lut_3d_depth = lut_3d_depth;
    tex->volume_options = options;
    tex->sampler_state = sampler_state;
    SNPRINTF(tex->sampler_name, "samp%d", num_textures);
    if (is_tiled) {
      SNPRINTF(tex->tiled_mapping_name, "tsamp%d", num_textures);
    }
    BLI_assert(gpu_material_texture_state_is_valid(*tex));
    BLI_addtail(&graph->textures, tex);
  }
  else {
    BLI_assert(gpu_material_texture_state_is_valid(*tex));
  }

  tex->users++;

  return tex;
}

/* Creating Inputs */

GPUNodeLink *GPU_attribute(GPUMaterial *mat, const eCustomDataType type, const char *name)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUMaterialAttribute *attr = gpu_node_graph_add_attribute(
      graph, type, name, false, false, false);

  if (type == CD_ORCO) {
    /* OPTI: orco might be computed from local positions and needs object information. */
    GPU_material_flag_set(mat, GPU_MATFLAG_OBJECT_INFO);
  }

  /* Dummy fallback if out of slots. */
  if (attr == nullptr) {
    static const float zero_data[GPU_MAX_CONSTANT_DATA] = {0.0f};
    return GPU_constant(zero_data);
  }

  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_ATTR;
  link->attr = attr;
  return link;
}

GPUNodeLink *GPU_attribute_default_color(GPUMaterial *mat)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUMaterialAttribute *attr = gpu_node_graph_add_attribute(
      graph, CD_AUTO_FROM_NAME, "", true, false, false);
  if (attr == nullptr) {
    static const float zero_data[GPU_MAX_CONSTANT_DATA] = {0.0f};
    return GPU_constant(zero_data);
  }
  attr->is_default_color = true;
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_ATTR;
  link->attr = attr;
  return link;
}

GPUNodeLink *GPU_attribute_hair_length(GPUMaterial *mat)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUMaterialAttribute *attr = gpu_node_graph_add_attribute(
      graph, CD_AUTO_FROM_NAME, "", false, true, false);
  if (attr == nullptr) {
    static const float zero_data[GPU_MAX_CONSTANT_DATA] = {0.0f};
    return GPU_constant(zero_data);
  }
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_ATTR;
  link->attr = attr;
  return link;
}

GPUNodeLink *GPU_attribute_hair_intercept(GPUMaterial *mat)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUMaterialAttribute *attr = gpu_node_graph_add_attribute(
      graph, CD_AUTO_FROM_NAME, "", false, false, true);
  if (attr == nullptr) {
    static const float zero_data[GPU_MAX_CONSTANT_DATA] = {0.0f};
    return GPU_constant(zero_data);
  }
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_ATTR;
  link->attr = attr;
  return link;
}

GPUNodeLink *GPU_attribute_with_default(GPUMaterial *mat,
                                        const eCustomDataType type,
                                        const char *name,
                                        GPUDefaultValue default_value)
{
  GPUNodeLink *link = GPU_attribute(mat, type, name);
  if (link->link_type == GPU_NODE_LINK_ATTR) {
    link->attr->default_value = default_value;
  }
  return link;
}

GPUNodeLink *GPU_uniform_attribute(GPUMaterial *mat,
                                   const char *name,
                                   bool use_dupli,
                                   uint32_t *r_hash)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUUniformAttr *attr = gpu_node_graph_add_uniform_attribute(graph, name, use_dupli);

  /* Dummy fallback if out of slots. */
  if (attr == nullptr) {
    *r_hash = 0;
    static const float zero_data[GPU_MAX_CONSTANT_DATA] = {0.0f};
    return GPU_constant(zero_data);
  }
  *r_hash = attr->hash_code;

  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_UNIFORM_ATTR;
  link->uniform_attr = attr;
  return link;
}

GPUNodeLink *GPU_layer_attribute(GPUMaterial *mat, const char *name)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPULayerAttr *attr = gpu_node_graph_add_layer_attribute(graph, name);

  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_LAYER_ATTR;
  link->layer_attr = attr;
  return link;
}

GPUNodeLink *GPU_function_call(StringRefNull function_call)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_FUNCTION_CALL;
  link->function_call = BLI_strdup(function_call.c_str());
  return link;
}

GPUNodeLink *GPU_differentiate_float_function(const char *function_name, const float filter_width)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_DIFFERENTIATE_FLOAT_FN;
  link->differentiate_float.function_name = function_name;
  link->differentiate_float.filter_width = filter_width;
  return link;
}

GPUNodeLink *GPU_image(GPUMaterial *mat,
                       Image *ima,
                       ImageUser *iuser,
                       GPUSamplerState sampler_state)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_IMAGE;
  link->texture = gpu_node_graph_add_texture(
      graph, ima, iuser, nullptr, nullptr, false, false, 0, 0, 0, sampler_state);
  return link;
}

GPUNodeLink *GPU_image_cube_strip(GPUMaterial *mat,
                                  Image *ima,
                                  ImageUser *iuser,
                                  GPUSamplerState sampler_state)
{
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_IMAGE;
  link->texture = gpu_node_graph_add_texture(gpu_material_node_graph(mat),
                                             ima,
                                             iuser,
                                             nullptr,
                                             nullptr,
                                             false,
                                             false,
                                             0,
                                             0,
                                             0,
                                             sampler_state,
                                             true);
  return link;
}

GPUNodeLink *GPU_image_3d_lut_strip(GPUMaterial *mat,
                                    Image *ima,
                                    ImageUser *iuser,
                                    const int width,
                                    const int height,
                                    const int depth,
                                    GPUSamplerState sampler_state,
                                    const GPUVolumeOptions &options)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_IMAGE;
  link->texture = gpu_node_graph_add_texture(
      graph, ima, iuser, nullptr, nullptr, false, true, width, height, depth, sampler_state, false, options);
  return link;
}

GPUNodeLink *GPU_image_sky(GPUMaterial *mat,
                           int width,
                           int height,
                           const float *pixels,
                           float *layer,
                           GPUSamplerState sampler_state)
{
  gpu::Texture **sky = gpu_material_sky_texture_layer_set(mat, width, height, pixels, layer);

  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_IMAGE_SKY;
  link->texture = gpu_node_graph_add_texture(
      graph, nullptr, nullptr, nullptr, sky, false, false, 0, 0, 0, sampler_state);
  return link;
}

void GPU_image_tiled(GPUMaterial *mat,
                     Image *ima,
                     ImageUser *iuser,
                     GPUSamplerState sampler_state,
                     GPUNodeLink **r_image_tiled_link,
                     GPUNodeLink **r_image_tiled_mapping_link)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUMaterialTexture *texture = gpu_node_graph_add_texture(
      graph, ima, iuser, nullptr, nullptr, true, false, 0, 0, 0, sampler_state);

  (*r_image_tiled_link) = gpu_node_link_create();
  (*r_image_tiled_link)->link_type = GPU_NODE_LINK_IMAGE_TILED;
  (*r_image_tiled_link)->texture = texture;

  (*r_image_tiled_mapping_link) = gpu_node_link_create();
  (*r_image_tiled_mapping_link)->link_type = GPU_NODE_LINK_IMAGE_TILED_MAPPING;
  (*r_image_tiled_mapping_link)->texture = texture;
}

GPUNodeLink *GPU_color_band(GPUMaterial *mat, int size, float *pixels, float *r_row)
{
  gpu::Texture **colorband = gpu_material_ramp_texture_row_set(mat, size, pixels, r_row);
  MEM_delete(pixels);

  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUNodeLink *link = gpu_node_link_create();
  link->link_type = GPU_NODE_LINK_COLORBAND;
  link->texture = gpu_node_graph_add_texture(
      graph,
      nullptr,
      nullptr,
      colorband,
      nullptr,
      false,
      false,
      0,
      0,
      0,
      GPUSamplerState::internal_sampler());
  return link;
}

/* Creating Nodes */

void GPU_raycast_attribute_request(GPUNodeLink *link, UString name)
{
  link->output->node->raycast_attribute_name = name.c_str();
}

bool GPU_link(GPUMaterial *mat, const char *name, ...)
{
  GPUNodeGraph *graph = gpu_material_node_graph(mat);
  GPUNode *node;
  GPUFunction *function;
  GPUNodeLink *link, **linkptr;
  va_list params;
  int i;

  function = gpu_material_library_get_function(name);
  if (!function) {
    fprintf(stderr, "GPU failed to find function %s\n", name);
    return false;
  }

  node = gpu_node_create(name);

  va_start(params, name);
  for (i = 0; i < function->totparam; i++) {
    if (function->paramqual[i] == FUNCTION_QUAL_OUT) {
      linkptr = va_arg(params, GPUNodeLink **);
      gpu_node_output(node, function->paramtype[i], linkptr);
    }
    else {
      link = va_arg(params, GPUNodeLink *);
      gpu_node_input_link(node, link, function->paramtype[i]);
    }
  }
  va_end(params);

  BLI_addtail(&graph->nodes, node);

  return true;
}

static bool gpu_stack_link_v(GPUMaterial *material,
                             const bNode *bnode,
                             const char *name,
                             GPUNodeStack *in,
                             GPUNodeStack *out,
                             va_list params  // NOLINT
)
{
  GPUNodeGraph *graph = gpu_material_node_graph(material);
  GPUNode *node;
  GPUFunction *function;
  GPUNodeLink *link, **linkptr;
  int i, totin, totout;

  function = gpu_material_library_get_function(name);
  if (!function) {
    fprintf(stderr, "GPU failed to find function %s\n", name);
    return false;
  }

  node = gpu_node_create(name);
  totin = 0;
  totout = 0;

  if (in) {
    for (i = 0; !in[i].end; i++) {
      if (in[i].type != GPU_NONE) {
        if (!gpu_node_input_socket(material, bnode, node, &in[i], i)) {
          gpu_node_free(node);
          return false;
        }
        totin++;
      }
    }
  }

  if (out) {
    for (i = 0; !out[i].end; i++) {
      if (out[i].type != GPU_NONE) {
        gpu_node_output(node, out[i].type, &out[i].link);
        totout++;
      }
    }
  }

  for (i = 0; i < function->totparam; i++) {
    if (function->paramqual[i] == FUNCTION_QUAL_OUT) {
      if (totout == 0) {
        linkptr = va_arg(params, GPUNodeLink **);
        gpu_node_output(node, function->paramtype[i], linkptr);
      }
      else {
        totout--;
      }
    }
    else {
      if (totin == 0) {
        link = va_arg(params, GPUNodeLink *);
        if (link->socket) {
          if (!gpu_node_input_socket(nullptr, nullptr, node, link->socket, -1)) {
            gpu_node_free(node);
            return false;
          }
        }
        else {
          gpu_node_input_link(node, link, function->paramtype[i]);
        }
      }
      else {
        totin--;
      }
    }
  }

  BLI_addtail(&graph->nodes, node);

  return true;
}

bool GPU_stack_link(GPUMaterial *material,
                    const bNode *bnode,
                    const char *name,
                    GPUNodeStack *in,
                    GPUNodeStack *out,
                    ...)
{
  va_list params;
  va_start(params, out);
  bool valid = gpu_stack_link_v(material, bnode, name, in, out, params);
  va_end(params);

  return valid;
}

bool GPU_stack_link_custom(GPUMaterial *material,
                           const bNode *bnode,
                           StringRefNull name,
                           StringRefNull dependency_name,
                           eGPUCustomNodeDependencyFlag dependency_flags,
                           GPUNodeStack *in,
                           GPUNodeStack *out)
{
  return GPU_stack_link_custom_with_links(
      material, bnode, name, dependency_name, dependency_flags, in, {}, out);
}

bool GPU_stack_link_custom_with_links(GPUMaterial *material,
                                      const bNode *bnode,
                                      StringRefNull name,
                                      StringRefNull dependency_name,
                                      eGPUCustomNodeDependencyFlag dependency_flags,
                                      GPUNodeStack *in,
                                      Span<GPUNodeLink *> extra_in_links,
                                      GPUNodeStack *out)
{
  if (material == nullptr || name.is_empty()) {
    return false;
  }

  GPUNodeGraph *graph = gpu_material_node_graph(material);
  GPUNode *node = gpu_node_create(name, false);
  if (!dependency_name.is_empty()) {
    BLI_strncpy(node->dependency_name, dependency_name.c_str(), sizeof(node->dependency_name));
  }
  node->dependency_flags = dependency_flags;

  if (in) {
    for (int i = 0; !in[i].end; i++) {
      if (in[i].type != GPU_NONE) {
        if (!gpu_node_input_socket(material, bnode, node, &in[i], i)) {
          gpu_node_free(node);
          return false;
        }
      }
    }
  }

  for (GPUNodeLink *extra_link : extra_in_links) {
    if (extra_link == nullptr || extra_link->link_type != GPU_NODE_LINK_OUTPUT ||
        extra_link->output == nullptr)
    {
      gpu_node_free(node);
      return false;
    }
    /* Preserve the exact GPUOutput pointer referenced by captured_outputs (avoid bypassing
     * set_* nodes inside gpu_node_input_link). */
    GPUInput *input = MEM_new<GPUInput>("GPUInput");
    input->node = node;
    input->type = extra_link->output->type;
    input->source = GPU_SOURCE_OUTPUT;
    input->link = extra_link;
    extra_link->users++;
    BLI_addtail(&node->inputs, input);
  }

  if (dependency_flags & GPU_CUSTOM_NODE_DEPENDENCY_SHADING_CONTEXT) {
    gpu_node_input_link(node, GPU_kernel_globals(), GPU_KERNEL_GLOBALS);
    gpu_node_input_link(node, GPU_shading_data(), GPU_SHADING_DATA);
  }

  if (out) {
    for (int i = 0; !out[i].end; i++) {
      if (out[i].type != GPU_NONE) {
        gpu_node_output(node, out[i].type, &out[i].link);
      }
    }
  }

  BLI_addtail(&graph->nodes, node);
  return true;
}

bool GPU_stack_link_zone(GPUMaterial *material,
                         const bNode *bnode,
                         const char *name,
                         GPUNodeStack *in,
                         GPUNodeStack *out,
                         int zone_index,
                         bool is_zone_end,
                         int in_argument_count,
                         int out_argument_count)
{
  GPUNodeGraph *graph = gpu_material_node_graph(material);
  GPUNode *node;

  node = gpu_node_create(name);
  node->zone_index = zone_index;
  node->is_zone_end = is_zone_end;

  if (in) {
    for (int i = 0; !in[i].end; i++) {
      if (in[i].type != GPU_NONE) {
        if (!gpu_node_input_socket(material, bnode, node, &in[i], i)) {
          gpu_node_free(node);
          return false;
        }
      }
    }
  }

  if (out) {
    for (int i = 0; !out[i].end; i++) {
      if (out[i].type != GPU_NONE) {
        gpu_node_output(node, out[i].type, &out[i].link);
      }
    }
  }

  for (const auto [i, input] : node->inputs.enumerate()) {
    input.is_zone_io = i >= in_argument_count;
    input.is_duplicate = input.is_zone_io && is_zone_end;
  }
  for (const auto [i, output] : node->outputs.enumerate()) {
    output.is_zone_io = i >= out_argument_count;
    output.is_duplicate = output.is_zone_io;
  }

  BLI_addtail(&graph->nodes, node);

  return true;
}

/* Node Graph */

static void gpu_inputs_free(ListBaseT<GPUInput> *inputs)
{
  for (GPUInput &input : *inputs) {
    switch (input.source) {
      case GPU_SOURCE_ATTR:
        input.attr->users--;
        break;
      case GPU_SOURCE_UNIFORM_ATTR:
        input.uniform_attr->users--;
        break;
      case GPU_SOURCE_LAYER_ATTR:
        input.layer_attr->users--;
        break;
      case GPU_SOURCE_TEX:
        input.texture->users--;
        break;
      case GPU_SOURCE_FUNCTION_CALL:
        if (input.function_call) {
          MEM_delete(input.function_call);
        }
        break;
      case GPU_SOURCE_TEX_TILED_MAPPING:
        /* Already handled by GPU_SOURCE_TEX. */
      default:
        break;
    }

    if (input.link) {
      gpu_node_link_free(input.link);
    }
  }

  inputs->free_no_destruct();
}

static void gpu_node_free(GPUNode *node)
{
  gpu_inputs_free(&node->inputs);

  for (GPUOutput &output : node->outputs) {
    if (output.link) {
      output.link->output = nullptr;
      gpu_node_link_free(output.link);
    }
  }

  node->outputs.free_no_destruct();
  MEM_delete(node);
}

void gpu_node_graph_free_nodes(GPUNodeGraph *graph)
{
  BLI_freelistN(&graph->outlink_filters);
  while (GPUNode *node = static_cast<GPUNode *>(BLI_pophead(&graph->nodes))) {
    gpu_node_free(node);
  }

  graph->outlink_surface = nullptr;
  graph->outlink_volume = nullptr;
  graph->outlink_displacement = nullptr;
  graph->outlink_thickness = nullptr;
  graph->outlink_depth_offset = nullptr;
  graph->outlink_gbuffer.fill(nullptr);
  graph->outlink_tessellation = nullptr;
  graph->outlink_npr = nullptr;
  graph->outlink_filter = nullptr;
  graph->outlink_light_shader = nullptr;
}

void gpu_node_graph_free(GPUNodeGraph *graph)
{
  graph->outlink_aovs.free_no_destruct();
  graph->outlink_outlines.free_no_destruct();
  while (GPUNodeGraphFunctionLink *func_link = static_cast<GPUNodeGraphFunctionLink *>(
             BLI_pophead(&graph->material_functions)))
  {
    MEM_delete(func_link->input_types);
    MEM_delete(func_link->outputs);
    MEM_delete(func_link);
  }
  graph->outlink_compositor.free_no_destruct();
  gpu_node_graph_free_nodes(graph);

  graph->textures.free_no_destruct();
  graph->attributes.free_no_destruct();
  GPU_uniform_attr_list_free(&graph->uniform_attrs);
  graph->layer_attrs.free_no_destruct();
}

/* Prune Unused Nodes */

void gpu_nodes_tag(GPUNodeGraph *graph, GPUNodeLink *link_start, GPUNodeTag tag)
{
  if (!link_start || !link_start->output) {
    return;
  }

  Stack<GPUNode *> stack;
  Stack<GPUNode *> zone_stack;
  stack.push(link_start->output->node);

  while (!stack.is_empty() || !zone_stack.is_empty()) {
    GPUNode *node = !stack.is_empty() ? stack.pop() : zone_stack.pop();

    if (node->tag & tag) {
      continue;
    }

    node->tag |= tag;
    for (GPUInput &input : node->inputs) {
      if (input.link && input.link->output) {
        stack.push(input.link->output->node);
      }
    }

    /* Zone input nodes are implicitly linked to their corresponding zone output nodes,
     * even if there is no GPUNodeLink between them. */
    if (node->is_zone_end) {
      for (GPUNode &node2 : graph->nodes) {
        if (node2.zone_index == node->zone_index && !node2.is_zone_end && !(node2.tag & tag)) {
          node2.tag |= tag;
          for (GPUInput &input : node2.inputs) {
            if (input.link && input.link->output) {
              zone_stack.push(input.link->output->node);
            }
          }
        }
      }
    }
  }
}

GPUNodeLink *gpu_node_graph_clone_scope_subgraph(
    GPUNodeGraph *graph,
    const Set<const GPUNode *> &scope_nodes,
    const Map<const GPUOutput *, int> &captured_param_indices,
    GPUNodeLink *root_link)
{
  if (graph == nullptr || root_link == nullptr || root_link->output == nullptr ||
      !scope_nodes.contains(root_link->output->node))
  {
    return nullptr;
  }

  /* Snapshot scope nodes in existing topological order before appending clones to graph->nodes. */
  Vector<const GPUNode *> ordered_scope_nodes;
  ordered_scope_nodes.reserve(scope_nodes.size());
  for (const GPUNode &node : graph->nodes) {
    if (scope_nodes.contains(&node)) {
      ordered_scope_nodes.append(&node);
    }
  }

  Map<const GPUOutput *, GPUNodeLink *> output_map;
  Map<const GPUNode *, GPUNode *> node_map;
  Vector<GPUNode *> cloned_nodes;
  cloned_nodes.reserve(ordered_scope_nodes.size());

  /* Pass 1: allocate all cloned nodes and outputs so output_map is complete before wiring. */
  for (const GPUNode *orig : ordered_scope_nodes) {
    GPUNode *clone = gpu_node_create(orig->name, orig->use_static_function);
    BLI_strncpy(clone->dependency_name, orig->dependency_name, sizeof(clone->dependency_name));
    clone->dependency_flags = orig->dependency_flags;
    clone->raycast_attribute_name = orig->raycast_attribute_name;
    clone->zone_index = orig->zone_index;
    clone->is_zone_end = orig->is_zone_end;
    clone->skip_call = orig->skip_call;
    clone->is_diffusion_scope = orig->is_diffusion_scope;
    node_map.add_new(orig, clone);

    for (const GPUOutput &orig_out : orig->outputs) {
      GPUNodeLink *cloned_link = nullptr;
      gpu_node_output(clone, orig_out.type, &cloned_link);
      if (GPUOutput *cloned_out = clone->outputs.last()) {
        cloned_out->is_zone_io = orig_out.is_zone_io;
        cloned_out->is_duplicate = orig_out.is_duplicate;
      }
      output_map.add_new(&orig_out, cloned_link);
    }

    cloned_nodes.append(clone);
  }

  /* Pass 2: wire inputs and remap inline scope owners using completed maps (order-independent). */
  for (const int64_t i : ordered_scope_nodes.index_range()) {
    const GPUNode *orig = ordered_scope_nodes[i];
    GPUNode *clone = cloned_nodes[i];
    if (orig->inline_scope_owner != nullptr) {
      clone->inline_scope_owner = node_map.lookup_default(orig->inline_scope_owner, nullptr);
    }

    for (const GPUInput &orig_input : orig->inputs) {
      if (orig_input.source == GPU_SOURCE_OUTPUT && orig_input.link != nullptr &&
          orig_input.link->output != nullptr)
      {
        const GPUOutput *src_out = orig_input.link->output;
        GPUInput *input = MEM_new<GPUInput>("GPUInput");
        input->node = clone;
        input->type = orig_input.type;
        input->is_zone_io = orig_input.is_zone_io;
        input->is_duplicate = false;
        if (const int *param_index = captured_param_indices.lookup_ptr(src_out)) {
          input->source = GPU_SOURCE_FUNCTION_PARAM;
          input->link = nullptr;
          input->function_param.index = *param_index;
          input->function_param.type = src_out->type;
        }
        else if (GPUNodeLink *const *cloned_out = output_map.lookup_ptr(src_out)) {
          input->source = GPU_SOURCE_OUTPUT;
          input->link = *cloned_out;
          (*cloned_out)->users++;
        }
        else {
          BLI_assert(!scope_nodes.contains(src_out->node));
          input->source = GPU_SOURCE_OUTPUT;
          input->link = orig_input.link;
          orig_input.link->users++;
        }
        BLI_addtail(&clone->inputs, input);
        continue;
      }

      GPUInput *input = MEM_dupalloc(&orig_input);
      input->next = nullptr;
      input->prev = nullptr;
      input->node = clone;
      switch (input->source) {
        case GPU_SOURCE_ATTR:
          input->attr->users++;
          break;
        case GPU_SOURCE_UNIFORM_ATTR:
          input->uniform_attr->users++;
          break;
        case GPU_SOURCE_LAYER_ATTR:
          input->layer_attr->users++;
          break;
        case GPU_SOURCE_TEX:
          input->texture->users++;
          break;
        case GPU_SOURCE_TEX_TILED_MAPPING:
          /* Already accounted for by GPU_SOURCE_TEX. */
          break;
        case GPU_SOURCE_FUNCTION_CALL:
          if (input->function_call != nullptr) {
            input->function_call = BLI_strdup(input->function_call);
          }
          break;
        default:
          break;
      }
      if (input->link != nullptr) {
        input->link->users++;
      }
      BLI_addtail(&clone->inputs, input);
    }
  }

  for (GPUNode *clone : cloned_nodes) {
    BLI_addtail(&graph->nodes, clone);
  }
  return output_map.lookup_default(root_link->output, nullptr);
}

bool GPU_material_link_diffusion_scope(GPUMaterial *material,
                                       const bNode *bnode,
                                       GPUNodeStack *in,
                                       GPUNodeStack *out)
{
  if (material == nullptr || in == nullptr || out == nullptr || in[0].link == nullptr ||
      in[0].link->output == nullptr || in[0].link->output->node == nullptr)
  {
    return false;
  }

  GPUNodeGraph *graph = gpu_material_node_graph(material);
  GPUNodeLink *root_link = in[0].link;
  GPUNode *root_node = root_link->output->node;

  /* Collect closure-branch nodes belonging strictly to this diffusion scope.
   * Non-closure value inputs stay outside so they are evaluated once before the scope opens. */
  Set<const GPUNode *> scope_nodes;
  Vector<GPUNode *> worklist;
  worklist.append(root_node);
  while (!worklist.is_empty()) {
    GPUNode *cur = worklist.pop_last();
    if (!scope_nodes.add(cur)) {
      continue;
    }
    /* An inner diffusion node owns its own children; treat it as an atomic leaf here so nested
     * scopes serialize recursively inside our block. */
    if (cur->is_diffusion_scope) {
      continue;
    }
    for (GPUInput &input : cur->inputs) {
      if (input.source != GPU_SOURCE_OUTPUT || input.link == nullptr ||
          input.link->output == nullptr || input.link->output->node == nullptr)
      {
        continue;
      }
      GPUNode *prod = input.link->output->node;
      if (input.type == GPU_CLOSURE || input.link->output->type == GPU_CLOSURE ||
          prod->is_diffusion_scope)
      {
        worklist.append(prod);
      }
    }
  }

  /* Verify zone boundaries: if any node inside scope_nodes belongs to a zone, the entire zone
   * (from zone_start through zone_end inclusive) must be cleanly enclosed. */
  Set<int> zone_indices;
  for (const GPUNode *n : scope_nodes) {
    if (n->zone_index != -1) {
      zone_indices.add(n->zone_index);
    }
  }
  for (const int z : zone_indices) {
    GPUNode *zone_start = nullptr;
    GPUNode *zone_end = nullptr;
    for (GPUNode &n : graph->nodes) {
      if (n.zone_index == z) {
        if (n.is_zone_end) {
          zone_end = &n;
        }
        else {
          zone_start = &n;
        }
      }
    }
    if (zone_start == nullptr || zone_end == nullptr || !scope_nodes.contains(zone_end)) {
      return false;
    }
    bool reached_end = false;
    for (GPUNode *n = zone_start; n != nullptr; n = n->next) {
      if (n->inline_scope_owner == nullptr) {
        scope_nodes.add(n);
      }
      if (n == zone_end) {
        reached_end = true;
        break;
      }
    }
    if (!reached_end) {
      return false;
    }
  }

  /* Detect whether any node in scope_nodes is already owned by another scope or referenced by a
   * node outside this scope. If so, clone only the closure scope nodes (zero captured params,
   * direct links to outside value nodes) so the other branch is unaffected. */
  auto is_owned_within_scope = [&](const GPUNode *n) {
    for (const GPUNode *cur = n; cur != nullptr; cur = cur->inline_scope_owner) {
      if (scope_nodes.contains(cur)) {
        return true;
      }
    }
    return false;
  };
  bool needs_clone = false;
  for (const GPUNode *n : scope_nodes) {
    if (n->inline_scope_owner != nullptr) {
      needs_clone = true;
      break;
    }
  }
  if (!needs_clone) {
    for (const GPUNode &other : graph->nodes) {
      if (is_owned_within_scope(&other)) {
        continue;
      }
      for (const GPUInput &input : other.inputs) {
        if (input.source == GPU_SOURCE_OUTPUT && input.link != nullptr &&
            input.link->output != nullptr && scope_nodes.contains(input.link->output->node))
        {
          needs_clone = true;
          break;
        }
      }
      if (needs_clone) {
        break;
      }
    }
  }

  if (needs_clone) {
    /* Include descendants of any nested diffusion scope in the clone set. */
    Set<const GPUNode *> clone_set = scope_nodes;
    bool added = true;
    while (added) {
      added = false;
      for (const GPUNode &n : graph->nodes) {
        if (n.inline_scope_owner != nullptr && clone_set.contains(n.inline_scope_owner) &&
            clone_set.add(&n))
        {
          added = true;
        }
      }
    }
    const Map<const GPUOutput *, int> empty_params;
    GPUNode *prev_tail = graph->nodes.last();
    GPUNodeLink *cloned_root = gpu_node_graph_clone_scope_subgraph(
        graph, clone_set, empty_params, root_link);
    if (cloned_root == nullptr) {
      return false;
    }
    /* New top-level scope nodes are those appended after prev_tail with no inner owner. */
    scope_nodes.clear();
    for (GPUNode *n = (prev_tail != nullptr) ? prev_tail->next : graph->nodes.first();
         n != nullptr;
         n = n->next)
    {
      if (n->inline_scope_owner == nullptr) {
        scope_nodes.add(n);
      }
    }
    root_link = cloned_root;
  }

  GPUNode *diff_node = gpu_node_create("npr_surface_diffusion_scope", false);
  diff_node->is_diffusion_scope = true;

  GPUNodeStack shader_stack = in[0];
  shader_stack.link = root_link;
  if (!gpu_node_input_socket(material, bnode, diff_node, &shader_stack, 0)) {
    gpu_node_free(diff_node);
    return false;
  }
  for (int i = 1; i <= 4; i++) {
    if (in[i].end || in[i].type == GPU_NONE ||
        !gpu_node_input_socket(material, bnode, diff_node, &in[i], i))
    {
      gpu_node_free(diff_node);
      return false;
    }
  }
  gpu_node_output(diff_node, GPU_CLOSURE, &out[0].link);

  for (GPUNode &n : graph->nodes) {
    if (scope_nodes.contains(&n)) {
      n.inline_scope_owner = diff_node;
    }
  }
  BLI_addtail(&graph->nodes, diff_node);
  return true;
}

static bool gpu_text_contains_identifier(const char *text, const char *ident)
{
  if (text == nullptr || ident == nullptr || ident[0] == '\0') {
    return false;
  }
  auto is_ident_char = [](const unsigned char ch) {
    return std::isalnum(ch) || ch == '_';
  };
  const size_t ident_len = strlen(ident);
  const char *pos = text;
  while ((pos = strstr(pos, ident)) != nullptr) {
    const bool left_ok = (pos == text) || !is_ident_char(static_cast<unsigned char>(pos[-1]));
    const bool right_ok = !is_ident_char(static_cast<unsigned char>(pos[ident_len]));
    if (left_ok && right_ok) {
      return true;
    }
    pos += ident_len;
  }
  return false;
}

void gpu_node_graph_prune_unused(GPUNodeGraph *graph, const GPUMaterial *material)
{
  for (GPUNode &node : graph->nodes) {
    node.tag = GPU_NODE_TAG_NONE;
  }

  gpu_nodes_tag(graph, graph->outlink_surface, GPU_NODE_TAG_SURFACE);
  gpu_nodes_tag(graph, graph->outlink_volume, GPU_NODE_TAG_VOLUME);
  gpu_nodes_tag(graph, graph->outlink_displacement, GPU_NODE_TAG_DISPLACEMENT);
  gpu_nodes_tag(graph, graph->outlink_thickness, GPU_NODE_TAG_THICKNESS);
  gpu_nodes_tag(graph, graph->outlink_depth_offset, GPU_NODE_TAG_DEPTH_OFFSET);
  for (int i = 0; i < GPU_GBUFFER_OUTPUT_COUNT; ++i) {
    gpu_nodes_tag(graph, graph->outlink_gbuffer[i], gbuffer_output_tags[i]);
  }
  gpu_nodes_tag(graph, graph->outlink_tessellation, GPU_NODE_TAG_TESSELLATION);
  gpu_nodes_tag(graph, graph->outlink_npr, GPU_NODE_TAG_NPR);
  gpu_nodes_tag(graph, graph->outlink_filter, GPU_NODE_TAG_FILTER);
  for (GPUNodeGraphOutputLink &filter_link : graph->outlink_filters) {
    gpu_nodes_tag(graph, filter_link.outlink, GPU_NODE_TAG_FILTER);
  }
  gpu_nodes_tag(graph, graph->outlink_light_shader, GPU_NODE_TAG_LIGHT_SHADER);

  for (GPUNodeGraphOutputLink &aovlink : graph->outlink_aovs) {
    gpu_nodes_tag(graph, aovlink.outlink, GPU_NODE_TAG_AOV);
  }
  for (GPUNodeGraphOutputLink &outline_link : graph->outlink_outlines) {
    gpu_nodes_tag(graph, outline_link.outlink, GPU_NODE_TAG_OUTLINE);
  }
  for (GPUNodeGraphOutputLink &compositor_link : graph->outlink_compositor) {
    gpu_nodes_tag(graph, compositor_link.outlink, GPU_NODE_TAG_COMPOSITOR);
  }

  /* Fixed-point liveness over material_functions so sub-functions whose callers were pruned
   * (e.g. Bump without Height) are dropped along with their dead upstream subgraphs. */
  if (!graph->material_functions.is_empty()) {
    Map<StringRef, const GPUMaterialGeneratedSource *> generated_sources;
    if (material != nullptr) {
      const int source_count = GPU_material_generated_source_count(material);
      for (int i = 0; i < source_count; i++) {
        if (const GPUMaterialGeneratedSource *src = GPU_material_generated_source_get(material, i))
        {
          generated_sources.add(src->filename, src);
        }
      }
    }

    Set<const GPUNodeGraphFunctionLink *> live_functions;
    Set<StringRef> visited_sources;
    auto mark_live = [&](GPUNodeGraphFunctionLink &funclink) {
      if (!live_functions.add(&funclink)) {
        return false;
      }
      if (funclink.mode == GPU_NODE_GRAPH_FUNCTION_LEGACY) {
        gpu_nodes_tag(graph, funclink.outlink, GPU_NODE_TAG_FUNCTION);
      }
      else {
        BLI_assert(funclink.mode == GPU_NODE_GRAPH_FUNCTION_MULTI_IO);
        for (int output_index = 0; output_index < funclink.outputs_len; output_index++) {
          gpu_nodes_tag(graph, funclink.outputs[output_index].outlink, GPU_NODE_TAG_FUNCTION);
        }
      }
      return true;
    };

    auto scan_source_tree = [&](const StringRef root_filename) {
      bool local_changed = false;
      Vector<StringRef> src_stack;
      src_stack.append(root_filename);
      while (!src_stack.is_empty()) {
        const StringRef filename = src_stack.pop_last();
        if (!visited_sources.add(filename)) {
          continue;
        }
        const GPUMaterialGeneratedSource *src = generated_sources.lookup_default(filename,
                                                                                 nullptr);
        if (src == nullptr) {
          continue;
        }
        for (GPUNodeGraphFunctionLink &funclink : graph->material_functions) {
          if (live_functions.contains(&funclink)) {
            continue;
          }
          if (gpu_text_contains_identifier(src->content.c_str(), funclink.name) &&
              mark_live(funclink))
          {
            local_changed = true;
          }
        }
        for (const std::string &dep : src->dependencies) {
          src_stack.append(dep);
        }
      }
      return local_changed;
    };

    bool changed = true;
    while (changed) {
      changed = false;
      for (GPUNode &node : graph->nodes) {
        if (node.tag == GPU_NODE_TAG_NONE) {
          continue;
        }
        const bool is_npr_diff_wrapper = STRPREFIX(node.name, "npr_diffusion_");
        bool unknown_dep_source = false;
        if (node.dependency_name[0] != '\0') {
          if (material != nullptr) {
            if (scan_source_tree(StringRef(node.dependency_name))) {
              changed = true;
            }
          }
          else {
            unknown_dep_source = true;
          }
        }
        for (GPUNodeGraphFunctionLink &funclink : graph->material_functions) {
          if (live_functions.contains(&funclink)) {
            continue;
          }
          bool referenced = unknown_dep_source;
          if (!referenced && is_npr_diff_wrapper && STREQ(node.name + 14, funclink.name)) {
            referenced = true;
          }
          if (!referenced) {
            for (const GPUInput &input : node.inputs) {
              if (input.source == GPU_SOURCE_FUNCTION_CALL &&
                  gpu_text_contains_identifier(input.function_call, funclink.name))
              {
                referenced = true;
                break;
              }
            }
          }
          if (referenced && mark_live(funclink)) {
            changed = true;
          }
        }
      }
    }

    for (GPUNodeGraphFunctionLink *func_link = graph->material_functions.first(), *next = nullptr;
         func_link != nullptr;
         func_link = next)
    {
      next = func_link->next;
      if (!live_functions.contains(func_link)) {
        BLI_remlink(&graph->material_functions, func_link);
        MEM_delete(func_link->input_types);
        MEM_delete(func_link->outputs);
        MEM_delete(func_link);
      }
    }
  }

  for (GPUNode *node = graph->nodes.first(), *next = nullptr; node; node = next) {
    next = node->next;

    if (node->tag == GPU_NODE_TAG_NONE) {
      BLI_remlink(&graph->nodes, node);
      gpu_node_free(node);
    }
  }

  for (GPUMaterialAttribute *attr = graph->attributes.first(), *next = nullptr; attr; attr = next)
  {
    next = attr->next;
    if (attr->users == 0) {
      BLI_freelinkN(&graph->attributes, attr);
    }
  }

  for (GPUMaterialTexture *tex = graph->textures.first(), *next = nullptr; tex; tex = next) {
    next = tex->next;
    if (tex->users == 0) {
      BLI_freelinkN(&graph->textures, tex);
    }
  }

  GPUUniformAttrList *uattrs = &graph->uniform_attrs;

  for (GPUUniformAttr &attr : uattrs->list.items_mutable()) {
    if (attr.users == 0) {
      BLI_freelinkN(&uattrs->list, &attr);
      uattrs->count--;
    }
  }

  for (GPULayerAttr &attr : graph->layer_attrs.items_mutable()) {
    if (attr.users == 0) {
      BLI_freelinkN(&graph->layer_attrs, &attr);
    }
  }
}

void gpu_node_graph_optimize(GPUNodeGraph *graph)
{
  /* Replace all uniform node links with constant. */
  for (GPUNode &node : graph->nodes) {
    for (GPUInput &input : node.inputs) {
      if (input.link) {
        if (input.link->link_type == GPU_NODE_LINK_UNIFORM) {
          input.link->link_type = GPU_NODE_LINK_CONSTANT;
        }
      }
      if (input.source == GPU_SOURCE_UNIFORM) {
        input.source = ELEM(input.type, GPU_CLOSURE, GPU_TEX_HANDLE) ? GPU_SOURCE_STRUCT :
                                                                       GPU_SOURCE_CONSTANT;
      }
    }
  }

  /* TODO: Consider performing other node graph optimizations here. */
}

GPUNodeStack &GPU_node_get_input(const bNode &node,
                                 GPUNodeStack inputs[],
                                 const StringRef identifier)
{
  const bNodeSocket *input = node.input_by_identifier(UString(identifier));
  BLI_assert(input);
  return inputs[input->index()];
}

GPUNodeStack &GPU_node_get_output(const bNode &node,
                                  GPUNodeStack outputs[],
                                  const StringRef identifier)
{
  const bNodeSocket *output = node.output_by_identifier(UString(identifier));
  BLI_assert(output);
  return outputs[output->index()];
}

GPUNodeLink *GPU_node_get_input_link(const bNode &node,
                                     GPUNodeStack inputs[],
                                     const StringRef identifier)
{
  GPUNodeStack &input = GPU_node_get_input(node, inputs, identifier);
  if (input.link) {
    return input.link;
  }
  return GPU_uniform(input);
}

}  // namespace blender
