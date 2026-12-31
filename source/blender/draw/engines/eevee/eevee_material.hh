/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#pragma once

#include "DNA_material_types.h"
#include "DNA_pointcloud_types.h"

#include "DRW_render.hh"

#include "BLI_enum_flags.hh"
#include "BLI_hash.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_vector.hh"

#include "GPU_material.hh"
#include "NOD_shader.h"
#include "NOD_npr_capture.hh"

#include "draw_pass.hh"

#include "eevee_material_shared.hh"
#include "eevee_shader.hh"
#include "eevee_sync.hh"

namespace blender {

struct bNodeSocketValueFloat;
struct bNodeSocketValueRGBA;

namespace eevee {

class Instance;

/* -------------------------------------------------------------------- */
/** \name MaterialKey
 *
 * \{ */

static inline bool geometry_type_has_surface(eMaterialGeometry geometry_type)
{
  return geometry_type < MAT_GEOM_VOLUME || geometry_type == MAT_GEOM_WORLD_SURFACE;
}

static inline bool geometry_type_is_mesh(eMaterialGeometry geometry_type)
{
  return ELEM(geometry_type, MAT_GEOM_MESH, MAT_GEOM_MESH_TESS);
}

/**
 * Return true if the material is tessellated and tessellation is supported by the GPU backend.
 */
bool material_tessellation_settings_get(blender::Material *mat,
                                        ShaderTessellationSettings &r_settings);
bool material_output_has_depth_offset(bNodeTree *nodetree);
bool material_depth_offset_uses_lights(GPUMaterial *gpumat);
bool material_node_trees_use_outline_control(const bNodeTree *nodetree, const bNodeTree *npr_tree);
bool material_node_trees_use_hardware_shadow_query(const bNodeTree *nodetree,
                                                   const bNodeTree *npr_tree);
bool material_node_tree_is_forward_shadow_independent(const bNodeTree *nodetree,
                                                      const bNodeTree *npr_tree,
                                                      bool has_depth_offset);

/** Evaluated node-tree properties. Owned by one MaterialModule sync, never shared across frames.
 */
struct MaterialNodeTreeInfo {
  ShaderTessellationSettings tessellation = {};
  bNodeTree *npr_tree = nullptr;
  const bNode *pt_output_override = nullptr;
  int local_image_id = 0;
  bNodeTree *capture_tree = nullptr;
  std::shared_ptr<const nodes::npr::Plan> capture_plan;
  Span<const GPUMaterialAttribute *> local_attributes;
  bool has_tessellation = false;
  bool uses_outline_control = false;
  bool uses_hardware_shadow_query = false;
  bool forward_shadow_independent = false;
  bool has_depth_offset = false;
  bool has_outline_shell = false;
  bool uses_forward_mesh_surface = false;
  float outline_shell_bounds_inflation = 0.0f;

