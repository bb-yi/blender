/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Intermediate node graph for generating GLSL shaders.
 */

#pragma once

#include <variant>

#include "DNA_listBase.h"

#include "BLI_enum_flags.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_span.hh"

#include "GPU_material.hh"

namespace blender {

struct GPUNode;
struct GPUOutput;
struct GPUInput;

enum GPUDataSource {
  GPU_SOURCE_OUTPUT,
  GPU_SOURCE_CONSTANT,
  GPU_SOURCE_UNIFORM,
  GPU_SOURCE_ATTR,
  GPU_SOURCE_UNIFORM_ATTR,
  GPU_SOURCE_LAYER_ATTR,
  GPU_SOURCE_STRUCT,
  GPU_SOURCE_TEX,
  GPU_SOURCE_TEX_TILED_MAPPING,
  GPU_SOURCE_FUNCTION_CALL,
  GPU_SOURCE_CRYPTOMATTE,
  GPU_SOURCE_THICKNESS_MODE,
  GPU_SOURCE_SHADING_DATA,
  GPU_SOURCE_KERNEL_GLOBALS,
  GPU_SOURCE_FUNCTION_PARAM,
};

enum GPUNodeLinkType {
  GPU_NODE_LINK_NONE = 0,
  GPU_NODE_LINK_ATTR,
  GPU_NODE_LINK_UNIFORM_ATTR,
  GPU_NODE_LINK_LAYER_ATTR,
  GPU_NODE_LINK_COLORBAND,
  GPU_NODE_LINK_CONSTANT,
  GPU_NODE_LINK_IMAGE,
  GPU_NODE_LINK_IMAGE_TILED,
  GPU_NODE_LINK_IMAGE_TILED_MAPPING,
  GPU_NODE_LINK_IMAGE_SKY,
  GPU_NODE_LINK_OUTPUT,
  GPU_NODE_LINK_UNIFORM,
  GPU_NODE_LINK_FUNCTION_CALL,
  GPU_NODE_LINK_DIFFERENTIATE_FLOAT_FN,
  GPU_NODE_LINK_SHADING_DATA,
  GPU_NODE_LINK_KERNEL_GLOBALS,
};

enum GPUNodeTag {
  GPU_NODE_TAG_NONE = 0,
  GPU_NODE_TAG_SURFACE = (1 << 0),
  GPU_NODE_TAG_VOLUME = (1 << 1),
  GPU_NODE_TAG_DISPLACEMENT = (1 << 2),
  GPU_NODE_TAG_THICKNESS = (1 << 3),
  GPU_NODE_TAG_DEPTH_OFFSET = (1 << 4),
  GPU_NODE_TAG_AOV = (1 << 5),
  GPU_NODE_TAG_FUNCTION = (1 << 6),
  GPU_NODE_TAG_COMPOSITOR = (1 << 7),
  GPU_NODE_TAG_NPR = (1 << 8),
  GPU_NODE_TAG_FILTER = (1 << 9),
  GPU_NODE_TAG_OUTLINE = (1 << 10),
  GPU_NODE_TAG_LIGHT_SHADER = (1 << 11),
  GPU_NODE_TAG_TESSELLATION = (1 << 12),
  GPU_NODE_TAG_GBUFFER_COLOR = (1 << 13),
  GPU_NODE_TAG_GBUFFER_DEPTH = (1 << 14),
  GPU_NODE_TAG_GBUFFER_NORMAL = (1 << 15),
  GPU_NODE_TAG_GBUFFER_COVERAGE = (1 << 16),
  GPU_NODE_TAG_GBUFFER_EXTERNAL_ADD = (1 << 17),
  GPU_NODE_TAG_GBUFFER_EXTERNAL_MIX = (1 << 18),
};

ENUM_OPERATORS(GPUNodeTag)

inline constexpr GPUNodeTag gbuffer_output_tags[GPU_GBUFFER_OUTPUT_COUNT] = {
    GPU_NODE_TAG_GBUFFER_COLOR,
    GPU_NODE_TAG_GBUFFER_DEPTH,
    GPU_NODE_TAG_GBUFFER_NORMAL,
    GPU_NODE_TAG_GBUFFER_COVERAGE,
    GPU_NODE_TAG_GBUFFER_EXTERNAL_ADD,
    GPU_NODE_TAG_GBUFFER_EXTERNAL_MIX,
};

struct GPUNode {
  GPUNode *next, *prev;

  char name[128];
  /* Material-local generated source key used by custom GPU nodes. */
  char dependency_name[128];
  eGPUCustomNodeDependencyFlag dependency_flags;
  bool use_static_function;
  const char *raycast_attribute_name;

