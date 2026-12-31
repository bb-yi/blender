/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shader module that manage shader libraries, deferred compilation,
 * and static shader usage.
 */

#pragma once

#include <array>

#include "BLI_enum_flags.hh"
#include "BLI_map.hh"
#include "BLI_mutex.hh"

#include "DRW_render.hh"
#include "GPU_material.hh"
#include "GPU_shader.hh"

#include "eevee_material_shared.hh"

namespace blender {
struct Light;
struct Material;
}

namespace blender::eevee {

struct MaterialNodeTreeInfo;
struct NPRShaderOptions;

using StaticShader = gpu::StaticShader;

enum class eLightShaderPipeline {
  Surface = 0,
  Front,
  Bake,
  Volume,
  Surfel,
  Uniform,
};

/* Keep alphabetical order and clean prefix. */
enum eShaderType {
  AMBIENT_OCCLUSION_PASS = 0,
  BAKE_LIGHT_SHADER_SURFACE,

  FILM_COPY,
  FILM_COMP,
  FILM_COMP_LINEAR,
  FILM_PRE_FX_CAPTURE,
  FILM_COMP_PANORAMIC,
  FILM_COMP_LINEAR_PANORAMIC,
  FILM_CRYPTOMATTE_POST,
  FILM_FRAG,
  FILM_PASS_CONVERT_COMBINED,
  FILM_PASS_CONVERT_COMBINED_32,
  FILM_PASS_CONVERT_DEPTH,
  FILM_PASS_CONVERT_VALUE,
  FILM_PASS_CONVERT_COLOR,
  FILM_PASS_CONVERT_CRYPTOMATTE,
  DLSS5_COLOR_CONVERT,
  DLSS_SR_PREPARE,
  DLSS5_HDR_RECONSTRUCT,
  DLSS5_DEPTH_CONVERT,
  DLSS5_VELOCITY_CONVERT,
  FILTER_GRAPH_INPUT_COPY,
  FILTER_GRAPH_VECTOR,
  FILTER_GRAPH_IMAGE_IMPORT,
  FILTER_GRAPH_OBJECT_MASK,
  FILTER_GRAPH_SDF_SEED,
  FILTER_GRAPH_SDF_FLOOD,
  FILTER_GRAPH_EXTEND,
  FILTER_GRAPH_SDF_DISTANCE,
  FILTER_GRAPH_RESOLVE,

  GEOMETRY_LINES_ACCUMULATE,
  GEOMETRY_LINES_COMPOSITE,
  GEOMETRY_LINES_DRAW,
  GEOMETRY_LINES_DRAW_SAMPLES,
  GEOMETRY_LINES_EXPAND,
  GEOMETRY_LINES_MASK_RESOLVE,
  GEOMETRY_LINES_MASK_RESOLVE_SAMPLES,
  GEOMETRY_LINES_PRESENT,

  DEFERRED_AOV_CLEAR,
  DEFERRED_CAPTURE_EVAL,
  DEFERRED_COMBINE,
  DEFERRED_LIGHT_SINGLE,
  DEFERRED_LIGHT_DOUBLE,
  DEFERRED_LIGHT_TRIPLE,
  OUTLINE_DETECT,
  OUTLINE_DETECT_CACHED,
  OUTLINE_DETECT_SCALED,
  OUTLINE_DETECT_SCALED_CACHED,
  OUTLINE_CLASSIFY,
  OUTLINE_DISPATCH,
  SCREEN_DISPLACE_SCATTER,
  SCREEN_DISPLACE_RESOLVE,
  OUTLINE_JFA_INIT,
  OUTLINE_JFA_INIT_PACKED,
  OUTLINE_FACTOR_BLUR,
  OUTLINE_FACTOR_BLUR_SCALED,
  OUTLINE_JFA_STEP,
  OUTLINE_JFA_STEP_PACKED,
  OUTLINE_JFA_STEP_VISIBLE,
  OUTLINE_JFA_STEP_VISIBLE_PACKED,
  OUTLINE_RESOLVE,
  OUTLINE_RESOLVE_PACKED,
  OUTLINE_RESOLVE_SCALED,
  OUTLINE_RESOLVE_SCALED_PACKED,
  OUTLINE_UPSAMPLE,
  DEFERRED_PLANAR_EVAL,
  DEFERRED_THICKNESS_AMEND,
  DEFERRED_TILE_CLASSIFY,
  DEFERRED_TILE_CLASSIFY_FALLBACK,