  bool uses_forward_pipeline(const blender::Material &material) const
  {
    return material.surface_render_method == MA_SURFACE_METHOD_FORWARD ||
           (!uses_outline_control && (!material_depth_write_get(material) ||
                                      material_ztest_mode_get(material) != MA_ZTEST_LESS_EQUAL));
  }
};

enum eMaterialDisplacement {
  MAT_DISPLACEMENT_BUMP = 0,
  MAT_DISPLACEMENT_VERTEX_WITH_BUMP,
};

static inline eMaterialDisplacement to_displacement_type(int displacement_method)
{
  switch (displacement_method) {
    case MA_DISPLACEMENT_DISPLACE:
      /* Currently unsupported. Revert to vertex displacement + bump. */
      ATTR_FALLTHROUGH;
    case MA_DISPLACEMENT_BOTH:
      return MAT_DISPLACEMENT_VERTEX_WITH_BUMP;
    default:
      return MAT_DISPLACEMENT_BUMP;
  }
}

enum eMaterialThickness {
  /* These maps directly to thickness mode. */
  MAT_THICKNESS_SPHERE = 0,
  MAT_THICKNESS_SLAB,
};

static inline eMaterialThickness to_thickness_type(int thickness_mode)
{
  switch (thickness_mode) {
    case MA_THICKNESS_SLAB:
      return MAT_THICKNESS_SLAB;
    default:
      return MAT_THICKNESS_SPHERE;
  }
}

static inline void material_type_from_shader_uuid(uint64_t shader_uuid,
                                                  eMaterialPipeline &pipeline_type,
                                                  eMaterialGeometry &geometry_type,
                                                  eMaterialDisplacement &displacement_type,
                                                  eMaterialThickness &thickness_type,
                                                  eMaterialProbe &probe_capture,
                                                  bool &transparent_shadows,
                                                  bool &use_outline,
                                                  bool &depth_offset_affect_lighting,
                                                  bool &outline_shell)
{
  const uint64_t geometry_mask = ((1u << 4u) - 1u);
  const uint64_t pipeline_mask = ((1u << 5u) - 1u);
  const uint64_t thickness_mask = ((1u << 1u) - 1u);
  const uint64_t displacement_mask = ((1u << 1u) - 1u);
  const uint64_t probe_mask = ((1u << 2u) - 1u);
  geometry_type = static_cast<eMaterialGeometry>(shader_uuid & geometry_mask);
  pipeline_type = static_cast<eMaterialPipeline>((shader_uuid >> 4u) & pipeline_mask);
  displacement_type = static_cast<eMaterialDisplacement>((shader_uuid >> 9u) & displacement_mask);
  thickness_type = static_cast<eMaterialThickness>((shader_uuid >> 10u) & thickness_mask);
  probe_capture = static_cast<eMaterialProbe>((shader_uuid >> 11u) & probe_mask);
  transparent_shadows = (shader_uuid >> 13u) & 1u;
  use_outline = (shader_uuid >> 14u) & 1u;
  depth_offset_affect_lighting = (shader_uuid >> 15u) & 1u;
  outline_shell = (shader_uuid >> 16u) & 1u;
}

/* Material shader_uuid bit layout (bits 0..32). Graph keys live in GPUMaterial::graph_key. */
static constexpr uint32_t MAT_UUID_EXTRA_SHIFT = 25u;
static constexpr uint32_t MAT_UUID_STENCIL_BIT = MAT_UUID_EXTRA_SHIFT + 0u;
static constexpr uint32_t MAT_UUID_TESS_NORMAL_BIT = MAT_UUID_EXTRA_SHIFT + 1u;
static constexpr uint32_t MAT_UUID_HW_SHADOW_BIT = MAT_UUID_EXTRA_SHIFT + 2u;
static constexpr uint32_t MAT_UUID_DECAL_MASK_SHIFT = MAT_UUID_EXTRA_SHIFT + 3u;
static constexpr uint32_t MAT_UUID_DECAL_MASK_BITS = 6u;
static constexpr uint64_t MAT_UUID_DECAL_MASK = ((uint64_t(1) << MAT_UUID_DECAL_MASK_BITS) - 1u);
static_assert(MAT_UUID_DECAL_MASK_SHIFT + MAT_UUID_DECAL_MASK_BITS <= 64u,
              "Material shader UUID layout exceeds 64 bits");

static inline uint64_t shader_uuid_from_material_type(
    eMaterialPipeline pipeline_type,
    eMaterialGeometry geometry_type,
    eMaterialDisplacement displacement_type = MAT_DISPLACEMENT_BUMP,
    eMaterialThickness thickness_type = MAT_THICKNESS_SPHERE,
    eMaterialProbe probe_capture = MAT_PROBE_NONE,
    char blend_flags = 0,
    bool use_outline = true,
    bool depth_offset_affect_lighting = false,
    uint64_t extra_key = 0,
    bool outline_shell = false)
{
  BLI_assert(int64_t(displacement_type) < (1 << 1));
  BLI_assert(int64_t(thickness_type) < (1 << 1));
  BLI_assert(int64_t(probe_capture) < (1 << 2));
  BLI_assert(int64_t(geometry_type) < (1 << 4));
  BLI_assert(int64_t(pipeline_type) < (1 << 5));
  uint64_t transparent_shadows = blend_flags & MA_BL_TRANSPARENT_SHADOW ? 1 : 0;
  uint64_t blend_flag_bits = uint64_t(static_cast<unsigned char>(blend_flags));

  uint64_t uuid;
  uuid = geometry_type;
  uuid |= pipeline_type << 4;
  uuid |= displacement_type << 9;
  uuid |= thickness_type << 10;
  uuid |= uint64_t(probe_capture) << 11;
  uuid |= transparent_shadows << 13;
  uuid |= uint64_t(use_outline) << 14;
  uuid |= uint64_t(depth_offset_affect_lighting) << 15;
  uuid |= uint64_t(outline_shell) << 16;
  /* Keep the full blend flag in the shader key. Beyond transparent shadows, flags such as
   * raytraced transmission affect prepass replacement and auxiliary passes. */
  uuid |= blend_flag_bits << 17;
  /* Higher bits are intentionally ignored by material_type_from_shader_uuid(). They hold
   * decodable material options (stencil, tessellation normal, hardware shadows, decal mask). */
  uuid |= extra_key << MAT_UUID_EXTRA_SHIFT;
  return uuid;
}

enum eClosureBits : uint32_t {
  CLOSURE_NONE = 0u,
  CLOSURE_DIFFUSE = (1u << 0u),
  CLOSURE_SSS = (1u << 1u),
  CLOSURE_REFLECTION = (1u << 2u),
  CLOSURE_REFRACTION = (1u << 3u),
  CLOSURE_TRANSLUCENT = (1u << 4u),
  CLOSURE_TRANSPARENCY = (1u << 8u),
  CLOSURE_EMISSION = (1u << 9u),
  CLOSURE_HOLDOUT = (1u << 10u),
  CLOSURE_VOLUME = (1u << 11u),
  CLOSURE_AMBIENT_OCCLUSION = (1u << 12u),
  CLOSURE_SHADER_TO_RGBA = (1u << 13u),
  CLOSURE_CLEARCOAT = (1u << 14u),

