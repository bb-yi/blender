/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Generate shader code from the intermediate node graph.
 */

#pragma once

#include "BLI_hash_mm2a.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_vector.hh"

#include "GPU_material.hh"
#include "GPU_vertex_format.hh"
#include "gpu_node_graph.hh"
#include "gpu_shader_create_info.hh"

#include <sstream>
#include <string>

namespace blender::gpu::shader {

struct GPUCodegenCreateInfo : ShaderCreateInfo {
  struct NameBuffer {
    using NameEntry = std::array<char, 32>;

    /** Duplicate attribute names to avoid reference the GPUNodeGraph directly. */
    char attr_names[16][GPU_MAX_SAFE_ATTR_NAME + 1];
    char var_names[16][8];
    Vector<std::unique_ptr<NameEntry>, 16> sampler_names;

    /* Returns the appended name memory location */
    const char *append_sampler_name(const char name[32]);
  };

  /** Optional generated interface. */
  StageInterfaceInfo *interface_generated = nullptr;
  /** Optional name buffer containing names referenced by StringRefNull. */
  NameBuffer name_buffer;

  GPUCodegenCreateInfo(const char *name) : ShaderCreateInfo(name) {};

  ~GPUCodegenCreateInfo()
  {
    MEM_delete(interface_generated);
  }
};

struct GPUPassHash {
  uint32_t lo = 0;
  uint64_t hi = 0;

  bool operator==(const GPUPassHash &other) const
  {
    return lo == other.lo && hi == other.hi;
  }

  uint64_t hash() const
  {
    return hi ^ (uint64_t(lo) * 0x9e3779b97f4a7c15ULL);
  }
};

class GPUCodegen {
 public:
  GPUMaterial &mat;
  GPUNodeGraph &graph;
  GPUCodegenOutput output = {};
  GPUCodegenCreateInfo *create_info = nullptr;

 private:
  GPUPassHash hash_ = {};
  BLI_HashMurmur2A hm2a_;
  BLI_HashMurmur2A hm2a_hi1_;
  BLI_HashMurmur2A hm2a_hi2_;
  ListBaseT<LinkData> ubo_inputs_ = {nullptr, nullptr};
  GPUInput *cryptomatte_input_ = nullptr;
  GPUInput *thickness_input_ = nullptr;

  /** Cache parameters for complexity heuristic. */
  uint nodes_total_ = 0;
  uint textures_total_ = 0;
  uint uniforms_total_ = 0;

 public:
  GPUCodegen(GPUMaterial *mat_, GPUNodeGraph *graph_, const char *debug_name);
  ~GPUCodegen();

  void generate_graphs();
  void generate_material_props();
  void generate_uniform_buffer();
  void generate_attribs();
  void generate_resources();

  /* Populates `ubo_inputs_`. */
  void extract_uniform_list();
  /* Sorts `ubo_inputs_` but does not create a UBO. */
  void sort_uniform_inputs();

  GPUPassHash hash_get() const
  {
    return hash_;
  }

  /* Heuristic determined during pass codegen for whether a
   * more optimal variant of this material should be compiled. */
  bool should_optimize_heuristic() const;

 private:
  void hash_add(const void *data, size_t size);
  void hash_add_int(int value);
  void set_unique_ids();

  void node_serialize(Set<StringRefNull> &used_libraries,
                      std::stringstream &eval_ss,
                      const GPUNode *node);
  void diffusion_scope_serialize(Set<StringRefNull> &used_libraries,
                                 std::stringstream &eval_ss,
                                 GPUNodeTag tree_tag,
                                 const GPUNode *node);
  bool serialize_scope(Set<StringRefNull> &used_libraries,
                       std::stringstream &eval_ss,
                       GPUNodeTag tree_tag,
                       const GPUNode *scope_owner);
  GPUGraphOutput graph_serialize(GPUNodeTag tree_tag,
                                 GPUNodeLink *output_link,
                                 const char *output_default = nullptr);
  GPUGraphOutput graph_serialize(GPUNodeTag tree_tag);
};

}  // namespace blender::gpu::shader