  DEBUG_GBUFFER,
  DEBUG_SURFELS,
  DEBUG_IRRADIANCE_GRID,

  DISPLAY_PROBE_VOLUME,
  DISPLAY_PROBE_SPHERE,
  DISPLAY_PROBE_PLANAR,

  DOF_BOKEH_LUT,
  DOF_DOWNSAMPLE,
  DOF_FILTER,
  DOF_GATHER_BACKGROUND_LUT,
  DOF_GATHER_BACKGROUND,
  DOF_GATHER_FOREGROUND_LUT,
  DOF_GATHER_FOREGROUND,
  DOF_GATHER_HOLE_FILL,
  DOF_REDUCE,
  DOF_RESOLVE_LUT,
  DOF_RESOLVE,
  DOF_SCATTER,
  DOF_SETUP,
  DOF_STABILIZE,
  DOF_TILES_DILATE_MINABS,
  DOF_TILES_DILATE_MINMAX,
  DOF_TILES_FLATTEN,

  HIZ_UPDATE,
  HIZ_UPDATE_LAYER,
  HIZ_DEBUG,

  FAST_GI_DENOISE,
  FAST_GI_RESOLVE,
  FAST_GI_SCAN,
  FAST_GI_SETUP,
  FAST_GI_TEMPORAL,

  LIGHT_CULLING_DEBUG,
  LIGHT_CULLING_SELECT,
  LIGHT_CULLING_SORT,
  LIGHT_CULLING_TILE,
  LIGHT_CULLING_ZBIN,
  LIGHT_SHAPE_DISPLAY,
  LIGHT_SHADOW_SETUP,

  LIGHTPROBE_IRRADIANCE_BOUNDS,
  LIGHTPROBE_IRRADIANCE_OFFSET,
  LIGHTPROBE_IRRADIANCE_RAY,
  LIGHTPROBE_IRRADIANCE_LOAD,
  LIGHTPROBE_IRRADIANCE_WORLD,

  LOOKDEV_COPY_WORLD,
  LOOKDEV_DISPLAY,

  MOTION_BLUR_GATHER,
  MOTION_BLUR_TILE_DILATE,
  MOTION_BLUR_TILE_FLATTEN_RGBA,
  MOTION_BLUR_TILE_FLATTEN_RG,

  PATHTRACING_CAUSTICS,
  PATHTRACING_COMPOSITE,
  PATHTRACING_COMPONENTS,
  PATHTRACING_GBUF_UNPACK,
  PATHTRACING_NEEAT_RESOLVE,
  PATHTRACING_SHARC_RESOLVE,
  PATHTRACING_LIGHT_SHADERS,
  PATHTRACING_TAA,
  PATHTRACING_VALIDATION,
  PATHTRACING_WORLD,

  NATIVE_POSTFX_OUTPUT_EXTRACT,
  NATIVE_POSTFX_OUTPUT_PACK_COLOR,
  NATIVE_POSTFX_OUTPUT_PACK_VALUE,

  RAY_DENOISE_BILATERAL,
  RAY_DENOISE_SPATIAL,
  RAY_DENOISE_TEMPORAL,
  RAY_GENERATE,
  RAY_TILE_CLASSIFY,
  RAY_TILE_COMPACT,
  RAY_FORWARD_RECEIVERS,
  RAY_MATERIAL_SHADOW_COPY,
  RAY_RECEIVER_MASK,
  RAY_TRACE_FALLBACK,
  RAY_TRACE_PLANAR,
  RAY_TRACE_SCREEN,

  RENDERPASS_CLEAR,
  STENCIL_SNAPSHOT,
  RENDER_TEXTURE_EXTRACT_RGBA16F,
  RENDER_TEXTURE_EXTRACT_RGBA32F,
  RENDER_TEXTURE_EXTRACT_R16F,
  RENDER_TEXTURE_EXTRACT_R32F,
  RENDER_TEXTURE_EXPORT_COLOR,
  RENDER_TEXTURE_EXPORT_VALUE,

  STENCIL_VALUE_VISUALIZE,
  STENCIL_SNAPSHOT_VISUALIZE,