  CLOSURE_TRANSMISSION = CLOSURE_SSS | CLOSURE_REFRACTION | CLOSURE_TRANSLUCENT,
};
ENUM_OPERATORS(eClosureBits)

static inline eClosureBits shader_closure_bits_from_flag(const GPUMaterial *gpumat)
{
  eClosureBits closure_bits = eClosureBits(0);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_DIFFUSE)) {
    closure_bits |= CLOSURE_DIFFUSE;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT)) {
    closure_bits |= CLOSURE_TRANSPARENCY;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSLUCENT)) {
    closure_bits |= CLOSURE_TRANSLUCENT;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_EMISSION)) {
    closure_bits |= CLOSURE_EMISSION;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_GLOSSY)) {
    closure_bits |= CLOSURE_REFLECTION;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_COAT)) {
    closure_bits |= CLOSURE_CLEARCOAT;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SUBSURFACE)) {
    closure_bits |= CLOSURE_SSS;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_REFRACT)) {
    closure_bits |= CLOSURE_REFRACTION;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_HOLDOUT)) {
    closure_bits |= CLOSURE_HOLDOUT;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_AO)) {
    closure_bits |= CLOSURE_AMBIENT_OCCLUSION;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_TO_RGBA)) {
    closure_bits |= CLOSURE_SHADER_TO_RGBA;
  }
  return closure_bits;
}

/* Count the number of closure bins required for the given combination of closure types. */
static inline int to_gbuffer_bin_count(const eClosureBits closure_bits)
{
  int closure_data_slots = 0;
  if (closure_bits & CLOSURE_DIFFUSE) {
    if ((closure_bits & CLOSURE_TRANSLUCENT) && !(closure_bits & CLOSURE_CLEARCOAT)) {
      /* Special case to allow translucent with diffuse without noise.
       * Revert back to noise if clear coat is present. */
      closure_data_slots |= (1 << 2);
    }
    else {
      closure_data_slots |= (1 << 0);
    }
  }
  if (closure_bits & CLOSURE_SSS) {
    closure_data_slots |= (1 << 0);
  }
  if (closure_bits & CLOSURE_REFRACTION) {
    closure_data_slots |= (1 << 0);
  }
  if (closure_bits & CLOSURE_TRANSLUCENT) {
    closure_data_slots |= (1 << 0);
  }
  if (closure_bits & CLOSURE_REFLECTION) {
    closure_data_slots |= (1 << 1);
  }
  if (closure_bits & CLOSURE_CLEARCOAT) {
    closure_data_slots |= (1 << 2);
  }
  return count_bits_i(closure_data_slots);
};