  /* Internal flag to mark nodes during pruning */
  GPUNodeTag tag;

  ListBaseT<GPUInput> inputs;
  ListBaseT<GPUOutput> outputs;

  /* Zones. */
  int zone_index;
  bool is_zone_end;
  bool skip_call;

  /* Inline lexical scope (used by NPR Surface Diffusion to bracket its closure subgraph
   * directly inside the enclosing function without splitting a sub-function or .glsl wrapper). */
  const GPUNode *inline_scope_owner;
  bool is_diffusion_scope;
};

using GPUNodeLinkData = std::variant<const float *, const int *, const uint32_t *, const bool *>;

struct GPUNodeLink {
  uint32_t uniform_source_index = 0;
  GPUNodeStack *socket = nullptr;

  GPUNodeLinkType link_type = GPU_NODE_LINK_NONE;
  int users = 0; /* Refcount */

  union {
    /* GPU_NODE_LINK_CONSTANT | GPU_NODE_LINK_UNIFORM */
    GPUNodeLinkData data = static_cast<const float *>(nullptr);
    /* GPU_NODE_LINK_COLORBAND */
    gpu::Texture **colorband;
    /* GPU_NODE_LINK_OUTPUT */
    GPUOutput *output;
    /* GPU_NODE_LINK_ATTR */
    GPUMaterialAttribute *attr;
    /* GPU_NODE_LINK_UNIFORM_ATTR */
    GPUUniformAttr *uniform_attr;
    /* GPU_NODE_LINK_LAYER_ATTR */
    GPULayerAttr *layer_attr;
    /* GPU_NODE_LINK_IMAGE_BLENDER */
    GPUMaterialTexture *texture;
    /* GPU_NODE_LINK_DIFFERENTIATE_FLOAT_FN */
    struct {
      const char *function_name;
      float filter_width;
    } differentiate_float;
    /* GPU_NODE_LINK_FUNCTION_CALL */
    char *function_call;
  };
};

struct GPUOutput {
  GPUOutput *next, *prev;

  GPUNode *node;
  GPUType type;      /* data type = length of vector/matrix */
  GPUNodeLink *link; /* output link */
  int id;            /* unique id as created by code generator */

  /* True for Zone Items. */
  bool is_zone_io;
  /* This variable is shared with other socket/s and doesn't need to be declared. */
  bool is_duplicate;
};

using GPUInputConstantData =
    std::variant<float,
                 float2,
                 float3,
                 float4,
                 float3x3,
                 float4x4,
                 int,
                 int2,
                 int3,
                 int4,
                 uint32_t,
                 uint2,
                 uint3,
                 uint4,
                 bool>;

Span<float> gpu_constant_to_float_span(const GPUInputConstantData &data, const GPUType type);
Span<int> gpu_constant_to_int_span(const GPUInputConstantData &data, const GPUType type);
Span<uint32_t> gpu_constant_to_uint_span(const GPUInputConstantData &data, const GPUType type);
bool gpu_constant_to_bool(const GPUInputConstantData &data);

struct GPUInput {
  GPUInput *next = nullptr;
  GPUInput *prev = nullptr;
  uint32_t uniform_source_index = 0;

  GPUNode *node = nullptr;
  GPUType type = GPU_NONE; /* data-type. */
  GPUNodeLink *link = nullptr;
  int id = 0; /* unique id as created by code generator */

  GPUDataSource source = GPU_SOURCE_OUTPUT; /* data source */

  /* Content based on GPUDataSource */
  union {
    /* GPU_SOURCE_CONSTANT | GPU_SOURCE_UNIFORM */
    GPUInputConstantData constant_data{};
    /* GPU_SOURCE_TEX | GPU_SOURCE_TEX_TILED_MAPPING */
    GPUMaterialTexture *texture;
    /* GPU_SOURCE_ATTR */
    GPUMaterialAttribute *attr;
    /* GPU_SOURCE_UNIFORM_ATTR */
    GPUUniformAttr *uniform_attr;
    /* GPU_SOURCE_LAYER_ATTR */
    GPULayerAttr *layer_attr;
    /* GPU_SOURCE_FUNCTION_CALL */
    char *function_call;
    /* GPU_SOURCE_FUNCTION_PARAM */
    struct {
      int index;
      GPUType type;
    } function_param;
  };