  SPHERE_PROBE_CONVOLVE,
  SPHERE_PROBE_IRRADIANCE,
  SPHERE_PROBE_REMAP,
  SPHERE_PROBE_SELECT,
  SPHERE_PROBE_SUNLIGHT,

  SHADOW_CLIPMAP_CLEAR,
  SHADOW_DEBUG,
  SHADOW_MASK_FILTER,
  SHADOW_MASK_FILTER_LAYERED,
  SHADOW_NODE_CACHE_RESOLVE,
  SHADOW_NODE_CACHE_RESOLVE_CLASSIFIED,
  SHADOW_PAGE_ALLOCATE,
  SHADOW_PAGE_CLEAR,
  SHADOW_MOMENT_SAT,
  SHADOW_PAGE_DEFRAG,
  SHADOW_PAGE_FREE,
  SHADOW_PAGE_MASK,
  SHADOW_PAGE_DILATE,
  SHADOW_TILEMAP_AMEND,
  SHADOW_TILEMAP_BOUNDS,
  SHADOW_TILEMAP_BOUNDS_STABILIZE,
  SHADOW_TILEMAP_FINALIZE,
  SHADOW_TILEMAP_RENDERMAP,
  SHADOW_TILEMAP_INIT,
  SHADOW_TILEMAP_TAG_UPDATE,
  SHADOW_TILEMAP_TAG_USAGE_BOUNDS,
  SHADOW_TILEMAP_TAG_UPDATE_PROPAGATE,
  SHADOW_TILEMAP_TAG_USAGE_OPAQUE,
  SHADOW_TILEMAP_TAG_USAGE_SURFELS,
  SHADOW_TILEMAP_TAG_USAGE_TRANSPARENT,
  SHADOW_TILEMAP_TAG_USAGE_VOLUME,
  SHADOW_VIEW_VISIBILITY,

  SUBSURFACE_CONVOLVE,
  SUBSURFACE_SETUP,

  SURFEL_CLUSTER_BUILD,
  SURFEL_LIGHT,
  SURFEL_LIST_BUILD,
  SURFEL_LIST_FLATTEN,
  SURFEL_LIST_PREFIX,
  SURFEL_LIST_PREPARE,
  SURFEL_LIST_SORT,
  SURFEL_RAY,

  TRANSPARENCY_RESOLVE,

  VERTEX_COPY,

  VOLUME_DIFFUSION_SEED,
  VOLUME_DIFFUSION_FILTER,
  VOLUME_INTEGRATION,
  VOLUME_OCCUPANCY_CONVERT,
  VOLUME_RESOLVE,
  NPR_LAYER_VOLUME,
  NPR_LOCAL_IMAGE,
  NPR_PREPARE,
  NPR_PREPARE_VALUE,
  NPR_PREPARE_VECTOR,
  NPR_REGION_MASK,
  NPR_TILES,
  VOLUME_SCATTER,
  VOLUME_SCATTER_FILTER,
  VOLUME_SCATTER_WITH_LIGHTS,
  VOLUME_SCATTER_WITH_HWRT,