static inline eMaterialGeometry to_pointcloud_material_geometry(const Object *ob)
{
  BLI_assert(ob->type == OB_POINTCLOUD);
  PointCloud &pointcloud = DRW_object_get_data_for_drawing<PointCloud>(*ob);
  return pointcloud.type == PointCloudType::GSplat ? MAT_GEOM_GSPLAT : MAT_GEOM_POINTCLOUD;
}

static inline eMaterialGeometry to_material_geometry(const Object *ob)
{
  switch (ob->type) {
    case OB_CURVES:
      return MAT_GEOM_CURVES;
    case OB_VOLUME:
      return MAT_GEOM_VOLUME;
    case OB_POINTCLOUD:
      /* Special case: GSplats have their own shader under the same object type for now. */
      return to_pointcloud_material_geometry(ob);
    default:
      return MAT_GEOM_MESH;
  }
}

static inline bool pipeline_uses_material_ztest(eMaterialPipeline pipeline_type)
{
  return ELEM(pipeline_type,
              MAT_PIPE_PREPASS_DEFERRED,
              MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
              MAT_PIPE_PREPASS_FORWARD,
              MAT_PIPE_PREPASS_FORWARD_VELOCITY,
              MAT_PIPE_PREPASS_PLANAR,
              MAT_PIPE_PREPASS_OVERLAP,
              MAT_PIPE_FORWARD);
}

static inline bool pipeline_uses_material_write_state(eMaterialPipeline pipeline_type)
{
  return ELEM(pipeline_type,
              MAT_PIPE_PREPASS_DEFERRED,
              MAT_PIPE_PREPASS_DEFERRED_VELOCITY,
              MAT_PIPE_PREPASS_FORWARD,
              MAT_PIPE_PREPASS_FORWARD_VELOCITY,
              MAT_PIPE_PREPASS_PLANAR,
              MAT_PIPE_PREPASS_OVERLAP,
              MAT_PIPE_DEFERRED,
              MAT_PIPE_DEFERRED_NPR,
              MAT_PIPE_FORWARD);
}

/**
 * Explicit render state used to configure a surface pass, decoupled from which
 * Material DNA fields it originates from (regular surface or outline shell).
 */
struct SurfaceDrawState {
  eMaterialCullMethod cull_method;
  eMaterialZTestMode ztest_mode;
  bool color_write;
  bool depth_write;
  /* Skips body-only stencil and Outline Control behavior, but shares its refraction layer. */
  bool is_outline_shell;
};

static inline SurfaceDrawState surface_draw_state_body(const blender::Material &mat)
{
  return {material_surface_cull_method_get(mat),
          material_ztest_mode_get(mat),
          material_color_write_get(mat),
          material_depth_write_get(mat),
          false};
}

static inline SurfaceDrawState surface_draw_state_outline_shell(const blender::Material &mat)
{
  return {material_outline_shell_cull_method_get(mat),
          material_outline_shell_ztest_mode_get(mat),
          true,
          mat.outline_shell_depth_write != 0 &&
              mat.outline_shell_transparency_method != MA_OUTLINE_SHELL_BLENDED,
          true};
}

/**
 * Unique key to identify each material in the hash-map.
 * This is above the shader binning.
 */
struct MaterialKey {
  blender::Material *mat;
  uint64_t options;
  uint32_t stencil_options;
  short stencil_order;