  /* True for Zone Items. */
  bool is_zone_io = false;
  /* This variable is shared with other socket/s and doesn't need to be declared. */
  bool is_duplicate = false;
};

struct GPUNodeGraphOutputLink {
  GPUNodeGraphOutputLink *next, *prev;
  int hash;
  GPUNodeLink *outlink;
};

enum GPUNodeGraphFunctionLinkMode {
  GPU_NODE_GRAPH_FUNCTION_LEGACY = 0,
  GPU_NODE_GRAPH_FUNCTION_MULTI_IO,
};

struct GPUNodeGraphFunctionOutput {
  GPUType type;
  GPUNodeLink *outlink;
};

struct GPUNodeGraphFunctionLink {
  GPUNodeGraphFunctionLink *next, *prev;
  char name[16];
  char dependency_name[128];
  GPUType return_type;
  GPUNodeLink *outlink;
  /* Closure scopes must propagate their reservoirs; scalar bump callbacks must not. */
  bool preserve_shading_state;

  GPUNodeGraphFunctionLinkMode mode;
  GPUType *input_types;
  int input_types_len;
  GPUNodeGraphFunctionOutput *outputs;
  int outputs_len;
};

struct GPUNodeGraph {
  /* Nodes */
  ListBaseT<GPUNode> nodes;

  /* Main Outputs. */
  GPUNodeLink *outlink_surface;
  GPUNodeLink *outlink_volume;
  GPUNodeLink *outlink_displacement;
  GPUNodeLink *outlink_thickness;
  GPUNodeLink *outlink_depth_offset;
  std::array<GPUNodeLink *, GPU_GBUFFER_OUTPUT_COUNT> outlink_gbuffer = {};
  GPUNodeLink *outlink_tessellation;
  GPUNodeLink *outlink_npr;
  GPUNodeLink *outlink_filter;
  GPUNodeLink *outlink_light_shader;
  /* List of GPUNodeGraphOutputLink */
  ListBaseT<GPUNodeGraphOutputLink> outlink_filters;
  /* List of GPUNodeGraphOutputLink */
  ListBaseT<GPUNodeGraphOutputLink> outlink_aovs;
  /* List of GPUNodeGraphOutputLink */
  ListBaseT<GPUNodeGraphOutputLink> outlink_outlines;
  /* List of GPUNodeGraphFunctionLink */
  ListBaseT<GPUNodeGraphFunctionLink> material_functions;
  /* List of GPUNodeGraphOutputLink */
  ListBaseT<GPUNodeGraphOutputLink> outlink_compositor;

  /* Requested attributes and textures. */
  ListBaseT<GPUMaterialAttribute> attributes;
  ListBaseT<GPUMaterialTexture> textures;

  /* The list of uniform attributes. */
  GPUUniformAttrList uniform_attrs;

  /* The list of layer attributes. */
  ListBaseT<GPULayerAttr> layer_attrs;
};

/* Node Graph */

void gpu_nodes_tag(GPUNodeGraph *graph, GPUNodeLink *link_start, GPUNodeTag tag);
GPUNodeLink *gpu_node_graph_clone_scope_subgraph(
    GPUNodeGraph *graph,
    const Set<const GPUNode *> &scope_nodes,
    const Map<const GPUOutput *, int> &captured_param_indices,
    GPUNodeLink *root_link);
void gpu_node_link_discard(GPUNodeLink *link);
void gpu_node_graph_prune_unused(GPUNodeGraph *graph, const GPUMaterial *material = nullptr);
bool gpu_node_graph_capture_attributes(GPUNodeGraph &graph, Span<const GPUMaterialAttribute *> attributes);
void gpu_node_graph_finalize_uniform_attrs(GPUNodeGraph *graph);

/**
 * Optimize node graph for optimized material shader path.
 * Once the base material has been generated, we can modify the shader
 * node graph to create one which will produce an optimally performing shader.
 * This currently involves baking uniform data into constant data to enable
 * aggressive constant folding by the compiler in order to reduce complexity and
 * shader core memory pressure.
 *
 * NOTE: Graph optimizations will produce a shader which needs to be re-compiled
 * more frequently, however, the default material pass will always exist to fall
 * back on.
 */
void gpu_node_graph_optimize(GPUNodeGraph *graph);

/**
 * Free intermediate node graph.
 */
void gpu_node_graph_free_nodes(GPUNodeGraph *graph);
/**
 * Free both node graph and requested attributes and textures.
 */
void gpu_node_graph_free(GPUNodeGraph *graph);

/* Material calls */

GPUNodeGraph *gpu_material_node_graph(GPUMaterial *material);
/**
 * Returns the address of the future pointer to coba_tex.
 */
gpu::Texture **gpu_material_ramp_texture_row_set(GPUMaterial *mat,
                                                 int size,
                                                 const float *pixels,
                                                 float *r_row);
/**
 * Returns the address of the future pointer to sky_tex
 */
gpu::Texture **gpu_material_sky_texture_layer_set(
    GPUMaterial *mat, int width, int height, const float *pixels, float *row);

}  // namespace blender