  MAX_SHADER_TYPE,
};

/**
 * Bitmask representing the shader categories.
 * This allows the loading of certain parts of the engine to kick-in as soon as the shaders that
 * depends on it are compiled.
 */
enum ShaderGroups : uint64_t {
  NONE = 0,
  DEFERRED_LIGHTING_SHADERS = uint64_t(1) << 0,
  DEFERRED_CAPTURE_SHADERS = uint64_t(1) << 1,
  DEFERRED_PLANAR_SHADERS = uint64_t(1) << 2,
  DEPTH_OF_FIELD_SHADERS = uint64_t(1) << 3,
  HIZ_SHADERS = uint64_t(1) << 4,
  FAST_GI_SHADERS = uint64_t(1) << 5,
  LIGHT_CULLING_SHADERS = uint64_t(1) << 6,
  IRRADIANCE_BAKE_SHADERS = uint64_t(1) << 7,
  SPHERE_PROBE_SHADERS = uint64_t(1) << 8,
  SHADOW_SHADERS = uint64_t(1) << 9,
  AMBIENT_OCCLUSION_SHADERS = uint64_t(1) << 10,
  MOTION_BLUR_SHADERS = uint64_t(1) << 11,
  RAYTRACING_SHADERS = uint64_t(1) << 12,
  FILM_SHADERS = uint64_t(1) << 13,
  SUBSURFACE_SHADERS = uint64_t(1) << 14,
  SURFEL_SHADERS = uint64_t(1) << 15,
  VERTEX_COPY_SHADERS = uint64_t(1) << 16,
  VOLUME_EVAL_SHADERS = uint64_t(1) << 17,
  DEFAULT_MATERIALS = uint64_t(1) << 18,
  WORLD_SHADERS = uint64_t(1) << 19,
  MATERIAL_SHADERS = uint64_t(1) << 20,
  VOLUME_PROBE_SHADERS = uint64_t(1) << 21,
  FILTER_GRAPH_SHADERS = uint64_t(1) << 22,
  NODE_SHADOW_CACHE_SHADERS = uint64_t(1) << 23,
  SHADOW_MOMENT_SHADERS = uint64_t(1) << 24,
  HARDWARE_SHADOW_SHADERS = uint64_t(1) << 25,
  PATH_TRACING_SHADERS = uint64_t(1) << 26,
  VOLUME_HWRT_SHADERS = uint64_t(1) << 27,
  DEFERRED_GBUFFER_SHADERS = uint64_t(1) << 28,
  OUTLINE_SHADERS = uint64_t(1) << 29,
  FILM_RASTER_SHADERS = uint64_t(1) << 30,
  FILM_PANORAMIC_SHADERS = uint64_t(1) << 31,
  FILM_RENDER_PASS_SHADERS = uint64_t(1) << 32,
  RENDER_TEXTURE_SHADERS = uint64_t(1) << 33,
  DLSS5_SHADERS = uint64_t(1) << 34,
  PATH_TRACING_EXTRA_SHADERS = uint64_t(1) << 35,
  SHADOW_FILTER_SHADERS = uint64_t(1) << 36,
  SEQUENCE_TAA_SHADERS = uint64_t(1) << 37,
};
ENUM_OPERATORS(ShaderGroups)

enum eMaterialProbe {
  MAT_PROBE_NONE = 0,
  MAT_PROBE_REFLECTION,
  MAT_PROBE_PLANAR,
};

/**
 * Shader module. shared between instances.
 */
class ShaderModule {
 private:
  std::array<StaticShader, MAX_SHADER_TYPE> shaders_;
  ShaderGroups failed_shader_groups_ = ShaderGroups::NONE;

  Mutex mutex_;

  class SpecializationsKey {
   private:
    uint64_t hash_value_;

   public:
    SpecializationsKey(int render_buffers_shadow_id,
                       int shadow_ray_count,
                       int shadow_ray_step_count,
                       bool use_split_indirect,
                       bool use_lightprobe_eval,
                       bool use_hardware_rt_shadows,
                       bool use_transmission)
    {
      BLI_assert(render_buffers_shadow_id >= -1);
      BLI_assert(shadow_ray_count >= 1 && shadow_ray_count <= 4);
      BLI_assert(shadow_ray_step_count >= 1 && shadow_ray_step_count <= 16);
      BLI_assert(uint64_t(use_split_indirect) >= 0 && uint64_t(use_split_indirect) <= 1);
      hash_value_ = render_buffers_shadow_id + 1;
      hash_value_ = (hash_value_ << 2) | (shadow_ray_count - 1);
      hash_value_ = (hash_value_ << 4) | (shadow_ray_step_count - 1);
      hash_value_ = (hash_value_ << 1) | uint64_t(use_split_indirect);
      hash_value_ = (hash_value_ << 1) | uint64_t(use_lightprobe_eval);
      hash_value_ = (hash_value_ << 1) | uint64_t(use_hardware_rt_shadows);
      hash_value_ = (hash_value_ << 1) | uint64_t(use_transmission);
    }

    uint64_t hash() const
    {
      return hash_value_;
    }

    bool operator==(const SpecializationsKey &k) const
    {
      return hash_value_ == k.hash_value_;
    }
  };

  class ProbePipelineKey {
   private:
    uint64_t hash_value_;

   public:
    ProbePipelineKey(eShaderType shader, bool use_hardware_rt_shadows)
        : hash_value_((uint64_t(shader) << 1) | uint64_t(use_hardware_rt_shadows))
    {
    }