  MaterialKey(blender::Material *mat_,
              eMaterialGeometry geometry,
              eMaterialPipeline pipeline,
              short visibility_flags,
              short refraction_layer,
              bool use_outline,
              bool npr_refraction_background = false)
      : mat(mat_)
  {
    options = shader_uuid_from_material_type(pipeline,
                                             geometry,
                                             to_displacement_type(mat_->displacement_method),
                                             to_thickness_type(mat_->thickness_mode),
                                             MAT_PROBE_NONE,
                                             mat_->blend_flag,
                                             use_outline,
                                             mat_->depth_offset_affect_lighting != 0);
    options = (options << 1) | (visibility_flags & OB_HIDE_CAMERA ? 0 : 1);
    options = (options << 1) | (visibility_flags & OB_HIDE_SHADOW ? 0 : 1);
    options = (options << 1) | (visibility_flags & OB_HIDE_PROBE_CUBEMAP ? 0 : 1);
    options = (options << 1) | (visibility_flags & OB_HIDE_PROBE_PLANAR ? 0 : 1);
    options = (options << 1) | (visibility_flags & OB_HIDE_RAYCAST ? 0 : 1);
    options = (options << 1) | uint64_t(npr_refraction_background);
    options = (options << 16) | uint16_t(refraction_layer);
    options = (options << 3) | uint64_t(material_ztest_mode_get(*mat_));
    options = (options << 1) | uint64_t(material_color_write_get(*mat_));
    options = (options << 1) | uint64_t(material_depth_write_get(*mat_));
    options = (options << 2) | uint64_t(mat_->stencil_mode);
    const uint64_t stencil_enabled = mat_->stencil_enabled != 0;
    stencil_order = stencil_enabled ? mat_->stencil_order : 0;
    stencil_options = uint32_t(stencil_enabled);
    stencil_options = (stencil_options << 4) |
                      (stencil_enabled ? uint32_t(mat_->stencil_reference & 0x0F) : 0);
    stencil_options = (stencil_options << 4) |
                      (stencil_enabled ? uint32_t(mat_->stencil_read_mask & 0x0F) : 0);
    stencil_options = (stencil_options << 4) |
                      (stencil_enabled ? uint32_t(mat_->stencil_write_mask & 0x0F) : 0);
    stencil_options = (stencil_options << 3) |
                      (stencil_enabled ? uint32_t(mat_->stencil_test & 0x07) : 0);
    stencil_options = (stencil_options << 3) |
                      (stencil_enabled ? uint32_t(mat_->stencil_pass_op & 0x07) : 0);
    stencil_options = (stencil_options << 3) |
                      (stencil_enabled ? uint32_t(mat_->stencil_fail_op & 0x07) : 0);
    stencil_options = (stencil_options << 3) |
                      (stencil_enabled ? uint32_t(mat_->stencil_zfail_op & 0x07) : 0);
  }

  uint64_t hash() const
  {
    return blender::get_default_hash(mat, options, stencil_options, stencil_order);
  }

  bool operator==(const MaterialKey &k) const
  {
    return (mat == k.mat) && (options == k.options) && (stencil_options == k.stencil_options) &&
           (stencil_order == k.stencil_order);
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name ShaderKey
 *
 * \{ */

/**
 * Key used to find the sub-pass that already renders objects with the same shader.
 * This avoids the cost associated with shader switching.
 * This is below the material binning.
 * Should only include pipeline options that are not baked in the shader itself.
 */
struct ShaderKey {
  gpu::Shader *shader;
  uint64_t options;

  ShaderKey(GPUMaterial *gpumat,
            blender::Material *blender_mat,
            eMaterialPipeline pipeline_type,
            eMaterialProbe probe_capture,
            short refraction_layer,
            bool hide_from_raycast,
            const SurfaceDrawState &state,
            bool npr_refraction_background = false)
  {
    shader = GPU_material_get_shader(gpumat);
    options = uint64_t(shader_closure_bits_from_flag(gpumat));
    options = (options << 8) | blender_mat->blend_flag;
    options = (options << 2) | uint64_t(state.cull_method);
    options = (options << 3) |
              uint64_t(pipeline_uses_material_ztest(pipeline_type) ? state.ztest_mode :
                                                                     MA_ZTEST_LESS_EQUAL);
    const bool use_material_write_state = (probe_capture == MAT_PROBE_NONE) &&
                                          pipeline_uses_material_write_state(pipeline_type);
    options = (options << 1) | uint64_t(use_material_write_state ? state.color_write : true);
    options = (options << 1) | uint64_t(use_material_write_state ? state.depth_write : true);
    options = (options << 2) | uint64_t(probe_capture);
    options = (options << 16) | uint16_t(refraction_layer);
    options = (options << 1) | (hide_from_raycast ? 1 : 0);
    options = (options << 1) | (state.is_outline_shell ? 1 : 0);
    options = (options << 1) | uint64_t(npr_refraction_background);
  }

  uint64_t hash() const
  {
    return uint64_t(shader) + options;
  }

  bool operator==(const ShaderKey &k) const
  {
    return (shader == k.shader) && (options == k.options);
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Material
 *
 * \{ */

struct MaterialPass {
  GPUMaterial *gpumat = nullptr;
  PassMain::Sub *sub_pass = nullptr;
  bool casts_shadow = false;
};

struct Material {
  bNodeTree *local_image_tree = nullptr;
  int local_image_id = 0;
  bool is_alpha_blend_transparent;
  bool is_outline_shell_blended;
  bool has_outline_shell_transparent_shadows;
  bool uses_shell_self_occlusion = false;
  bool has_transparent_shadows;
  bool has_surface;
  bool has_volume;
  bool uses_outline_control;
  /* Snapshot while the pass GPUMaterial pointers are valid during material sync. */
  bool telemetry_uses_npr;
  bool telemetry_uses_raycast;
  bool telemetry_uses_glsl_function;
  MaterialPass shadow;
  MaterialPass shading;
  GPUMaterial *pt_surface = nullptr;
  MaterialPass npr;
  MaterialPass prepass;
  MaterialPass stencil;
  MaterialPass stencil_writer_surface;
  MaterialPass outline_shell_prepass;
  MaterialPass outline_shell_shading;
  MaterialPass outline_shell_shadow;
  MaterialPass outline_shell_self_depth;
  /* Absolute unlinked Strength value of the Outline Shell Output node.
   * Used to inflate the object bounds for vertex offsets. */
  float outline_shell_bounds_inflation;
  /* Lattice resolution budget (#node_shader_tessellation_expansion). Zero if not tessellated.
   * The per-object material copy may reduce this using a conservative bound on edge LOD.
   * Passes using #MAT_GEOM_MESH_TESS shaders expand each triangle into level^2 triangles. */
  int tessellation_level;
  /* Screen-edge LOD depends on projection/resolution; distance LOD only on position. */
  bool tessellation_view_dependent;
  bool tessellation_position_dependent;
  /* These pipelines need a sub-pass per object/instance, so the returned sub_pass for these are
   * always null and the sub-pass creation is handled directly by the SyncModule.
   * Note that this also applies to the shading MaterialPass in the case of alpha-blended
   * materials. */
  MaterialPass overlap_masking;
  MaterialPass outline_occlusion;
  MaterialPass outline_freestyle;
  MaterialPass capture;
  MaterialPass lightprobe_sphere_prepass;
  MaterialPass lightprobe_sphere_shading;
  MaterialPass lightprobe_sphere_npr;
  MaterialPass planar_probe_prepass;
  MaterialPass planar_probe_shading;
  MaterialPass planar_probe_npr;
  MaterialPass volume_occupancy;
  MaterialPass volume_material;
};

struct MaterialArray {
  Vector<Material> materials;
  Vector<GPUMaterial *> gpu_materials;
  Vector<GPUMaterial *> gpu_materials_npr;
  /* Aligned with gpu_materials; nullptr for slots without an Outline Shell Output node. */
  Vector<GPUMaterial *> gpu_materials_outline_shell;
};

class MaterialModule {
 public:
  blender::Material *diffuse_mat;
  blender::Material *metallic_mat;
  blender::Material *default_surface;
  blender::Material *default_volume;

  blender::Material *material_override = nullptr;

  int64_t queued_shaders_count = 0;
  int64_t queued_textures_count = 0;
  int64_t queued_optimize_shaders_count = 0;

  bool material_time_changed = true;
  float material_frame = 0;
  float material_time = 0;

 private:
  Instance &inst_;
  bool has_time_dependent_materials_ = false;
  bool has_planar_probe_reader_ = false;
  bool guide_depth_uses_lights_ = false;

  Map<MaterialKey, Material> material_map_;
  Map<const blender::Material *, MaterialNodeTreeInfo> node_tree_info_;
  /* Evaluated NPR trees can have session_uid == 0. Index the active trees per sync. */
  VectorSet<const bNodeTree *> local_image_trees_;
  Map<const bNodeTree *, std::shared_ptr<const nodes::npr::Plan>> capture_plans_;
  int64_t node_tree_info_hits_ = 0;
  int64_t skipped_material_slots_ = 0;
  Map<ShaderKey, PassMain::Sub *> shader_map_;
  Set<blender::Material *> depth_offset_shadow_disabled_mats_;
  Set<blender::Material *> current_depth_offset_shadow_disabled_mats_;

  MaterialArray material_array_;

  blender::Material *error_mat_;

  uint64_t gpu_pass_last_update_ = 0;
  uint64_t gpu_pass_next_update_ = 0;
  uint64_t expression_sync_epoch_ = 0;
  std::string expression_context_key_;
  std::weak_ptr<const void> expression_context_owner_;

 public:
  MaterialModule(Instance &inst);
  ~MaterialModule();

  void begin_sync();
  void end_sync();
  void expression_diagnostics_begin_sync();
  void expression_diagnostics_publish(GPUMaterial *material) const;
  GPUMaterial *shadow_shader_get(blender::Material *material,
                                 eMaterialPipeline pipeline,
                                 bool outline_shell = false);
  bool has_time_dependent_materials() const
  {
    return has_time_dependent_materials_;
  }

  bool has_planar_probe_reader() const
  {
    return has_planar_probe_reader_;
  }

  bool guide_depth_uses_lights() const
  {
    return guide_depth_uses_lights_;
  }
  int npr_material_count() const;
  int raycast_material_count() const;
  int glsl_function_material_count() const;
  bool has_visible_outline_materials() const;
  bool material_uses_outline_control(const blender::Material *material);
  const MaterialNodeTreeInfo &node_tree_info_get(const blender::Material *material);
  int64_t node_tree_info_count() const
  {
    return node_tree_info_.size();
  }
  int64_t node_tree_info_hits() const
  {
    return node_tree_info_hits_;
  }
  int64_t skipped_material_slots() const
  {
    return skipped_material_slots_;
  }

  /**
   * Returned Material references are valid until the next call to this function or material_get().
   */
  MaterialArray &material_array_get(const ObjectHandle &ob_handle,
                                    bool has_motion,
                                    bool use_tessellation = true);
  /**
   * Returned Material references are valid until the next call to this function or
   * material_array_get().
   */
  Material material_get(const ObjectHandle &ob_handle,
                        bool has_motion,
                        int mat_nr,
                        eMaterialGeometry geometry_type);

  /* Push unloaded textures used by this material to the texture loading queue. */

  /* Request default materials and return DEFAULT_MATERIALS if they are compiled. */
  ShaderGroups default_materials_load_async()
  {
    return default_materials_load(false);
  }
  ShaderGroups default_materials_wait_ready()
  {
    return default_materials_load(true);
  }

 private:
  Material &material_sync(const ObjectHandle &ob_handle,
                          blender::Material *blender_mat,
                          eMaterialGeometry geometry_type,
                          bool has_motion);

  /** Return correct material or empty default material if slot is empty. */
  blender::Material *material_from_slot(Object *ob, int slot);
  MaterialPass material_pass_get(Object *ob,
                                 blender::Material *blender_mat,
                                 eMaterialPipeline pipeline_type,
                                 eMaterialGeometry geometry_type,
                                 eMaterialProbe probe_capture = MAT_PROBE_NONE,
                                 bool register_pass = true,
                                 const SurfaceDrawState *state = nullptr,
                                 bool outline_shell = false,
                                 bool stencil_marker = false,
                                 bool stencil_writer_surface = false);
  MaterialPass stencil_writer_surface_get(Object *ob,
                                          blender::Material *material,
                                          eMaterialGeometry geometry_type);

  ShaderGroups default_materials_load(bool block_until_ready = false);
};

/** \} */

}  // namespace eevee
}  // namespace blender