    uint64_t hash() const
    {
      return hash_value_;
    }

    bool operator==(const ProbePipelineKey &k) const
    {
      return hash_value_ == k.hash_value_;
    }
  };

  Map<SpecializationsKey, Vector<AsyncSpecializationHandle>> specialization_handles_;
  Map<ProbePipelineKey, AsyncSpecializationHandle> probe_pipeline_handles_;

  static gpu::StaticShaderCache<ShaderModule> &get_static_cache()
  {
    /** Shared shader module across all engine instances. */
    static gpu::StaticShaderCache<ShaderModule> static_cache;
    return static_cache;
  }

 public:
  ShaderModule();
  ~ShaderModule();

  /* Trigger async compilation for the given shaders groups. */
  ShaderGroups static_shaders_load_async(ShaderGroups request_bits,
                                         bool use_hardware_rt_shadows = false)
  {
    return static_shaders_load(request_bits, false, use_hardware_rt_shadows);
  }
  /* Wait for async compilation to finish for the given shaders groups.
   * If shaders are not scheduled to async compile, this will do blocking compilation. */
  ShaderGroups static_shaders_wait_ready(ShaderGroups request_bits,
                                         bool use_hardware_rt_shadows = false)
  {
    return static_shaders_load(request_bits, true, use_hardware_rt_shadows);
  }

  bool static_shaders_has_failed(ShaderGroups request_bits);

  bool request_specializations(bool block_until_ready,
                               int closure_count,
                               bool has_transmission,
                               int render_buffers_shadow_id,
                               int shadow_ray_count,
                               int shadow_ray_step_count,
                               bool use_split_indirect,
                               bool use_lightprobe_eval,
                               bool use_hardware_rt_shadows);

  struct MaterialShaderRequest {
    eMaterialPipeline pipeline_type = MAT_PIPE_DEFERRED;
    eMaterialGeometry geometry_type = MAT_GEOM_MESH;
    eMaterialProbe probe_capture = MAT_PROBE_NONE;
    bool deferred_compilation = false;
    blender::Material *default_mat = nullptr;
    bool use_outline = true;
    bool outline_shell = false;
    const MaterialNodeTreeInfo *node_tree_info = nullptr;
    bool stencil_writer_surface = false;
    bool receive_decals = false;
    uint32_t npr_capture_stage = 0;
    int extra_inputs = 0;
    bool allow_hardware_shadows = false;
  };

  gpu::Shader *static_shader_get(eShaderType shader_type);
  GPUMaterial *material_shader_get(blender::Material *blender_mat,
                                   bNodeTree *nodetree,
                                   const MaterialShaderRequest &request);
  GPUMaterial *world_shader_get(blender::World *blender_world,
                                bNodeTree *nodetree,
                                eMaterialPipeline pipeline_type,
                                bool deferred_compilation);
  GPUMaterial *world_surface_shader_get(blender::World *world,
                                        bNodeTree *world_tree,
                                        blender::Material *surface_material,
                                        eMaterialPipeline pipeline_type,
                                        bool deferred_compilation = false);
  GPUMaterial *light_shader_get(blender::Light *blender_light,
                                bNodeTree *nodetree,
                                eLightShaderPipeline pipeline_type,
                                bool deferred_compilation);

  static gpu::TextureFormat npr_image_format(int format);
  void material_create_info_amend(GPUMaterial *mat,
                                  GPUCodegenOutput *codegen,
                                  const NPRShaderOptions &npr,
                                  bool allow_hardware_shadows = true);

  /** Only to be used by Instance constructor. */
  static ShaderModule *module_get();
  static void module_free();

 private:
  const char *static_shader_create_info_name_get(eShaderType shader_type);
  ShaderGroups static_shaders_load(ShaderGroups request_bits,
                                   bool block_until_ready,
                                   bool use_hardware_rt_shadows);
  void material_create_info_pipelines_amend(eMaterialGeometry geometry_type,
                                            eMaterialPipeline pipeline_type,
                                            eMaterialProbe probe_capture,
                                            const blender::Material *blender_mat,
                                            bool outline_shell,
                                            bool stencil_writer_surface,
                                            bool use_transparency,
                                            gpu::shader::ShaderCreateInfo &r_info);
};

}  // namespace blender::eevee
