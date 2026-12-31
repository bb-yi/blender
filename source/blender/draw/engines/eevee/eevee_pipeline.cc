/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shading passes contain draw-calls specific to shading pipelines.
 * They are to be shared across views.
 * This file is only for shading passes. Other passes are declared in their own module.
 */

#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BLI_bounds.hh"
#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"
#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include <cstdio>
#include <cstdlib>

#include "eevee_instance.hh"
#include "eevee_pipeline.hh"
#include "eevee_shadow.hh"

#include "GPU_debug.hh"

#include "draw_common.hh"

#include <cstdlib>

namespace blender::eevee {

static constexpr uint32_t world_surface_capture_mask = DRAW_CONTEXT_RENDER_TEXTURE_CAPTURE |
                                                       DRAW_CONTEXT_SPHERE_PROBE_CAPTURE |
                                                       DRAW_CONTEXT_PLANAR_PROBE_CAPTURE;

template<typename PassType>
static void bind_npr_shadow_surface(PassType &pass, Instance &inst, bool enabled)
{
  if (enabled) {
    pass.bind_texture(NPR_SHADOW_OBJECT_ID_TEX_SLOT, &inst.render_buffers.object_id_tx);
    pass.bind_texture(NPR_SHADOW_NORMAL_TEX_SLOT, &inst.render_buffers.prepass_normal_tx);
  }
}

static eMaterialCullMethod material_surface_cull_method(const blender::Material *material)
{
  return material != nullptr ? blender::material_surface_cull_method_get(*material) :
                               MA_SURFACE_CULL_NONE;
}

static float material_stencil_order(const blender::Material *material)
{
  return material != nullptr ? float(material->stencil_order) : 0.0f;
}

static bool material_color_write_enabled(const blender::Material *material)
{
  return material == nullptr || blender::material_color_write_get(*material);
}

static bool material_depth_write_enabled(const blender::Material *material)
{
  return material == nullptr || blender::material_depth_write_get(*material);
}

static DRWState material_write_state(const blender::Material *material,
                                     const bool color_default,
                                     const bool depth_default)
{
  DRWState state = DRW_STATE_NO_DRAW;
  if (color_default && material_color_write_enabled(material)) {
    state |= DRW_STATE_WRITE_COLOR;
  }
  if (depth_default && material_depth_write_enabled(material)) {
    state |= DRW_STATE_WRITE_DEPTH;
  }
  return state;
}

static DRWState surface_write_state(const SurfaceDrawState &draw_state,
                                    const bool color_default,
                                    const bool depth_default)
{
  DRWState state = DRW_STATE_NO_DRAW;
  if (color_default && draw_state.color_write) {
    state |= DRW_STATE_WRITE_COLOR;
  }
  if (depth_default && draw_state.depth_write) {
    state |= DRW_STATE_WRITE_DEPTH;
  }
  return state;
}

static DRWState material_surface_cull_state(const eMaterialCullMethod cull_method)
{
  switch (cull_method) {
    case MA_SURFACE_CULL_BACK:
      return DRW_STATE_CULL_BACK;
    case MA_SURFACE_CULL_FRONT:
      return DRW_STATE_CULL_FRONT;
    case MA_SURFACE_CULL_NONE:
    default:
      return DRW_STATE_NO_DRAW;
  }
}

static eMaterialZTestMode material_ztest_mode(const blender::Material *material)
{
  return material != nullptr ? blender::material_ztest_mode_get(*material) : MA_ZTEST_LESS_EQUAL;
}

static DRWState material_ztest_state(const eMaterialZTestMode ztest_mode,
                                     const DRWState default_depth_state)
{
  const bool default_is_greater = (default_depth_state & DRW_STATE_DEPTH_TEST_ENABLED) ==
                                  DRW_STATE_DEPTH_GREATER_EQUAL;
  switch (ztest_mode) {
    case MA_ZTEST_LESS:
      return default_is_greater ? DRW_STATE_DEPTH_GREATER : DRW_STATE_DEPTH_LESS;
    case MA_ZTEST_GREATER:
      return default_is_greater ? DRW_STATE_DEPTH_LESS : DRW_STATE_DEPTH_GREATER;
    case MA_ZTEST_GREATER_EQUAL:
      return default_is_greater ? DRW_STATE_DEPTH_LESS_EQUAL : DRW_STATE_DEPTH_GREATER_EQUAL;
    case MA_ZTEST_EQUAL:
      return DRW_STATE_DEPTH_EQUAL;
    case MA_ZTEST_NOT_EQUAL:
      return DRW_STATE_DEPTH_NOT_EQUAL;
    case MA_ZTEST_ALWAYS:
      return DRW_STATE_DEPTH_ALWAYS;
    case MA_ZTEST_NEVER:
      return DRW_STATE_DEPTH_NEVER;
    case MA_ZTEST_LESS_EQUAL:
    default:
      return default_depth_state & DRW_STATE_DEPTH_TEST_ENABLED;
  }
}

static DRWState material_ztest_state_replace(DRWState state,
                                             const eMaterialZTestMode ztest_mode,
                                             const DRWState default_depth_state)
{
  return (state & ~DRW_STATE_DEPTH_TEST_ENABLED) |
         material_ztest_state(ztest_mode, default_depth_state);
}

template<typename PassType>
static PassType *material_surface_cull_pass_get(PassType *double_sided_ps,
                                                PassType *back_cull_ps,
                                                PassType *front_cull_ps,
                                                const blender::Material *material)
{
  switch (material_surface_cull_method(material)) {
    case MA_SURFACE_CULL_BACK:
      return back_cull_ps;
    case MA_SURFACE_CULL_FRONT:
      return front_cull_ps;
    case MA_SURFACE_CULL_NONE:
    default:
      return double_sided_ps;
  }
}

static bool material_needs_front_light_shader_resources(const GPUMaterial *gpumat,
                                                        const eClosureBits closure_bits)
{
  /* The raw GLSL light flag is an early registration hint. The precise evaluated-light marker is
   * only available after the material create info has been amended. Native Light Accumulation
   * also uses the front light shader resources through the hybrid LightEvalIterator. */
  return (closure_bits & CLOSURE_SHADER_TO_RGBA) != 0 ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHTING) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
         GPU_material_has_glsl_light_shader_eval(gpumat) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS);
}

static bool material_uses_hybrid_pipeline(const GPUMaterial *gpumat)
{
  return GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_TO_RGBA) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_SCREENSPACE_INFO) ||
         GPU_material_has_glsl_light_shader_eval(gpumat) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS);
}

static bool material_needs_lightprobe_resources(const GPUMaterial *gpumat)
{
  return GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_LIGHTPROBE_ACCESS);
}

static void material_tag_shadow_resources(ShadowModule &shadows,
                                          GPUMaterial *gpumat,
                                          eMaterialPipeline pipeline)
{
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADOW_MOMENTS)) {
    shadows.tag_moment_sat_needed();
  }
  if (ELEM(pipeline, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD)) {
    if (GPU_material_has_node_soft_shadow(gpumat)) {
      shadows.tag_node_soft_shadow_needed();
    }
    if (GPU_material_has_shader_info_shadow_classification(gpumat)) {
      shadows.tag_caster_atlas_needed();
    }
  }
}

static DRWState material_stencil_drw_test_state(GPUStencilTest test)
{
  switch (test) {
    case GPU_STENCIL_ALWAYS:
      return DRW_STATE_STENCIL_ALWAYS;
    case GPU_STENCIL_EQUAL:
      return DRW_STATE_STENCIL_EQUAL;
    case GPU_STENCIL_NEQUAL:
      return DRW_STATE_STENCIL_NEQUAL;
    default:
      /* Full comparison is applied by state_stencil_test(). */
      return DRW_STATE_STENCIL_ALWAYS;
  }
}

static GPUStencilOpType material_stencil_op_type(eMaterialStencilOp op)
{
  switch (op) {
    case MA_STENCIL_OP_ZERO:
      return GPU_STENCIL_OP_ZERO;
    case MA_STENCIL_OP_REPLACE:
      return GPU_STENCIL_OP_REPLACE_VALUE;
    case MA_STENCIL_OP_INCREMENT_CLAMP:
      return GPU_STENCIL_OP_INCREMENT_CLAMP;
    case MA_STENCIL_OP_DECREMENT_CLAMP:
      return GPU_STENCIL_OP_DECREMENT_CLAMP;
    case MA_STENCIL_OP_INVERT:
      return GPU_STENCIL_OP_INVERT;
    case MA_STENCIL_OP_INCREMENT_WRAP:
      return GPU_STENCIL_OP_INCREMENT_WRAP;
    case MA_STENCIL_OP_DECREMENT_WRAP:
      return GPU_STENCIL_OP_DECREMENT_WRAP;
    case MA_STENCIL_OP_KEEP:
    default:
      return GPU_STENCIL_OP_KEEP;
  }
}

MaterialStencilState material_stencil_state_get(const blender::Material *material)
{
  MaterialStencilState state;
  if (material == nullptr || !material->stencil_enabled) {
    return state;
  }

  state.enabled = true;
  state.reference = uint8_t(material->stencil_reference & EEVEE_STENCIL_USER_MASK);
  state.read_mask = uint8_t(material->stencil_read_mask & EEVEE_STENCIL_USER_MASK);
  state.write_mask = uint8_t(material->stencil_write_mask & EEVEE_STENCIL_USER_MASK);
  state.pass = material_stencil_op_type(eMaterialStencilOp(material->stencil_pass_op));
  state.fail = material_stencil_op_type(eMaterialStencilOp(material->stencil_fail_op));
  state.zfail = material_stencil_op_type(eMaterialStencilOp(material->stencil_zfail_op));

  switch (eMaterialStencilTest(material->stencil_test)) {
    case MA_STENCIL_NEVER:
      state.test = GPU_STENCIL_NEVER;
      break;
    case MA_STENCIL_EQUAL:
      state.test = GPU_STENCIL_EQUAL;
      break;
    case MA_STENCIL_NOT_EQUAL:
      state.test = GPU_STENCIL_NEQUAL;
      break;
    case MA_STENCIL_LESS:
      state.test = GPU_STENCIL_LESS;
      break;
    case MA_STENCIL_LESS_EQUAL:
      state.test = GPU_STENCIL_LEQUAL;
      break;
    case MA_STENCIL_GREATER:
      state.test = GPU_STENCIL_GREATER;
      break;
    case MA_STENCIL_GREATER_EQUAL:
      state.test = GPU_STENCIL_GEQUAL;
      break;
    case MA_STENCIL_ALWAYS:
    default:
      state.test = GPU_STENCIL_ALWAYS;
      break;
  }
  state.test_state = material_stencil_drw_test_state(state.test);
  return state;
}

bool material_stencil_state_writes(const MaterialStencilState &state)
{
  return state.enabled && state.write_mask != 0u &&
         (state.pass != GPU_STENCIL_OP_KEEP || state.fail != GPU_STENCIL_OP_KEEP ||
          state.zfail != GPU_STENCIL_OP_KEEP);
}

static PassMain::Sub *material_stencil_pass_add(PassSortable &stencil_ps,
                                                 Instance &inst,
                                                 blender::Material *blender_mat,
                                                 GPUMaterial *gpumat,
                                                 bool has_motion,
                                                 bool force_write_id,
                                                 bool clear_deferred_prepass_marker)
{
  BLI_assert(gpumat != nullptr);

  MaterialStencilState stencil = material_stencil_state_get(blender_mat);
  if (!stencil.enabled) {
    return nullptr;
  }

  const bool writes_stencil = material_stencil_state_writes(stencil);
  const float sort_order = material_stencil_order(blender_mat) + (writes_stencil ? 0.0f : 0.001f);
  const char *pass_name = GPU_material_get_name(gpumat);
  const bool write_id = force_write_id || GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);

  auto bind_pass_resources = [&](PassMain::Sub &pass) {
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst.pipelines.utility_tx);
    pass.bind_resources(inst.uniform_data);
    pass.bind_resources(inst.velocity);
    pass.bind_resources(inst.sampling);
    pass.bind_resources(inst.render_textures);
    gpu::Shader *shader = GPU_material_get_shader(gpumat);
    const bool depth_uses_lights = shader && GPU_shader_get_ssbo_binding(shader, "light_cull_buf") >= 0;
    if (depth_uses_lights || material_depth_offset_uses_lights(gpumat)) {
      pass.bind_resources(inst.lights);
    }
    if (depth_uses_lights) {
      if (GPU_shader_get_sampler_binding(shader, "light_shader_tx") >= 0) {
        inst.lights.bind_front_light_shader_resources(pass);
      }
      pass.bind_resources(inst.shadows);
    }
  };

  auto set_pass_state = [&](PassMain::Sub &pass, const bool write_prepass_attachments) {
    DRWState state = material_write_state(
                         blender_mat, write_prepass_attachments, write_prepass_attachments) |
                     DRW_STATE_WRITE_STENCIL | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                     inst.film.depth.test_state |
                     material_surface_cull_state(material_surface_cull_method(blender_mat)) |
                     stencil.test_state;
    state = material_ztest_state_replace(
        state, material_ztest_mode(blender_mat), inst.film.depth.test_state);
    pass.state_set(state);
  };

  if (clear_deferred_prepass_marker) {
    /* Stencil-enabled deferred materials replace the regular prepass. Clear the 5.2
     * "prepass untouched" marker in a small stencil-only draw before applying user stencil ops, so
     * AOV/outline clearing sees these pixels as touched while the low user bits stay intact. */
    PassMain::Sub *marker_pass = &stencil_ps.sub(pass_name, sort_order - 0.00025f);
    bind_pass_resources(*marker_pass);
    set_pass_state(*marker_pass, false);
    marker_pass->state_stencil_op(
        GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_REPLACE_VALUE);
    marker_pass->state_stencil(uint8_t(DeferredLayerBase::StencilBits::THICKNESS_FROM_SHADOW),
                               stencil.reference,
                               stencil.read_mask);
    marker_pass->state_stencil_test(stencil.test);
    marker_pass->material_set(*inst.manager, gpumat, true);
    inst.raytracing.bind_hardware_material_scene(*marker_pass, gpumat);
    marker_pass->push_constant("surface_cull_mode", int(material_surface_cull_method(blender_mat)));
    marker_pass->push_constant("hwrt_cast_shadow_overlap", false);
    marker_pass->push_constant("hwrt_shadow_receiver", false);
  }

  PassMain::Sub *pass = &stencil_ps.sub(pass_name, sort_order);
  bind_pass_resources(*pass);
  const bool write_hwrt_receiver_id = clear_deferred_prepass_marker &&
                                      inst.raytracing.use_hardware_shadows();
  pass->subpass_transition(GPU_ATTACHMENT_WRITE,
                           {GPU_ATTACHMENT_WRITE, /* normal */
                            write_id ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE,
                            has_motion ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE,
                            write_hwrt_receiver_id ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE});
  /* Match the 5.1 stencil path: this pass replaces the material prepass for stencil-enabled
   * surfaces, so it must write the same depth/color attachments in addition to user stencil bits. */
  set_pass_state(*pass, true);
  GPUStencilOpType fail_op = stencil.fail;
  GPUStencilOpType zfail_op = stencil.zfail;
  GPUStencilOpType pass_op = stencil.pass;
  uint8_t write_mask = stencil.write_mask;
  uint8_t reference = stencil.reference;
  if (clear_deferred_prepass_marker) {
    const uint8_t prepass_marker = uint8_t(DeferredLayerBase::StencilBits::THICKNESS_FROM_SHADOW);
    if (!writes_stencil) {
      fail_op = GPU_STENCIL_OP_KEEP;
      zfail_op = GPU_STENCIL_OP_KEEP;
      pass_op = GPU_STENCIL_OP_REPLACE_VALUE;
      write_mask = prepass_marker;
      reference = stencil.reference;
    }
    else if (ELEM(stencil.pass, GPU_STENCIL_OP_REPLACE_VALUE, GPU_STENCIL_OP_ZERO)) {
      write_mask |= prepass_marker;
    }
  }
  pass->state_stencil_op(fail_op, zfail_op, pass_op);
  pass->state_stencil(write_mask, reference, stencil.read_mask);
  pass->state_stencil_test(stencil.test);
  pass->material_set(*inst.manager, gpumat, true);
  inst.raytracing.bind_hardware_material_scene(*pass, gpumat);
  pass->push_constant("surface_cull_mode", int(material_surface_cull_method(blender_mat)));
  pass->push_constant("hwrt_cast_shadow_overlap", false);
  pass->push_constant("hwrt_shadow_receiver", false);

  return pass;
}

static void material_stencil_test_only_state_set(PassMain::Sub &pass,
                                                 const blender::Material *blender_mat)
{
  if (blender_mat->stencil_mode != MA_STENCIL_STANDARD) {
    return;
  }
  const MaterialStencilState stencil = material_stencil_state_get(blender_mat);
  if (!stencil.enabled) {
    return;
  }

  pass.state_stencil_op(GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP, GPU_STENCIL_OP_KEEP);
  pass.state_stencil(0x0u, stencil.reference, stencil.read_mask);
  pass.state_stencil_test(stencil.test);
}

static bool material_uses_depth_offset_lighting_data(const blender::Material *material,
                                                     GPUMaterial *gpumat)
{
  return material != nullptr && gpumat != nullptr &&
         material->depth_offset_affect_lighting == 0 &&
         GPU_material_has_depth_offset_output(gpumat);
}

/* -------------------------------------------------------------------- */
/** \name World Pipeline
 *
 * Used to draw background.
 * \{ */

/* Both background draws use the same surf_world resource table, including the bindings
 * declared by the entry point even when the sky only writes Final Color. */
static void bind_world_resources(PassSimple &pass, Instance &inst)
{
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst.pipelines.utility_tx);
  pass.bind_image("rp_color_img", &inst.render_buffers.rp_color_tx);
  pass.bind_image("rp_value_img", &inst.render_buffers.rp_value_tx);
  pass.bind_image("rp_cryptomatte_img", &inst.render_buffers.cryptomatte_tx);
  pass.bind_resources(inst.cryptomatte);
  pass.bind_resources(inst.uniform_data);
  pass.bind_resources(inst.sampling);
  pass.bind_resources(inst.render_textures);
  pass.bind_resources(inst.sphere_probes);
  pass.bind_resources(inst.volume_probes);
}

void BackgroundPipeline::sync(GPUMaterial *gpumat,
                              const float background_opacity,
                              const float background_blur)
{
  Manager &manager = *inst_.manager;
  RenderBuffers &rbufs = inst_.render_buffers;
  gpu::Shader *shader = (gpumat != nullptr) ? GPU_material_get_shader(gpumat) : nullptr;
  surface_sky_ps_.init();

  clear_ps_.init();
  clear_ps_.state_set(DRW_STATE_WRITE_COLOR);
  clear_ps_.shader_set(inst_.shaders.static_shader_get(RENDERPASS_CLEAR));
  /* RenderPasses & AOVs. Cleared by background (even if bad practice). */
  clear_ps_.bind_image("rp_color_img", &rbufs.rp_color_tx);
  clear_ps_.bind_image("rp_value_img", &rbufs.rp_value_tx);
  clear_ps_.bind_image("rp_cryptomatte_img", &rbufs.cryptomatte_tx);
  /* Required by validation layers. */
  clear_ps_.bind_resources(inst_.cryptomatte);
  clear_ps_.bind_resources(inst_.uniform_data);
  clear_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  /* To allow opaque pass rendering over it. */
  clear_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);

  world_ps_.init();
  if (shader == nullptr) {
    return;
  }
  world_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                      DRW_STATE_DEPTH_EQUAL);
  world_ps_.material_set(manager, gpumat, false, inst_.anisotropic_filtering);
  world_ps_.push_constant("world_opacity_fade", background_opacity);
  world_ps_.push_constant("world_background_blur", square_f(background_blur));
  SphereProbeData &world_data = *static_cast<SphereProbeData *>(&inst_.light_probes.world_sphere_);
  world_ps_.push_constant("world_coord_packed", reinterpret_cast<int4 *>(&world_data.atlas_coord));
  bind_world_resources(world_ps_, inst_);
  world_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  /* To allow opaque pass rendering over it. */
  world_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
}

void BackgroundPipeline::surface_sky_sync(GPUMaterial *gpumat)
{
  if (gpumat == nullptr) {
    return;
  }
  surface_sky_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                            DRW_STATE_DEPTH_EQUAL);
  surface_sky_ps_.material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  bind_world_resources(surface_sky_ps_, inst_);
  surface_sky_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
}

void BackgroundPipeline::clear(View &view)
{
  inst_.manager->submit(clear_ps_, view);
}

void BackgroundPipeline::render(View &view, Framebuffer &combined_fb)
{
  GPU_framebuffer_bind(combined_fb);
  inst_.manager->submit(world_ps_, view);
  if (!surface_sky_ps_.is_empty() &&
      !(inst_.pipelines.data.draw_context & world_surface_capture_mask))
  {
    inst_.manager->submit(surface_sky_ps_, view);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name World Probe Pipeline
 * \{ */

void WorldPipeline::sync(GPUMaterial *gpumat)
{
  const int2 extent(1);
  constexpr eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_WRITE |
                                     GPU_TEXTURE_USAGE_SHADER_READ;
  gpu::Shader *shader = (gpumat != nullptr) ? GPU_material_get_shader(gpumat) : nullptr;
  dummy_cryptomatte_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32, extent, usage);
  dummy_renderpass_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, usage);
  dummy_aov_color_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, 1, usage);
  dummy_aov_value_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16, extent, 1, usage);

  PassSimple &pass = cubemap_face_ps_;
  pass.init();
  if (shader == nullptr) {
    use_lightpath_node_ = false;
    return;
  }
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);

  Manager &manager = *inst_.manager;
  pass.material_set(manager, gpumat, false, inst_.anisotropic_filtering);
  pass.push_constant("world_opacity_fade", 1.0f);
  pass.push_constant("world_background_blur", 0.0f);
  pass.push_constant("world_coord_packed", int4(0.0f));
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_image("rp_normal_img", dummy_renderpass_tx_);
  pass.bind_image("rp_light_img", dummy_renderpass_tx_);
  pass.bind_image("rp_diffuse_color_img", dummy_renderpass_tx_);
  pass.bind_image("rp_specular_color_img", dummy_renderpass_tx_);
  pass.bind_image("rp_emission_img", dummy_renderpass_tx_);
  pass.bind_image("rp_cryptomatte_img", dummy_cryptomatte_tx_);
  pass.bind_image("rp_color_img", dummy_aov_color_tx_);
  pass.bind_image("rp_value_img", dummy_aov_value_tx_);
  pass.bind_image("aov_color_img", dummy_aov_color_tx_);
  pass.bind_image("aov_value_img", dummy_aov_value_tx_);
  pass.bind_ssbo("aov_buf", &inst_.film.aovs_info);
  /* Required by validation layers. */
  pass.bind_resources(inst_.cryptomatte);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.render_textures);
  pass.bind_resources(inst_.sphere_probes);
  pass.bind_resources(inst_.volume_probes);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  /* Split the rendering of the world in two passes. */
  use_lightpath_node_ = GPU_material_flag_get(gpumat, GPU_MATFLAG_IS_DIFFUSE_OR_GLOSSY_RAY_FLAG);
}

void WorldPipeline::render(View &view)
{
  inst_.manager->submit(cubemap_face_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name World Volume Pipeline
 *
 * \{ */

void WorldVolumePipeline::sync(GPUMaterial *gpumat)
{
  is_valid_ = (gpumat != nullptr) && (GPU_material_status(gpumat) == GPU_MAT_SUCCESS) &&
              GPU_material_has_volume_output(gpumat);
  if (!is_valid_) {
    /* Skip if the material has not compiled yet. */
    return;
  }

  if (GPU_material_get_shader(gpumat) == nullptr) {
    is_valid_ = false;
    return;
  }

  needs_refinement_ = GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_SCATTER) &&
                      GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_NEEDS_REFINEMENT);
  world_ps_.init();
  world_ps_.state_set(DRW_STATE_WRITE_COLOR);
  world_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  world_ps_.bind_resources(inst_.uniform_data);
  world_ps_.bind_resources(inst_.volume.properties);
  inst_.volume.properties.bind_lighting(world_ps_);
  world_ps_.bind_resources(inst_.sampling);

  world_ps_.material_set(*inst_.manager, gpumat, false, inst_.anisotropic_filtering);
  /* Bind correct dummy texture for attributes defaults. */
  PassSimple::Sub *sub = volume_sub_pass(world_ps_, nullptr, nullptr, gpumat);

  is_valid_ = (sub != nullptr);
  if (is_valid_) {
    world_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    /* Sync with object property pass. */
    world_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void WorldVolumePipeline::render(View &view)
{
  if (!is_valid_) {
    /* Clear the properties buffer instead of rendering if there is no valid shader. */
    if (inst_.volume.data_.detail_begin >= 0) {
      inst_.volume.detail_scattering_tx_.clear(float4(0.0f));
      inst_.volume.detail_extinction_tx_.clear(float4(0.0f));
      inst_.volume.detail_emission_tx_.clear(float4(0.0f));
      inst_.volume.detail_phase_tx_.clear(float4(0.0f));
      inst_.volume.detail_phase_weight_tx_.clear(float4(0.0f));
      return;
    }
    if (inst_.volume.properties.scattering_tx_ == inst_.volume.integrated_scatter_result_tx_) {
      const float clear[4] = {};
      GPU_texture_clear(inst_.volume.properties.scattering_tx_, GPU_DATA_FLOAT, clear);
      GPU_texture_clear(inst_.volume.properties.extinction_tx_, GPU_DATA_FLOAT, clear);
      return;
    }
    inst_.volume.prop_scattering_tx_.clear(float4(0.0f));
    inst_.volume.prop_extinction_tx_.clear(float4(0.0f));
    inst_.volume.prop_emission_tx_.clear(float4(0.0f));
    inst_.volume.prop_phase_tx_.clear(float4(0.0f));
    inst_.volume.prop_phase_weight_tx_.clear(float4(0.0f));
    return;
  }

  inst_.manager->submit(world_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shadow Pipeline
 *
 * \{ */

void ShadowPipeline::sync()
{
  render_ps_.init();

  {
    DRWState state = DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_LESS;

    draw::PassMain::Sub &pass = render_ps_.sub("Shadow.Surface");
    pass.state_set(state);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_ssbo(SHADOW_RENDER_VIEW_BUF_SLOT, &inst_.shadows.render_view_buf_);
    pass.bind_image(SHADOW_ATLAS_IMG_SLOT, &inst_.shadows.atlas_tx_);
    pass.bind_image(SHADOW_CASTER_ATLAS_IMG_SLOT, inst_.shadows.caster_atlas_ref());
    pass.bind_ssbo(SHADOW_RENDER_MAP_BUF_SLOT, &inst_.shadows.render_map_buf_);
    pass.bind_ssbo(SHADOW_PAGE_INFO_SLOT, &inst_.shadows.pages_infos_data_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.render_textures);
    surface_double_sided_ps_ = &pass.sub("Shadow.Surface.Double-Sided");
    surface_single_sided_ps_ = &pass.sub("Shadow.Surface.Single-Sided");
    surface_single_sided_ps_->state_set(state | DRW_STATE_CULL_BACK);
  }
}

PassMain::Sub *ShadowPipeline::surface_material_add(blender::Material *material,
                                                    GPUMaterial *gpumat,
                                                    bool force_double_sided)
{
  PassMain::Sub *pass = (!force_double_sided &&
                         (material->blend_flag & MA_BL_CULL_BACKFACE_SHADOW)) ?
                            surface_single_sided_ps_ :
                            surface_double_sided_ps_;
  PassMain::Sub *material_pass = &pass->sub(GPU_material_get_name(gpumat));
  GPUPass *gpupass = GPU_material_get_pass(gpumat);
  material_pass->shader_set(GPU_pass_shader_get(gpupass));
  material_pass->push_constant("shadow_caster_id_pass", &caster_id_pass_);
  return material_pass;
}

void ShadowPipeline::render(View &view)
{
  caster_id_pass_ = 0;
  inst_.manager->submit(render_ps_, view);
  if (inst_.shadows.use_caster_atlas()) {
    /* Both atlases must select the same nearest fragment. A separate ID resolve avoids
     * quantizing depth, or racing independent depth and ID writes in a single draw. */
    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    caster_id_pass_ = 1;
    inst_.manager->submit(render_ps_, view);
    caster_id_pass_ = 0;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Screen Space Shadow Filter
 *
 * \{ */

void ScreenSpaceShadowFilter::init_passes()
{
  horizontal_ps_.init();
  horizontal_ps_.state_set(DRW_STATE_WRITE_COLOR);
  horizontal_ps_.shader_set(inst_.shaders.static_shader_get(SHADOW_MASK_FILTER_LAYERED));
  horizontal_ps_.bind_texture("shadow_tx", &source_tx_);
  horizontal_ps_.bind_texture("depth_tx", &depth_tx_);
  horizontal_ps_.push_constant("shadow_layer", &source_layer_);
  horizontal_ps_.push_constant("filter_direction", int2(1, 0));
  horizontal_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  vertical_ps_.init();
  vertical_ps_.state_set(DRW_STATE_WRITE_COLOR);
  vertical_ps_.shader_set(inst_.shaders.static_shader_get(SHADOW_MASK_FILTER));
  vertical_ps_.bind_texture("shadow_tx", &scratch_tx_);
  vertical_ps_.bind_texture("depth_tx", &depth_tx_);
  vertical_ps_.push_constant("filter_direction", int2(0, 1));
  vertical_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  passes_synced_ = true;
}

void ScreenSpaceShadowFilter::sync()
{
  const float white = 1.0f;
  dummy_source_tx_.ensure_2d_array(
      gpu::TextureFormat::SFLOAT_16, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ, &white);
  dummy_white_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16, int2(1), GPU_TEXTURE_USAGE_SHADER_READ, &white);

  horizontal_ps_.init();
  vertical_ps_.init();
  passes_synced_ = false;
  if (!inst_.path_tracing.enabled() && !inst_.path_tracing.pipeline_pending() &&
      inst_.render_buffers.data.shadow_id >= 0)
  {
    init_passes();
  }

  this->release();
}

void ScreenSpaceShadowFilter::set_source(gpu::Texture *source_tx, int source_layer)
{
  source_tx_ = (source_tx != nullptr && source_layer >= 0) ? source_tx :
                                                            dummy_source_tx_.gpu_texture();
  source_layer_ = max_ii(source_layer, 0);
  scene_shadow_tx_ = dummy_white_tx_.gpu_texture();
}

void ScreenSpaceShadowFilter::render(View &view, int2 extent, gpu::Texture *depth_tx)
{
  if (source_tx_ == nullptr || source_tx_ == dummy_source_tx_.gpu_texture() || depth_tx == nullptr) {
    scene_shadow_tx_ = dummy_white_tx_.gpu_texture();
    return;
  }
  if (!passes_synced_) {
    init_passes();
  }

  scratch_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16, extent, GPU_TEXTURE_USAGE_GENERAL);
  filtered_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16, extent, GPU_TEXTURE_USAGE_GENERAL);

  depth_tx_ = depth_tx;

  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  framebuffer_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(scratch_tx_));
  horizontal_ps_.framebuffer_set(&framebuffer_);
  GPU_framebuffer_bind(framebuffer_);
  inst_.manager->submit(horizontal_ps_, view);
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);

  framebuffer_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(filtered_tx_));
  vertical_ps_.framebuffer_set(&framebuffer_);
  GPU_framebuffer_bind(framebuffer_);
  inst_.manager->submit(vertical_ps_, view);
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);

  scene_shadow_tx_ = filtered_tx_;
}

void ScreenSpaceShadowFilter::release()
{
  source_tx_ = dummy_source_tx_.gpu_texture();
  depth_tx_ = nullptr;
  scene_shadow_tx_ = dummy_white_tx_.gpu_texture();
  source_layer_ = 0;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Prepass
 *
 * Helper class for handling prepasses in Forward and Deferred pipelines.
 * \{ */

void Prepass::init(DRWState extra_state,
                   bool supports_motion_vectors,
                   bool supports_raycast_visibility,
                   FunctionRef<void(PassMain &pass, bool first)> pass_setup_cb,
                   bool separate_raycast_pass)
{
  common_state_ = DRW_STATE_WRITE_DEPTH | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                  inst_.film.depth.test_state | extra_state;
  supports_motion_vectors_ = supports_motion_vectors;
  supports_raycast_visibility_ = supports_raycast_visibility;
  has_raycast_hidden_draws_ = false;

  split_visibility_ = supports_raycast_visibility &&
                      (separate_raycast_pass || inst_.raytracing.hardware_shadows_requested());
  auto setup = [&](PassMain &pass, bool first) {
    pass.init();
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.velocity);
    pass.bind_resources(inst_.sampling);
    if (pass_setup_cb) {
      pass_setup_cb(pass, first);
    }
  };
  setup(pass_, true);
  hidden_pass_.init();
  copy_depth_.init();
  if (split_visibility_) {
    setup(hidden_pass_, false);
  }

  static constexpr const char *subpass_names
      [2 /*hide from raycast*/][EEVEE_SURFACE_CULL_METHOD_COUNT][2 /*moving*/]
      [2 /*write id*/] = {
          {{{"DoubleSided.Static", "DoubleSided.Static.ID"},
            {"DoubleSided.Moving", "DoubleSided.Moving.ID"}},
           {{"BackCull.Static", "BackCull.Static.ID"},
            {"BackCull.Moving", "BackCull.Moving.ID"}},
           {{"FrontCull.Static", "FrontCull.Static.ID"},
            {"FrontCull.Moving", "FrontCull.Moving.ID"}}},
          {{{"HideFromRaycast.DoubleSided.Static", ""},
            {"HideFromRaycast.DoubleSided.Moving", ""}},
           {{"HideFromRaycast.BackCull.Static", ""},
            {"HideFromRaycast.BackCull.Moving", ""}},
           {{"HideFromRaycast.FrontCull.Static", ""},
            {"HideFromRaycast.FrontCull.Moving", ""}}}};
  static constexpr const char *ztest_names[8] = {
      "ZTest.LessEqual",
      "ZTest.Less",
      "ZTest.Greater",
      "ZTest.GreaterEqual",
      "ZTest.Equal",
      "ZTest.NotEqual",
      "ZTest.Always",
      "ZTest.Never",
  };

  for (bool hide_from_raycast : {false, true}) {
    for (int ztest_mode = MA_ZTEST_LESS_EQUAL; ztest_mode <= MA_ZTEST_NEVER; ztest_mode++) {
      PassMain &pass = split_visibility_ && hide_from_raycast ? hidden_pass_ : pass_;
      PassMain::Sub &ztest_pass = pass.sub(ztest_names[ztest_mode]);
      for (int cull_method = 0; cull_method < EEVEE_SURFACE_CULL_METHOD_COUNT; cull_method++) {
        for (bool moving : {false, true}) {
          for (bool write_id : {false, true}) {
            PassMain::Sub *&sub =
                subs_[hide_from_raycast][ztest_mode][cull_method][moving][write_id];
            PassMain::Sub *&setup_sub =
                setup_subs_[hide_from_raycast][ztest_mode][cull_method][moving][write_id];
            if ((hide_from_raycast && write_id) || (!supports_motion_vectors && moving) ||
                (!supports_raycast_visibility && !hide_from_raycast))
            {
              /* Never needed.
               * Object IDs are only used for checking raycast self-hits.
               * If the pipeline doesn't support motion vectors, Prepass::add should always be
               * called with has_motion == false.
               * If the pipeline doesn't support raycast visibility, Prepass::add should always be
               * called with hide_from_raycast == true. */
              sub = nullptr;
              setup_sub = nullptr;
              continue;
            }
            sub = &ztest_pass.sub(subpass_names[hide_from_raycast][cull_method][moving]
                                               [write_id]);
            setup_sub = &sub->sub("Setup");
          }
        }
      }
    }
  }

  dummy_raycast_depth_tx_.ensure_2d(RenderBuffers::depth_format, int2(1));
  dummy_raycast_id_tx_.ensure_2d(RenderBuffers::object_id_format, int2(1));
  dummy_raycast_normal_tx_.ensure_2d(RenderBuffers::prepass_normal_format, int2(1));
}

PassMain::Sub *Prepass::add(const SurfaceDrawState &draw_state,
                            GPUMaterial *gpumat,
                            bool has_motion,
                            bool hide_from_raycast,
                            bool force_write_id)
{
  const int cull_method = int(draw_state.cull_method);
  const int ztest_mode = int(draw_state.ztest_mode);
  const bool has_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);
  const bool write_id = (force_write_id || has_raycast) && !hide_from_raycast;
  has_raycast_hidden_draws_ |= hide_from_raycast;

  PassMain::Sub &sub = subs_[hide_from_raycast][ztest_mode][cull_method][has_motion][write_id]->sub(
      GPU_material_get_name(gpumat));
  if (GPU_material_has_depth_offset_output(gpumat)) {
    sub.bind_resources(inst_.hiz_buffer.front);
  }
  if (material_depth_offset_uses_lights(gpumat)) {
    sub.bind_resources(inst_.lights);
  }
  if (has_raycast) {
    /* NOTE: Bound per subpass since material textures could override these slots. */
    sub.bind_texture(RAYCAST_DEPTH_TEX_SLOT,
                     hide_from_raycast ? &inst_.render_buffers.raycast_depth_tx :
                                         &dummy_raycast_depth_tx_);
    sub.bind_texture(OBJECT_ID_TEX_SLOT,
                     hide_from_raycast ? &inst_.render_buffers.raycast_object_id_tx :
                                         &dummy_raycast_id_tx_);
    sub.bind_texture(PREPASS_NORMAL_TEX_SLOT,
                     hide_from_raycast ? &inst_.render_buffers.raycast_normal_tx :
                                         &dummy_raycast_normal_tx_);
  }
  return &sub;
}

void Prepass::end_sync(bool needs_receiver_normals, bool write_hwrt_receiver_id)
{
  const bool has_raycast = inst_.pipelines.has_raycast;
  const bool needs_camera_prepass_normal = !has_raycast &&
                                           (inst_.outline.enabled() || inst_.decals.has_draws() ||
                                            inst_.lights.needs_front_light_shader() ||
                                            inst_.pipelines.deferred.has_world_surface() ||
                                            needs_receiver_normals);

  for (bool hide_from_raycast : {false, true}) {
    for (int ztest_mode = MA_ZTEST_LESS_EQUAL; ztest_mode <= MA_ZTEST_NEVER; ztest_mode++) {
      for (int cull_method = 0; cull_method < EEVEE_SURFACE_CULL_METHOD_COUNT; cull_method++) {
        for (bool moving : {false, true}) {
          for (bool write_id : {false, true}) {
            PassMain::Sub *sub =
                setup_subs_[hide_from_raycast][ztest_mode][cull_method][moving][write_id];
            if (!sub) {
              continue;
            }
            const bool write_raycast = has_raycast && !hide_from_raycast;
            const bool read_raycast = has_raycast && hide_from_raycast;
            const bool write_normal = write_raycast || needs_camera_prepass_normal;
            const bool write_motion = supports_motion_vectors_ && moving;
            DRWState state = material_ztest_state_replace(
                common_state_, eMaterialZTestMode(ztest_mode), inst_.film.depth.test_state);
            state |= material_surface_cull_state(eMaterialCullMethod(cull_method));
            SET_FLAG_FROM_TEST(state,
                               write_normal || write_motion || write_hwrt_receiver_id,
                               DRW_STATE_WRITE_COLOR);
            sub->state_set(state);
            sub->subpass_transition(
                GPU_ATTACHMENT_WRITE,
                {write_normal ?
                     GPU_ATTACHMENT_WRITE :
                     (read_raycast ? GPU_ATTACHMENT_READ : GPU_ATTACHMENT_IGNORE), /* normal */
                 (write_raycast && write_id) ?
                     GPU_ATTACHMENT_WRITE :
                     (read_raycast ? GPU_ATTACHMENT_READ : GPU_ATTACHMENT_IGNORE),
                 write_motion ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE,
                 write_hwrt_receiver_id ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE});
          }
        }
      }
    }
  }

  for (int ztest_mode = MA_ZTEST_LESS_EQUAL; ztest_mode <= MA_ZTEST_NEVER; ztest_mode++) {
    if (supports_raycast_visibility_) {
      /* First Raycast-visible Subpass for each material z-test group. */
      setup_subs_[false][ztest_mode][MA_SURFACE_CULL_NONE][false][false]->bind_ubo(
          PIPELINE_BUF_SLOT, &pipeline_buf_copy_);
    }
    /* First HideFromRaycast Subpass for each material z-test group. */
    setup_subs_[true][ztest_mode][MA_SURFACE_CULL_NONE][false][false]->bind_ubo(
        PIPELINE_BUF_SLOT, &pipeline_buf_copy_hide_from_raycast_);
  }

  if (has_raycast && supports_raycast_visibility_) {
    if (split_visibility_) {
      copy_depth_.texture_copy(&fb_depth_tx_, &inst_.render_buffers.raycast_depth_tx);
    }
    else {
      setup_subs_[true][MA_ZTEST_LESS_EQUAL][false][false][false]->texture_copy(
          &fb_depth_tx_, &inst_.render_buffers.raycast_depth_tx);
    }
  }
}

void Prepass::render(View &view,
                     gpu::Texture *fb_depth_tx,
                     bool can_raycast,
                     gpu::FrameBuffer *raycast_mesh_fb)
{
  *pipeline_buf_copy_.data() = *inst_.uniform_data.pipeline.data();
  pipeline_buf_copy_.can_raycast = false;
  pipeline_buf_copy_.push_update();

  *pipeline_buf_copy_hide_from_raycast_.data() = *inst_.uniform_data.pipeline.data();
  pipeline_buf_copy_hide_from_raycast_.can_raycast = can_raycast;
  pipeline_buf_copy_hide_from_raycast_.push_update();

  fb_depth_tx_ = fb_depth_tx;

  inst_.raytracing.submit_material_pass(pass_, view, false);
  if (split_visibility_) {
    if (raycast_mesh_fb != nullptr) {
      /* Later refraction layers add their visible geometry to the mesh-only prepass. Camera
       * depth may already contain a virtual World surface or a Hide from Raycast object. */
      gpu::FrameBuffer *camera_fb = GPU_framebuffer_active_get();
      GPU_framebuffer_bind(raycast_mesh_fb);
      inst_.raytracing.submit_material_pass(pass_, view, false);
      GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
      GPU_framebuffer_bind(camera_fb);
    }
    else {
      inst_.manager->submit(copy_depth_, view);
    }
    inst_.raytracing.submit_material_pass(hidden_pass_, view, false);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Forward Pass
 *
 * NPR materials (using Closure to RGBA) or material using ALPHA_BLEND.
 * \{ */

static bool npr_tree_reads_background(const bNodeTree *tree,
                                      Set<const bNodeTree *> &visited,
                                      StringRef used_output = {},
                                      Set<StringRef> *r_used_inputs = nullptr)
{
  if (!tree || !visited.add(tree)) {
    return false;
  }
  tree->ensure_topology_cache();
  Vector<const bNodeSocket *> pending;
  Set<const bNodeSocket *> seen;
  for (const bNode *node : tree->all_nodes()) {
    if (node->type_legacy == SH_NODE_NPR_OUTPUT ||
        (node->type_legacy == NODE_GROUP_OUTPUT && (node->flag & NODE_DO_OUTPUT)))
    {
      for (const bNodeSocket *input : node->input_sockets()) {
        if (used_output.is_empty() || used_output == input->identifier) {
          pending.append(input);
        }
      }
    }
  }
  while (!pending.is_empty()) {
    const bNodeSocket *input = pending.pop_last();
    if (!input->is_available() || !seen.add(input)) {
      continue;
    }
    for (const bNodeLink *link : input->directly_linked_links()) {
      if (link->flag & NODE_LINK_MUTED) {
        continue;
      }
      const bNode *node = link->fromnode;
      if (node->flag & NODE_MUTED) {
        /* Muted nodes use their bypass links; a refraction node inside a muted group is
         * not a consumer and must not change Forward scheduling or allocate snapshots. */
        for (const bNodeInternalLink &internal_link : node->internal_links()) {
          if (internal_link.out == link->fromsock) {
            pending.append(internal_link.in);
          }
        }
        continue;
      }
      if (node->type_legacy == SH_NODE_NPR_REFRACTION) {
        return true;
      }
      if (node->type_legacy == NODE_GROUP_INPUT && r_used_inputs) {
        r_used_inputs->add(StringRef(link->fromsock->identifier));
        continue;
      }
      if (node->is_group() && node->id) {
        Set<StringRef> used_inputs;
        if (npr_tree_reads_background(reinterpret_cast<const bNodeTree *>(node->id),
                                      visited,
                                      link->fromsock->identifier,
                                      &used_inputs))
        {
          return true;
        }
        /* Only external inputs reachable from this particular group output can be readers. */
        for (const bNodeSocket *upstream : node->input_sockets()) {
          if (used_inputs.contains(StringRef(upstream->identifier))) {
            pending.append(upstream);
          }
        }
        continue;
      }
      for (const bNodeSocket *upstream : node->input_sockets()) {
        pending.append(upstream);
      }
    }
  }
  visited.remove(tree);
  return false;
}

bool ForwardPipeline::reads_background(blender::Material *material)
{
  return background_readers_.lookup_or_add_cb(material, [&]() {
    Set<const bNodeTree *> visited;
    return npr_tree_reads_background(npr_tree_get_from_mat(material), visited);
  });
}

void ForwardPipeline::sync()
{
  profile_enabled_ = std::getenv("BLENDER_NPR_FORWARD_REFRACTION_DEBUG") != nullptr;
  layers_.clear();
  max_consumer_layer_ = -32769;
  background_readers_.clear();
  consumer_layers_.reset();
  layered_active_ = false;
  volume_resolved_ = background_resolved_ = coverage_enabled_ = false;
  coverage_ref_ = nullptr;
  coverage_.release();
  background_color_.release();
  background_depth_ = nullptr;
  volume_input_.release();
  final_.sync();
  if (inst_.scene->eevee.npr_forward_refraction_mode != 1 || !inst_.raytracing.use_raytracing()) {
    return;
  }
  sync_consumer_layers();
  for (const short index : *consumer_layers_) {
    max_consumer_layer_ = std::max(max_consumer_layer_, int(index));
  }
}

bool ForwardPipeline::is_refraction_layer(blender::Material *material, const short index)
{
  if (reads_background(material)) {
    return true;
  }
  /* Legacy Forward has no layer scan. Defer it until PT sees a transmission peer.
   * Never change Forward scheduling while assigning Deferred draw calls. */
  if (!consumer_layers_) {
    sync_consumer_layers();
  }
  return consumer_layers_->contains(index);
}

void ForwardPipeline::sync_consumer_layers()
{
  consumer_layers_.emplace();
  DEGObjectIterSettings settings = {nullptr};
  settings.depsgraph = inst_.depsgraph;
  settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&settings, ob) {
    if ((ob->visibility_flag & OB_HIDE_CAMERA) || (ob->base_flag & BASE_INDIRECT_ONLY)) {
      continue;
    }
    if (!OB_TYPE_SUPPORT_MATERIAL(ob->type)) {
      continue;
    }
    for (int slot = 1; slot <= BKE_object_material_used_with_fallback_eval(*ob); slot++) {
      blender::Material *mat = BKE_object_material_get_eval(ob, slot);
      if (!mat || !(mat->blend_flag & MA_BL_SS_REFRACTION) ||
          mat->surface_render_method == MA_SURFACE_METHOD_FORWARD)
      {
        continue;
      }
      if (reads_background(mat)) {
        consumer_layers_->add(ob->refraction_layer_index);
      }
    }
  }
  DEG_OBJECT_ITER_END;
}

ForwardLayer &ForwardPipeline::layer_for(const Object *ob)
{
  if (!ob || !ob->use_npr_refraction_background ||
      int(ob->refraction_layer_index) >= max_consumer_layer_)
  {
    return final_;
  }
  auto &layer = layers_[ob->refraction_layer_index];
  if (!layer) {
    layer = std::make_unique<ForwardLayer>(inst_, shared_);
    layer->sync();
  }
  layered_active_ = true;
  return *layer;
}

void ForwardPipeline::end_sync()
{
  final_.end_sync();
  for (auto &[index, layer] : layers_) {
    layer->end_sync();
  }
}

void ForwardPipeline::profile_memory()
{
  if (profile_enabled_) {
    profile_peak_texture_bytes_ = std::max(profile_peak_texture_bytes_,
                                           uint64_t(GPU_texture_memory_usage_get()));
    auto bytes = [](const TextureFromPool &texture, uint64_t pixel_size) -> uint64_t {
      if (!texture.is_valid()) {
        return 0;
      }
      return uint64_t(GPU_texture_width(texture)) * GPU_texture_height(texture) * pixel_size;
    };
    const uint64_t owned = bytes(background_color_, 8) + bytes(coverage_, 1) +
                           bytes(volume_input_, 8);
    profile_peak_feature_texture_bytes_ = std::max(profile_peak_feature_texture_bytes_, owned);
  }
}

void ForwardPipeline::begin_view()
{
  if (profile_enabled_) {
    GPU_finish();
    profile_start_ = std::chrono::steady_clock::now();
    profile_batches_ = profile_snapshots_ = 0;
    profile_peak_texture_bytes_ = GPU_texture_memory_usage_get();
    profile_peak_feature_texture_bytes_ = 0;
  }
  coverage_enabled_ = volume_resolved_ = background_resolved_ = false;
  shared_.accumulate_transparent = false;
  coverage_ref_ = nullptr;
  coverage_.release();
  background_color_.release();
  background_depth_ = nullptr;
  volume_input_.release();
  for (auto &[index, layer] : layers_) {
    layer->rendered = false;
  }
}

void ForwardPipeline::begin_deferred_layer(int2 extent)
{
  if (!layered_active_ || !inst_.volume.enabled()) {
    return;
  }
  coverage_.acquire_2d(extent,
                       gpu::TextureFormat::UINT_8,
                       GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT);
  coverage_.clear(uint4(0));
  coverage_ref_ = coverage_;
  coverage_enabled_ = true;
  profile_memory();
}

Framebuffer &ForwardPipeline::npr_framebuffer(Framebuffer &fallback, gpu::Texture *displacement,
                                              gpu::Texture *local_owner)
{
  const bool coverage = layered_active_ && coverage_enabled_;
  if (!coverage && !displacement && !local_owner) {
    return fallback;
  }
  npr_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                 GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.combined_tx),
                 coverage ? GPU_ATTACHMENT_TEXTURE(coverage_) : GPU_ATTACHMENT_NONE,
                 displacement ? GPU_ATTACHMENT_TEXTURE(displacement) : GPU_ATTACHMENT_NONE,
                 local_owner ? GPU_ATTACHMENT_TEXTURE(local_owner) : GPU_ATTACHMENT_NONE);
  return npr_fb_;
}

Framebuffer &ForwardPipeline::gbuffer_framebuffer(Framebuffer &fallback)
{
  if (!layered_active_ || !coverage_enabled_) {
    return fallback;
  }
  GBuffer &gbuf = inst_.gbuffer;
  covered_gbuffer_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                             GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.combined_tx),
                             GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.header_tx.layer_view(0), 0),
                             GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.normal_tx.layer_view(0), 0),
                             GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(0), 0),
                             GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(1), 0),
                             GPU_ATTACHMENT_TEXTURE(coverage_));
  return covered_gbuffer_fb_;
}

void ForwardPipeline::volume_transform(View &view, Framebuffer &fb, int operation)
{
  if (!inst_.volume.enabled()) {
    return;
  }
  const int2 extent = inst_.render_buffers.extent_get();
  volume_input_.acquire_2d(extent,
                           RenderBuffers::color_format,
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  profile_memory();
  GPU_texture_copy(volume_input_, inst_.render_buffers.combined_tx);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_FRAMEBUFFER);
  PassSimple pass = {"NPR.Layer.Volume"};
  pass.state_set(DRW_STATE_WRITE_COLOR);
  pass.shader_set(inst_.shaders.static_shader_get(NPR_LAYER_VOLUME));
  pass.bind_texture("layer_color_tx", &volume_input_);
  pass.bind_texture("layer_coverage_tx", &coverage_ref_);
  pass.push_constant("operation", operation);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.volume.result);
  pass.bind_resources(inst_.hiz_buffer.front);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  fb.bind();
  inst_.manager->submit(pass, view);
  GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
  volume_input_.release();
}

void ForwardPipeline::end_deferred_layer(View &view, Framebuffer &fb)
{
  if (layered_active_ && volume_resolved_) {
    volume_transform(view, fb, 0);
  }
  coverage_enabled_ = false;
}

void ForwardPipeline::resolve_background_volume(View &view, int2 extent, bool &volume_compute_done)
{
  inst_.hiz_buffer.update();
  if (inst_.volume.enabled()) {
    if (!volume_compute_done) {
      inst_.volume.draw_compute(view, extent);
      volume_compute_done = true;
    }
    inst_.volume.draw_resolve(view);
  }
  volume_resolved_ = true;
}

void ForwardPipeline::snapshot_background()
{
  const int2 extent = inst_.render_buffers.extent_get();
  background_color_.acquire_2d(extent,
                               RenderBuffers::color_format,
                               GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  GPU_texture_copy(background_color_, inst_.render_buffers.combined_tx);
  inst_.hiz_buffer.update();
  /* The next Deferred prepass swaps this current Hi-Z into its immutable back slot.
   * NPR is consumed before any subsequent layer can overwrite that slot. Keep the paired
   * reference instead of copying a full depth image for each consumer. */
  background_depth_ = inst_.hiz_buffer.front.ref_tx_;
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_FRAMEBUFFER);
  background_resolved_ = volume_resolved_;
  profile_snapshots_++;
  profile_memory();
}

void ForwardPipeline::render_before(short index,
                                    View &view,
                                    gpu::Texture *depth,
                                    Framebuffer &prepass,
                                    Framebuffer &transparent,
                                    Framebuffer &combined,
                                    int2 extent)
{
  for (auto &[layer_index, layer] : layers_) {
    if (layer_index >= index) {
      break;
    }
    if (layer->rendered) {
      continue;
    }
    profile_batches_++;
    layer->render(view, depth, prepass, transparent, combined, extent);
    shared_.accumulate_transparent = true;
    layer->rendered = true;
  }
}

void ForwardPipeline::render(View &view,
                             gpu::Texture *depth,
                             Framebuffer &prepass,
                             Framebuffer &transparent,
                             Framebuffer &combined,
                             int2 extent)
{
  for (auto &[index, layer] : layers_) {
    if (!layer->rendered) {
      layer->render(view, depth, prepass, transparent, combined, extent);
      shared_.accumulate_transparent = true;
    }
  }
  final_.render(view, depth, prepass, transparent, combined, extent);
  if (profile_enabled_) {
    profile_memory();
    GPU_finish();
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                          profile_start_)
                    .count();
    std::printf(
        "NPR_FORWARD_STATS {\"active\":%s,\"layers\":%zu,\"batches\":%d,"
        "\"snapshots\":%d,\"sync_wall_ms\":%.6f,\"peak_texture_bytes\":%llu,"
        "\"peak_feature_texture_bytes\":%llu}\n",
        layered_active_ ? "true" : "false",
        layers_.size(),
        profile_batches_,
        profile_snapshots_,
        ms,
        (unsigned long long)profile_peak_texture_bytes_,
        (unsigned long long)profile_peak_feature_texture_bytes_);
    std::fflush(stdout);
  }
  coverage_ref_ = nullptr;
  coverage_.release();
  background_color_.release();
  background_depth_ = nullptr;
  volume_input_.release();
}

void ForwardPipeline::render_dlss_guides(View &view, Framebuffer &fb)
{
  final_.render_dlss_guides(view, fb);
  for (auto &[index, layer] : layers_) {
    layer->render_dlss_guides(view, fb);
  }
}

void ForwardPipeline::render_prepass_only(View &view, Framebuffer &fb)
{
  final_.render_prepass_only(view, fb);
  for (auto &[index, layer] : layers_) {
    layer->render_prepass_only(view, fb);
  }
}

void ForwardPipeline::filter_volume_begin(View &view, Framebuffer &fb)
{
  if (layered_active_ && volume_resolved_) {
    volume_transform(view, fb, 1);
  }
}

void ForwardPipeline::filter_volume_end(View &view, Framebuffer &fb)
{
  if (layered_active_ && volume_resolved_) {
    volume_transform(view, fb, 2);
  }
}

void ForwardLayer::bind_surface_resources(Instance &inst, PassMain::Sub &pass)
{
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst.pipelines.utility_tx);
  pass.bind_texture(HIZ_PREVIOUS_LAYER_TEX_SLOT, &inst.hiz_buffer.back.ref_tx_);
  pass.bind_texture(RADIANCE_PREVIOUS_LAYER_TEX_SLOT, &inst.render_buffers.combined_tx);
  pass.bind_texture(OBJECT_ID_TEX_SLOT, &inst.render_buffers.raycast_object_id_tx);
  pass.bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst.render_buffers.raycast_normal_tx);
  pass.bind_image(RBUFS_COLOR_SLOT, &inst.render_buffers.rp_color_tx);
  pass.bind_image(RBUFS_VALUE_SLOT, &inst.render_buffers.rp_value_tx);
  pass.bind_image(OUTLINE_COLOR_SLOT, &inst.render_buffers.outline_color_tx);
  pass.bind_image(OUTLINE_INFO_SLOT, &inst.render_buffers.outline_info_tx);
  pass.bind_resources(inst.uniform_data);
  pass.bind_resources(inst.lights);
  inst.lights.bind_front_light_shader_resources(pass);
  pass.bind_resources(inst.shadows);
  pass.bind_resources(inst.volume.result);
  pass.bind_resources(inst.sampling);
  pass.bind_resources(inst.render_textures);
  pass.bind_resources(inst.hiz_buffer.front);
  pass.bind_resources(inst.volume_probes);
  pass.bind_resources(inst.sphere_probes);
  pass.bind_resources(inst.planar_probes);
}

void ForwardLayer::sync()
{
  camera_forward_ = inst_.camera.forward();
  has_opaque_ = false;
  has_transparent_ = false;
  has_no_depth_ = false;
  has_colored_transparency_ = false;
  has_holdout_ = false;
  has_outline_occluders_ = false;
  has_stencil_ = false;
  transparent_depth_can_recede_ = false;

  stencil_ps_.init();
  prepass_.init({}, true, false, [&](PassMain &pass, bool) {
    pass.bind_resources(inst_.render_textures);
  });

  {
    opaque_ps_.init();

    bind_surface_resources(inst_, opaque_ps_);

    const DRWState state = DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                           DRW_STATE_DEPTH_EQUAL;

    static constexpr const char
        *subpass_names[2 /*Raycast*/][EEVEE_SURFACE_CULL_METHOD_COUNT] = {
            {"NoRaycast.DoubleSided", "NoRaycast.BackCull", "NoRaycast.FrontCull"},
            {"Raycast.DoubleSided", "Raycast.BackCull", "Raycast.FrontCull"}};

    for (bool raycast : {false, true}) {
      for (int cull_method = 0; cull_method < EEVEE_SURFACE_CULL_METHOD_COUNT; cull_method++) {
        PassMain::Sub *&pass = opaque_subpasses_[raycast][cull_method];
        pass = &opaque_ps_.sub(subpass_names[raycast][cull_method]);
        pass->state_set(state | material_surface_cull_state(eMaterialCullMethod(cull_method)));
        if (raycast) {
          pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
          pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst_.render_buffers.raycast_object_id_tx);
          pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.raycast_normal_tx);
        }
      }
    }
  }
  {
    transparent_ps_.init();
    /* Workaround limitation of PassSortable. Use dummy pass that will be sorted first in all
     * circumstances. */
    PassMain::Sub &sub = transparent_ps_.sub("ResourceBind", -FLT_MAX);

    bind_surface_resources(inst_, sub);
  }
  {
    no_depth_ps_.init();
    PassMain::Sub &sub = no_depth_ps_.sub("ResourceBind", -FLT_MAX);
    bind_surface_resources(inst_, sub);
  }
  {
    outline_occlusion_ps_.init();
    outline_occlusion_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    outline_occlusion_ps_.bind_resources(inst_.uniform_data);
    outline_occlusion_ps_.bind_resources(inst_.velocity);
    outline_occlusion_ps_.bind_resources(inst_.sampling);
    outline_occlusion_ps_.bind_resources(inst_.render_textures);
    outline_occlusion_ps_.bind_resources(inst_.lights);
  }
  {
    gpu::Shader *sh = inst_.shaders.static_shader_get(TRANSPARENCY_RESOLVE);

    shared_.resolve_ps.init();
    shared_.resolve_ps.state_set(DRW_STATE_WRITE_COLOR);
    shared_.resolve_ps.shader_set(sh);
    shared_.resolve_ps.bind_texture("transparency_r_tx", &shared_.transp_buffer.r_channel_tx);
    shared_.resolve_ps.bind_texture("transparency_g_tx", &shared_.transp_buffer.g_channel_tx);
    shared_.resolve_ps.bind_texture("transparency_b_tx", &shared_.transp_buffer.b_channel_tx);
    shared_.resolve_ps.bind_texture("transparency_a_tx", &shared_.transp_buffer.a_channel_tx);
    shared_.resolve_ps.bind_texture("combined_tx", &shared_.resolve_input_tx);
    shared_.resolve_ps.bind_image("rp_color_img", &inst_.render_buffers.rp_color_tx);
    shared_.resolve_ps.bind_image("rp_value_img", &inst_.render_buffers.rp_value_tx);
    shared_.resolve_ps.bind_resources(inst_.uniform_data);
    shared_.resolve_ps.push_constant("accumulate_transparent", &shared_.accumulate_transparent);
    shared_.resolve_ps.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

void ForwardLayer::end_sync()
{
  inst_.pipelines.data.use_monochromatic_transmittance = !use_colored_transparency();
  prepass_.end_sync();
}

PassMain::Sub *ForwardLayer::prepass_opaque_add(const SurfaceDrawState &draw_state,
                                                GPUMaterial *gpumat,
                                                bool has_motion)
{
  BLI_assert_msg(draw_state.is_outline_shell ||
                     GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) == false,
                 "Forward Transparent should be registered directly without calling "
                 "PipelineModule::material_add()");

  /* If material is fully additive or transparent, we can skip the opaque prepass. */
  /* TODO(fclem): To skip it, we need to know if the transparent BSDF is fully white AND if there
   * is no mix shader (could do better constant folding but that's expensive). */

  has_opaque_ = true;
  inst_.lights.tag_front_light_shader_needed();
  PassMain::Sub *pass = prepass_.add(draw_state, gpumat, has_motion, true);
  if (!draw_state.is_outline_shell && inst_.scene->eevee.use_outline &&
      GPU_material_has_outline_output(gpumat))
  {
    pass->bind_image(OUTLINE_COLOR_SLOT, &inst_.render_buffers.outline_color_tx);
    pass->bind_image(OUTLINE_INFO_SLOT, &inst_.render_buffers.outline_info_tx);
  }
  return pass;
}

PassMain::Sub *ForwardLayer::stencil_opaque_add(blender::Material *blender_mat,
                                                GPUMaterial *gpumat,
                                                bool has_motion,
                                                bool force_write_id)
{
  PassMain::Sub *pass = material_stencil_pass_add(
      stencil_ps_, inst_, blender_mat, gpumat, has_motion, force_write_id, false);
  has_stencil_ |= pass != nullptr;
  return pass;
}

static bool forward_material_has_hardware_shadow(GPUMaterial *material)
{
  gpu::Shader *shader = GPU_material_get_shader(material);
  return shader && GPU_shader_get_uniform(shader, "forward_shadow_options") >= 0;
}

PassMain::Sub *ForwardLayer::material_opaque_add(const Object *ob,
                                                 const SurfaceDrawState &draw_state,
                                                 GPUMaterial *gpumat)
{
  BLI_assert_msg(GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) == false,
                 "Forward Transparent should be registered directly without calling "
                 "PipelineModule::material_add()");
  has_holdout_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_HOLDOUT) ||
                  (ob->base_flag & BASE_HOLDOUT) || (ob->visibility_flag & OB_HOLDOUT);
  PassMain::Sub *pass = get_opaque_subpass(draw_state, gpumat);
  has_opaque_ = true;
  inst_.lights.tag_front_light_shader_needed();
  PassMain::Sub *sub_pass = &pass->sub(GPU_material_get_name(gpumat));
  bind_npr_shadow_surface(*sub_pass, inst_, GPU_material_principled_npr_v2_has(gpumat));
  return sub_pass;
}

PassMain::Sub *ForwardLayer::material_no_depth_add(const Object *ob,
                                                   blender::Material *blender_mat,
                                                   const SurfaceDrawState &draw_state,
                                                   GPUMaterial *gpumat)
{
  BLI_assert_msg(draw_state.color_write,
                 "No-depth visible pass is only used by materials that write color.");
  DRWState state = surface_write_state(draw_state, true, false) |
                   DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state |
                   material_surface_cull_state(draw_state.cull_method);
  state = material_ztest_state_replace(
      state, draw_state.ztest_mode, inst_.film.depth.test_state);

  has_opaque_ = true;
  has_no_depth_ = true;
  has_holdout_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_HOLDOUT) ||
                  (ob->base_flag & BASE_HOLDOUT) || (ob->visibility_flag & OB_HOLDOUT);
  inst_.lights.tag_front_light_shader_needed();
  float sorting_value = math::dot(float3(ob->object_to_world().location()), camera_forward_);
  PassMain::Sub *pass = &no_depth_ps_.sub(GPU_material_get_name(gpumat), sorting_value);
  bind_npr_shadow_surface(*pass, inst_, GPU_material_principled_npr_v2_has(gpumat));
  pass->state_set(state);
  pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  pass->push_constant("surface_cull_mode", int(draw_state.cull_method));
  if (!draw_state.is_outline_shell) {
    material_stencil_test_only_state_set(*pass, blender_mat);
  }
  pass->bind_resources(inst_.lights);
  inst_.lights.bind_front_light_shader_resources(*pass);
  return pass;
}

static bool forward_material_needs_lighting(GPUMaterial *material)
{
  const eGPUMaterialFlag lighting = GPU_MATFLAG_DIFFUSE | GPU_MATFLAG_GLOSSY |
                                   GPU_MATFLAG_REFRACT | GPU_MATFLAG_SUBSURFACE |
                                   GPU_MATFLAG_TRANSLUCENT | GPU_MATFLAG_LIGHTING |
                                   GPU_MATFLAG_NPR_FOREACH_LIGHT | GPU_MATFLAG_GLSL_LIGHT_ACCESS;
  return GPU_material_flag_get(material, lighting);
}

static bool material_needs_native_shadows(GPUMaterial *material,
                                          const blender::Material &blender_mat,
                                          bool forward,
                                          bool forward_hardware_shadow)
{
  gpu::Shader *shader = GPU_material_get_shader(material);
  const bool has_shadow_scene = shader &&
                                GPU_shader_get_uniform(shader, "forward_shadow_options") >= 0;
  const bool query_thickness = (blender_mat.blend_flag & MA_BL_THICKNESS_FROM_SHADOW) &&
                               GPU_material_flag_get(material,
                                                     GPU_MATFLAG_SUBSURFACE | GPU_MATFLAG_REFRACT |
                                                         GPU_MATFLAG_TRANSLUCENT);
  const bool has_queries =
      has_shadow_scene &&
      (GPU_shader_get_ssbo_binding(shader, "forward_receiver_words") < 0 ||
       GPU_material_flag_get(material,
                             GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_LIGHTING |
                                 GPU_MATFLAG_NPR_FOREACH_LIGHT | GPU_MATFLAG_GLSL_LIGHT_ACCESS) ||
       GPU_material_principled_npr_v2_has(material) || query_thickness);
  const eGPUMaterialNPRFeature npr_shadows = GPU_MAT_NPR_SHADOW_STABLE |
                                             GPU_MAT_NPR_SHADOW_TEMPORAL |
                                             GPU_MAT_NPR_SHADOW_SOFT;
  return (!has_queries && GPU_material_flag_get(material, GPU_MATFLAG_SHADOW_OFFSET)) ||
         (forward && !forward_hardware_shadow &&
          GPU_material_flag_get(material, GPU_MATFLAG_GLSL_SHADOW_ACCESS)) ||
         (!has_queries && !forward_hardware_shadow &&
          GPU_material_flag_get(material, GPU_MATFLAG_SHADER_INFO_SHADOW_OFFSET)) ||
         (forward && !has_queries && (GPU_material_npr_features_get(material) & npr_shadows) != 0) ||
         (forward && !forward_hardware_shadow && GPU_material_has_depth_offset_output(material) &&
          !GPU_material_flag_get(material, GPU_MATFLAG_FORWARD_SHADOW_INDEPENDENT)) ||
         ((blender_mat.blend_flag & MA_BL_THICKNESS_FROM_SHADOW) && !has_queries &&
          GPU_material_flag_get(material, GPU_MATFLAG_SUBSURFACE | GPU_MATFLAG_REFRACT |
                                             GPU_MATFLAG_TRANSLUCENT));
}

void ForwardLayer::transparent_add(const Object *ob,
                                   const float3 &ob_location,
                                   blender::Material *blender_mat,
                                   GPUMaterial *gpumat,
                                   PassMain::Sub *&r_prepass_subpass,
                                   PassMain::Sub *&r_material_subpass,
                                   const SurfaceDrawState *state_override)
{
  const SurfaceDrawState draw_state = state_override ? *state_override :
                                                       surface_draw_state_body(*blender_mat);
  DRWState prepass_state = surface_write_state(draw_state, false, true) |
                           DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state;
  prepass_state = material_ztest_state_replace(
      prepass_state, draw_state.ztest_mode, inst_.film.depth.test_state);
  prepass_state |= material_surface_cull_state(draw_state.cull_method);

  DRWState material_state = surface_write_state(draw_state, true, false) |
                            DRW_STATE_BLEND_TRANSPARENCY | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                            inst_.film.depth.test_state;
  material_state = material_ztest_state_replace(
      material_state, draw_state.ztest_mode, inst_.film.depth.test_state);
  material_state |= material_surface_cull_state(draw_state.cull_method);

  has_transparent_ = true;
  const bool hardware_shadows = forward_material_has_hardware_shadow(gpumat);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_RAW_SHADOW_MAP)) {
    inst_.pipelines.require_native_shadows("custom shader reads shadow-map texels", blender_mat->id.name + 2);
  }
  if ((forward_material_needs_lighting(gpumat) && !hardware_shadows) ||
      material_needs_native_shadows(gpumat, *blender_mat, true, hardware_shadows))
  {
    inst_.pipelines.require_native_shadows("a blended material needs unsupported shadow lighting", blender_mat->id.name + 2);
  }
  if (GPU_material_has_shader_info_shadow_classification(gpumat)) {
    inst_.shadows.tag_caster_atlas_needed();
  }
  has_colored_transparency_ |= GPU_material_flag_get(gpumat,
                                                     GPU_MATFLAG_TRANSPARENT_MAYBE_COLORED);
  has_holdout_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_HOLDOUT) ||
                  (ob->base_flag & BASE_HOLDOUT) || (ob->visibility_flag & OB_HOLDOUT);
  /* Must be checked here too,
   * since this function is not called from PipelineModule::material_add. */
  inst_.pipelines.has_raycast |= GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);
  inst_.lights.tag_front_light_shader_needed();

  /* Transparent needs to use one sub pass per object to support reordering.
   * NOTE: Pre-pass needs to be created first in order to be sorted first. */
  float sorting_value = math::dot(ob_location, camera_forward_);

  const bool has_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);

  /* Prepass */
  if (!draw_state.is_outline_shell && (blender_mat->blend_flag & MA_BL_HIDE_BACKFACE)) {
    /* A nonstandard transparent prepass may reveal fragments behind the initial depth. */
    transparent_depth_can_recede_ |= draw_state.depth_write &&
                                     !ELEM(draw_state.ztest_mode,
                                           MA_ZTEST_LESS_EQUAL,
                                           MA_ZTEST_LESS,
                                           MA_ZTEST_EQUAL,
                                           MA_ZTEST_NEVER);
    PassMain::Sub *pass = &transparent_ps_.sub(GPU_material_get_name(gpumat), sorting_value);
    pass->state_set(prepass_state);
    pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
    inst_.raytracing.bind_hardware_material_scene(*pass, gpumat);
    if (hardware_shadows) {
      pass->push_constant("forward_shadow_options", float4(0));
    }
    pass->push_constant("surface_cull_mode", int(draw_state.cull_method));
    material_stencil_test_only_state_set(*pass, blender_mat);
    if (has_raycast) {
      pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
      pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst_.render_buffers.raycast_object_id_tx);
      pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.raycast_normal_tx);
    }
    r_prepass_subpass = pass;
    inst_.pipelines.deferred.bind_stencil_read_resources(*pass, gpumat);
  }

  /* Material */
  {
    PassMain::Sub *pass = &transparent_ps_.sub(GPU_material_get_name(gpumat), sorting_value);
    pass->state_set(material_state);
    pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
    inst_.raytracing.bind_hardware_material_scene(*pass, gpumat);
    pass->push_constant("surface_cull_mode", int(draw_state.cull_method));
    if (!draw_state.is_outline_shell) {
      material_stencil_test_only_state_set(*pass, blender_mat);
    }
    pass->bind_resources(inst_.lights);
    inst_.lights.bind_front_light_shader_resources(*pass);
    if (has_raycast) {
      pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
      pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst_.render_buffers.raycast_object_id_tx);
      pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.raycast_normal_tx);
    }
    r_material_subpass = pass;
    inst_.pipelines.deferred.bind_stencil_read_resources(*pass, gpumat);
    bind_npr_shadow_surface(*pass, inst_, GPU_material_principled_npr_v2_has(gpumat));
  }
}

PassMain::Sub *ForwardLayer::outline_occlusion_add(blender::Material *blender_mat,
                                                   GPUMaterial *gpumat)
{
  if (gpumat == nullptr) {
    return nullptr;
  }

  DRWState state = DRW_STATE_WRITE_DEPTH | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                   inst_.film.depth.test_state;
  state = material_ztest_state_replace(
      state, material_ztest_mode(blender_mat), inst_.film.depth.test_state);
  state |= material_surface_cull_state(material_surface_cull_method(blender_mat));

  has_outline_occluders_ = true;
  PassMain::Sub *pass = &outline_occlusion_ps_.sub(GPU_material_get_name(gpumat));
  pass->state_set(state);
  pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  inst_.raytracing.bind_hardware_material_scene(*pass, gpumat);
  pass->push_constant("surface_cull_mode", int(material_surface_cull_method(blender_mat)));
  material_stencil_test_only_state_set(*pass, blender_mat);
  return pass;
}

void ForwardShared::TransparencyBuffer::acquire(int2 extent, bool use_colored_transparency)
{
  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;

  if (!use_colored_transparency) {
    r_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, usage);
    /* Dummy texture for validation. Will not be sampled or attached. */
    g_channel_tx.acquire_2d(int2(1), gpu::TextureFormat::UNORM_8_8_8_8);
    b_channel_tx.acquire_2d(int2(1), gpu::TextureFormat::UNORM_8_8_8_8);
    a_channel_tx.acquire_2d(int2(1), gpu::TextureFormat::UNORM_8_8_8_8);
  }
  else {
    r_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, usage);
    g_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, usage);
    b_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, usage);
    a_channel_tx.acquire_2d(extent, gpu::TextureFormat::UNORM_8_8, usage);
  }
}

void ForwardShared::TransparencyBuffer::release()
{
  r_channel_tx.release();
  g_channel_tx.release();
  b_channel_tx.release();
  a_channel_tx.release();
}

bool ForwardLayer::use_colored_transparency() const
{
  /* The monochromatic transparent path regressed on this branch and only preserves the first
   * radiance channel in final renders. Forward opaque and custom depth-test/no-depth draws also
   * resolve through this path, and must preserve combined color when their depth test fails. */
  return has_opaque_ || has_no_depth_ || has_transparent_ || has_holdout_;
}

bool ForwardLayer::has_outline_occluders() const
{
  return has_outline_occluders_;
}

void ForwardLayer::render_outline_occlusion(View &view, Framebuffer &outline_occlusion_fb)
{
  if (!has_outline_occluders_) {
    return;
  }

  GPU_debug_group_begin("Forward.OutlineOcclusion");
  outline_occlusion_fb.bind();
  inst_.manager->submit(outline_occlusion_ps_, view);
  GPU_debug_group_end();
}

void ForwardLayer::render_dlss_guides(View &view, Framebuffer &framebuffer)
{
  framebuffer.bind();
  prepass_.render(view, nullptr, false);
  if (has_stencil_) {
    inst_.raytracing.submit_material_pass(stencil_ps_, view, false);
  }
}

void ForwardLayer::render_prepass_only(View &view, Framebuffer &prepass_fb)
{
  if (!has_opaque_ && !has_transparent_ && !has_no_depth_ && !has_stencil_) {
    return;
  }

  prepass_fb.bind();
  prepass_.render(view, nullptr, true);
  if (has_stencil_) {
    inst_.raytracing.submit_material_pass(stencil_ps_, view, false);
  }
}

void ForwardLayer::render(View &view,
                          gpu::Texture *depth_tx,
                          Framebuffer &prepass_fb,
                          Framebuffer &transparent_fb,
                          Framebuffer &combined_fb,
                          int2 extent)
{
  /* We need to ensure the pipeline runs if outputting the transparent render-pass (see #154895). */
  if (!has_transparent_ && !has_opaque_ && !has_no_depth_ &&
      inst_.render_buffers.data.transparent_id == -1)
  {
    return;
  }
  inst_.hiz_buffer.swap_layer();

  const bool needs_transparency_resolve = has_opaque_ || has_no_depth_ || has_transparent_ ||
                                          inst_.render_buffers.data.transparent_id != -1;
  const bool use_colored_transparency = needs_transparency_resolve &&
                                        this->use_colored_transparency();
  const bool32_t use_monochromatic_transmittance = !use_colored_transparency;
  if (inst_.pipelines.data.use_monochromatic_transmittance != use_monochromatic_transmittance) {
    inst_.pipelines.data.use_monochromatic_transmittance = use_monochromatic_transmittance;
    inst_.uniform_data.push_update();
  }

  GPU_debug_group_begin("Forward.Opaque");

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardPrepass);
    prepass_fb.bind();
    prepass_.render(view, nullptr, true);
  }

  if (has_stencil_) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardPrepass);
    prepass_fb.bind();
    inst_.raytracing.submit_material_pass(stencil_ps_, view, false);
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardHiZUpdate);
    inst_.hiz_buffer.set_dirty();
    inst_.hiz_buffer.update();
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainForwardShadowSetup);
    if (!inst_.path_tracing.enabled()) {
      inst_.shadows.set_view(view, extent, TelemetryShadowContext::MainView);
      inst_.shadows.render(view, extent);
    }
    inst_.shadows.invalidate_node_cache();
  }
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainForwardProbeSetup);
    inst_.volume_probes.set_view(view);
    inst_.sphere_probes.set_view(view);
  }
  inst_.lights.eval_uniform_light_shaders(view);
  inst_.lights.eval_front_light_shaders(view, extent);

  if (needs_transparency_resolve) {
    ScopedTelemetrySample telemetry_sample(
        inst_.telemetry, TelemetryStageId::MainForwardTransparencySetup);
    shared_.transp_buffer.acquire(extent, use_colored_transparency);

    if (!use_colored_transparency) {
      /* NOTE: When using Vulkan this triggers a (false positive) validation warning about writing
       * to an attachment that isn't filled. The warning could be removed by adding dummy
       * attachments, recompiling the shader, etc. But it is not worth the hassle.
       *
       * VUID: Undefined-Value-ShaderOutputNotConsumed-DynamicRendering
       * MessageId: 0x46877e3e
       */
      transparent_fb.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx),
                            GPU_ATTACHMENT_TEXTURE(shared_.transp_buffer.r_channel_tx));
    }
    else {
      transparent_fb.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx),
                            GPU_ATTACHMENT_TEXTURE(shared_.transp_buffer.r_channel_tx),
                            GPU_ATTACHMENT_TEXTURE(shared_.transp_buffer.g_channel_tx),
                            GPU_ATTACHMENT_TEXTURE(shared_.transp_buffer.b_channel_tx),
                            GPU_ATTACHMENT_TEXTURE(shared_.transp_buffer.a_channel_tx));
    }

    transparent_fb.bind();

    if (use_colored_transparency) {
      /* Split channel targets. Radiance in 1st channel, transmittance in 2nd channel. */
      transparent_fb.clear_color(float4(0.0f, 1.0f, 0.0f, 0.0f));
    }
    else {
      transparent_fb.clear_color(float4(0.0f, 0.0f, 0.0f, 1.0f));
    }
  }

  GPU_debug_group_end();
  Vector<int4> tiles;
  tiles.append(int4(0, 0, extent.x, extent.y));
  while (!tiles.is_empty() && inst_.raytracing.hardware_shadow_error().empty()) {
    const int4 tile = tiles.pop_last();
    if (!inst_.raytracing.prepare_forward_shadows(
            view, depth_tx, extent, tile, !transparent_depth_can_recede_))
    {
      const int axis = tile.z >= tile.w ? 0 : 1;
      if (tile[axis + 2] <= 1) {
        inst_.raytracing.report_hardware_shadow_error("a single pixel exceeds the forward shadow replay budget");
        break;
      }
      int4 first = tile, second = tile;
      first[axis + 2] /= 2;
      second[axis] += first[axis + 2];
      second[axis + 2] -= first[axis + 2];
      tiles.append(second);
      tiles.append(first);
      continue;
    }
    transparent_fb.bind();
    const bool partial = tile.z != extent.x || tile.w != extent.y;
    if (partial) {
      GPU_scissor(UNPACK4(tile));
      GPU_scissor_test(true);
    }
    if (has_opaque_) {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardOpaque);
      inst_.raytracing.submit_material_pass(opaque_ps_, view);
    }
    if (has_no_depth_) {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardOpaque);
      inst_.raytracing.submit_material_pass(no_depth_ps_, view);
    }
    if (has_transparent_) {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardTransparent);
      inst_.raytracing.submit_material_pass(transparent_ps_, view);
    }
    if (partial) {
      GPU_scissor_test(false);
    }
    inst_.raytracing.finish_forward_shadows(view);
  }

  if (needs_transparency_resolve) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainForwardResolve);
    shared_.resolve_input_tx.acquire_2d(
        extent, GPU_texture_format(inst_.render_buffers.combined_tx), GPU_TEXTURE_USAGE_GENERAL);
    GPU_texture_copy(shared_.resolve_input_tx, inst_.render_buffers.combined_tx);
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                       GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    combined_fb.bind();
    inst_.manager->submit(shared_.resolve_ps, view);

    shared_.resolve_input_tx.release();
    shared_.transp_buffer.release();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Layer
 * \{ */

void DeferredLayerBase::gbuffer_pass_sync(Instance &inst)
{
  gbuffer_ps_.init();
  gbuffer_ps_.subpass_transition(GPU_ATTACHMENT_WRITE,
                                 {GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE});
  /* G-buffer. */
  inst.gbuffer.bind_optional_layers(gbuffer_ps_);
  /* RenderPasses & AOVs. */
  gbuffer_ps_.bind_image(RBUFS_COLOR_SLOT, &inst.render_buffers.rp_color_tx);
  gbuffer_ps_.bind_image(RBUFS_VALUE_SLOT, &inst.render_buffers.rp_value_tx);
  /* Cryptomatte. */
  gbuffer_ps_.bind_image(RBUFS_CRYPTOMATTE_SLOT, &inst.render_buffers.cryptomatte_tx);
  gbuffer_ps_.bind_image(OUTLINE_COLOR_SLOT, &inst.render_buffers.outline_color_tx);
  gbuffer_ps_.bind_image(OUTLINE_INFO_SLOT, &inst.render_buffers.outline_info_tx);
  /* Storage Buffer. */
  /* Textures. */
  gbuffer_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst.pipelines.utility_tx);
  gbuffer_ps_.bind_texture(OBJECT_ID_TEX_SLOT, &inst.render_buffers.object_id_tx);
  gbuffer_ps_.bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst.render_buffers.prepass_normal_tx);

  gbuffer_ps_.bind_resources(inst.uniform_data);
  gbuffer_ps_.bind_resources(inst.sampling);
  gbuffer_ps_.bind_resources(inst.hiz_buffer.front);
  gbuffer_ps_.bind_resources(inst.render_textures);
  gbuffer_ps_.bind_resources(inst.sphere_probes);
  gbuffer_ps_.bind_resources(inst.volume_probes);
  gbuffer_ps_.bind_resources(inst.cryptomatte);

  DRWState state = DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_EQUAL | DRW_STATE_WRITE_STENCIL |
                   DRW_STATE_CLIP_CONTROL_UNIT_RANGE | DRW_STATE_STENCIL_ALWAYS;

  static constexpr const char *subpass_names[2 /*Hybrid*/][2 /*Raycast*/]
                                            [EEVEE_SURFACE_CULL_METHOD_COUNT] = {
                                                {{"Deferred.NoRaycast.DoubleSided",
                                                  "Deferred.NoRaycast.BackCull",
                                                  "Deferred.NoRaycast.FrontCull"},
                                                 {"Deferred.Raycast.DoubleSided",
                                                  "Deferred.Raycast.BackCull",
                                                  "Deferred.Raycast.FrontCull"}},
                                                {{"Hybrid.NoRaycast.DoubleSided",
                                                  "Hybrid.NoRaycast.BackCull",
                                                  "Hybrid.NoRaycast.FrontCull"},
                                                 {"Hybrid.Raycast.DoubleSided",
                                                  "Hybrid.Raycast.BackCull",
                                                  "Hybrid.Raycast.FrontCull"}}};

  for (bool hybrid : {false, true}) {
    for (bool raycast : {false, true}) {
      for (int cull_method = 0; cull_method < EEVEE_SURFACE_CULL_METHOD_COUNT; cull_method++) {
        PassMain::Sub *&pass = gbuffer_subpasses_[hybrid][raycast][cull_method];
        pass = &gbuffer_ps_.sub(subpass_names[hybrid][raycast][cull_method]);
        pass->state_set(state | material_surface_cull_state(eMaterialCullMethod(cull_method)));
        if (hybrid) {
          pass->bind_resources(inst.lights);
          pass->bind_resources(inst.shadows);
          pass->bind_resources(inst.sphere_probes);
          pass->bind_resources(inst.volume_probes);
          if (is_probe_) {
            pass->bind_resources(inst.planar_probes.dummy_resources);
          }
          else {
            pass->bind_resources(inst.planar_probes);
          }
          pass->bind_texture(HIZ_PREVIOUS_LAYER_TEX_SLOT, &inst.hiz_buffer.back.ref_tx_);
          pass->bind_texture(RADIANCE_PREVIOUS_LAYER_TEX_SLOT, &radiance_behind_tx_);
        }
        if (raycast) {
          pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst.render_buffers.raycast_depth_tx);
          pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst.render_buffers.raycast_object_id_tx);
          pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst.render_buffers.raycast_normal_tx);
        }
      }
    }
  }

  closure_bits_ = CLOSURE_NONE;
  closure_count_ = 0;
  use_depth_offset_lighting_data_ = false;
  has_principled_npr_v2_ = false;
  has_surface_diffusion_ = false;
  radiance_behind_tx_ = nullptr;
}

template<typename F> void DeferredLayerBase::npr_pass_sync(Instance &inst, F callback)
{
  npr_ps_.init();
  npr_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst.pipelines.utility_tx);
  npr_ps_.bind_texture(SCENE_SHADOW_TEX_SLOT, &inst.pipelines.shadow_filter.texture_ref());
  npr_ps_.bind_image(RBUFS_COLOR_SLOT, &inst.render_buffers.rp_color_tx);
  npr_ps_.bind_image(RBUFS_VALUE_SLOT, &inst.render_buffers.rp_value_tx);
  npr_ps_.bind_image(OUTLINE_COLOR_SLOT, &inst.render_buffers.outline_color_tx);
  npr_ps_.bind_image(OUTLINE_INFO_SLOT, &inst.render_buffers.outline_info_tx);
  /* Bind manually to fixed slots before the sub-pass shader is selected.
   * `bind_resources(inst.gbuffer)` resolves sampler bindings from the active shader interface,
   * which is not available yet during probe NPR pass setup and can crash in viewport sync. */
  npr_ps_.bind_texture(GBUF_NORMAL_TEX_SLOT, &inst.gbuffer.normal_tx);
  npr_ps_.bind_texture(GBUF_HEADER_TEX_SLOT, &inst.gbuffer.header_tx);
  npr_ps_.bind_texture(GBUF_CLOSURE_TEX_SLOT, &inst.gbuffer.closure_tx);
  npr_ps_.bind_texture(OBJECT_ID_TEX_SLOT, &inst.render_buffers.object_id_tx);
  npr_ps_.bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst.render_buffers.prepass_normal_tx);
  npr_ps_.bind_resources(inst.uniform_data);
  npr_ps_.bind_resources(inst.sampling);
  npr_ps_.bind_resources(inst.hiz_buffer.front);
  npr_ps_.bind_resources(inst.render_textures);
  npr_ps_.bind_resources(inst.lights);
  inst.lights.bind_npr_front_light_shader_resources(npr_ps_);
  npr_ps_.bind_resources(inst.shadows);
  npr_ps_.bind_resources(inst.sphere_probes);
  npr_ps_.bind_resources(inst.volume_probes);
  npr_ps_.bind_texture(PT_NPR_COMPONENTS_TEX_SLOT, &inst.render_buffers.pt_components_tx);

  callback();

  DRWState state = DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_EQUAL |
                   DRW_STATE_CLIP_CONTROL_UNIT_RANGE;

  npr_double_sided_ps_ = &npr_ps_.sub("DoubleSided");
  npr_double_sided_ps_->state_set(state);

  npr_single_sided_ps_ = &npr_ps_.sub("BackCull");
  npr_single_sided_ps_->state_set(state | DRW_STATE_CULL_BACK);

  npr_front_cull_ps_ = &npr_ps_.sub("FrontCull");
  npr_front_cull_ps_->state_set(state | DRW_STATE_CULL_FRONT);
}

void DeferredLayer::begin_sync(bool refraction_layer)
{
  has_hardware_shadow_surface_ = false;
  has_outline_ = false;
  has_prepass_ = false;
  has_stencil_ = false;
  has_npr_aov_access_ = false;
  has_npr_refraction_ = false;
  needs_raster_alpha_ = false;
  emission_only_ = true;
  local_images_.clear();
  local_plans_.clear();
  surface_layer_count_ = 0;
  needs_local_owner_ = false;
  has_screen_displace_ = false;
  is_first_pass_ = true;
  stencil_ps_.init();
  world_surface_prepass_ps_.init();

  /* Make alpha hash scale sub-pixel so that it converges to a noise free image.
   * If there is motion, use pixel scale for stability. */
  bool alpha_hash_subpixel_scale = !inst_.is_viewport() || !inst_.velocity.camera_has_motion();
  inst_.pipelines.data.alpha_hash_scale = alpha_hash_subpixel_scale ? 0.1f : 1.0f;

  /* Clear user stencil to 0 for this frame while keeping an internal untouched marker. The
   * marker is cleared only by fragments that pass the current layer prepass, so secondary layer
   * outline clearing stays limited to pixels actually touched by this layer. The material GBuffer
   * pass later rewrites this bit with its normal THICKNESS_FROM_SHADOW meaning before lighting
   * evaluation. */
  const uint8_t prepass_untouched_stencil = uint8_t(StencilBits::THICKNESS_FROM_SHADOW);
  prepass_.init(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_ALWAYS,
                true,
                true,
                [&](PassMain &pass, bool first) {
                  pass.bind_resources(inst_.render_textures);
                  if (first) {
                    pass.clear_stencil(prepass_untouched_stencil);
                  }
                  pass.state_stencil(prepass_untouched_stencil, 0u, prepass_untouched_stencil);
                },
                refraction_layer);

  {
    gpu::Shader *sh = inst_.shaders.static_shader_get(DEFERRED_AOV_CLEAR);
    clear_aovs_ps_.init();
    clear_aovs_ps_.shader_set(sh);
    clear_aovs_ps_.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL);
    clear_aovs_ps_.bind_image("rp_color_img", &inst_.render_buffers.rp_color_tx);
    clear_aovs_ps_.bind_image("rp_value_img", &inst_.render_buffers.rp_value_tx);
    clear_aovs_ps_.bind_image("rp_cryptomatte_img", &inst_.render_buffers.cryptomatte_tx);
    clear_aovs_ps_.bind_resources(inst_.cryptomatte);
    clear_aovs_ps_.bind_resources(inst_.uniform_data);
    clear_aovs_ps_.state_stencil(EEVEE_STENCIL_INTERNAL_MASK,
                                 0x0u,
                                 uint8_t(StencilBits::THICKNESS_FROM_SHADOW));
  }
  {
    aov_clear_ps_.init();
    aov_clear_ps_.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL |
                            DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
    aov_clear_ps_.state_stencil(0x0u,
                                0x0u,
                                uint8_t(StencilBits::THICKNESS_FROM_SHADOW));
    aov_clear_ps_.shader_set(inst_.shaders.static_shader_get(DEFERRED_AOV_CLEAR));
    aov_clear_ps_.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
    aov_clear_ps_.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
    aov_clear_ps_.bind_image(OUTLINE_COLOR_SLOT, &inst_.render_buffers.outline_color_tx);
    aov_clear_ps_.bind_image(OUTLINE_INFO_SLOT, &inst_.render_buffers.outline_info_tx);
    aov_clear_ps_.bind_resources(inst_.uniform_data);
    aov_clear_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  this->gbuffer_pass_sync(inst_);
  if (inst_.path_tracing.enabled() &&
      dummy_black_array.ensure_2d_array(
          gpu::TextureFormat::DEFERRED_RADIANCE_FORMAT, int2(1), 3, GPU_TEXTURE_USAGE_GENERAL))
  {
    /* The direct radiance array stores packed integers. The texture constructor's optional
     * initial pixels are floats, which are invalid for an integer OpenGL texture. */
    dummy_black_array.clear(uint4(0));
  }
  this->npr_pass_sync(inst_, [&]() {
    npr_ps_.bind_texture(NPR_RADIANCE_TEX_SLOT, &npr_radiance_input_tx_);
    if (inst_.path_tracing.enabled()) {
      /* PT owns the lighting channels. Keep the legacy bindings valid for shader interfaces that
       * still declare them, while preventing an unacquired array/result from reaching Vulkan. */
      npr_ps_.bind_texture(DIRECT_RADIANCE_NPR_TX_SLOT_1, &dummy_black_array);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 0, &dummy_black);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 1, &dummy_black);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 2, &dummy_black);
    }
    else {
      npr_ps_.bind_texture(DIRECT_RADIANCE_NPR_TX_SLOT_1, &direct_radiance_txs_);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 0, &indirect_result_.closures[0]);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 1, &indirect_result_.closures[1]);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + 2, &indirect_result_.closures[2]);
    }
    npr_ps_.bind_resources(inst_.volume.result);
    npr_ps_.bind_texture(BACK_RADIANCE_TX_SLOT, &radiance_back_tx_);
    npr_ps_.bind_texture(BACK_HIZ_TX_SLOT, &npr_background_depth_tx_);
  });
}

bool DeferredLayer::do_merge_direct_indirect_eval(const Instance &inst)
{
  return !inst.raytracing.use_raytracing();
}

bool DeferredLayer::do_modify_radiance(const Instance &inst)
{
  return inst.sampling.use_clamp_direct() || inst.sampling.use_clamp_indirect() ||
         inst.sampling.use_direct_scale() || inst.sampling.use_indirect_scale();
}

bool DeferredLayer::do_split_direct_indirect_radiance(const Instance &inst)
{
  return do_merge_direct_indirect_eval(inst) &&
         (do_modify_radiance(inst) || inst.filter_materials.channels.split != 0);
}

void DeferredLayer::world_surface_sync(blender::Material *material,
                                       GPUMaterial *prepass,
                                       GPUMaterial *surface,
                                       GPUMaterial *npr)
{
  has_prepass_ = true;
  PassMain &pass = world_surface_prepass_ps_;
  /* Draw after the mesh prepass with a strict comparison, so ties belong to real geometry. */
  pass.state_set(DRW_STATE_WRITE_DEPTH | DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_STENCIL |
                 DRW_STATE_STENCIL_ALWAYS | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                 material_ztest_state(MA_ZTEST_LESS, inst_.film.depth.test_state));
  const uint8_t prepass_marker = uint8_t(StencilBits::THICKNESS_FROM_SHADOW);
  pass.state_stencil(prepass_marker, 0u, prepass_marker);
  pass.subpass_transition(
      GPU_ATTACHMENT_WRITE,
      {GPU_ATTACHMENT_WRITE, GPU_ATTACHMENT_WRITE, GPU_ATTACHMENT_WRITE, GPU_ATTACHMENT_WRITE});
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.velocity);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.render_textures);
  PassMain::Sub &prepass_material = pass.sub(GPU_material_get_name(prepass));
  prepass_material.material_set(*inst_.manager, prepass, true, inst_.anisotropic_filtering);
  inst_.raytracing.bind_hardware_material_scene(prepass_material, prepass);
  prepass_material.push_constant("surface_cull_mode", int(MA_SURFACE_CULL_NONE));
  prepass_material.push_constant("hwrt_cast_shadow_overlap", false);
  prepass_material.push_constant("hwrt_shadow_receiver", false);
  prepass_material.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  if (surface == nullptr) {
    return;
  }
  material_tag_shadow_resources(inst_.shadows, surface, MAT_PIPE_DEFERRED);
  inst_.pipelines.has_raycast |= GPU_material_flag_get(surface, GPU_MATFLAG_RAYCAST);
  if (GPU_material_flag_get(surface,
                            GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_GLSL_LIGHT_ACCESS |
                                GPU_MATFLAG_GLSL_SHADOW_ACCESS) ||
      (npr != nullptr &&
       GPU_material_flag_get(npr,
                             GPU_MATFLAG_SHADER_INFO | GPU_MATFLAG_GLSL_LIGHT_ACCESS |
                                 GPU_MATFLAG_GLSL_SHADOW_ACCESS |
                                 GPU_MATFLAG_NPR_FOREACH_LIGHT)))
  {
    inst_.pipelines.require_native_shadows(
        "World G-buffer surface uses custom lighting with native shadows",
        material ? material->id.name + 2 : nullptr);
  }
  const SurfaceDrawState draw_state = {MA_SURFACE_CULL_NONE, MA_ZTEST_LESS, true, true, false};
  PassMain::Sub *surface_pass = material_add(material, draw_state, surface);
  surface_pass->material_set(*inst_.manager, surface, true, inst_.anisotropic_filtering);
  inst_.pipelines.deferred.bind_stencil_read_resources(*surface_pass, surface);
  inst_.raytracing.bind_hardware_material_scene(*surface_pass, surface);
  surface_pass->bind_texture(GBUFFER_WORLD_OWNER_TEX_SLOT,
                             &inst_.render_buffers.prepass_normal_tx);
  surface_pass->push_constant("surface_cull_mode", int(MA_SURFACE_CULL_NONE));
  surface_pass->draw_procedural(GPU_PRIM_TRIS, 1, 3);

  if (npr != nullptr) {
    material_tag_shadow_resources(inst_.shadows, npr, MAT_PIPE_DEFERRED_NPR);
    inst_.pipelines.has_raycast |= GPU_material_flag_get(npr, GPU_MATFLAG_RAYCAST);
    /* A World surface has no mesh winding or material stencil state. */
    PassMain::Sub *npr_pass = npr_add(nullptr, npr);
    npr_pass->material_set(*inst_.manager, npr, true, inst_.anisotropic_filtering);
    inst_.pipelines.deferred.bind_stencil_read_resources(*npr_pass, npr);
    inst_.raytracing.bind_hardware_material_scene(*npr_pass, npr);
    npr_pass->bind_texture(GBUFFER_WORLD_OWNER_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
    npr_pass->push_constant("surface_cull_mode", int(MA_SURFACE_CULL_NONE));
    npr_pass->draw_procedural(GPU_PRIM_TRIS, 1, 3);
    inst_.pipelines.needs_npr_emission |= GPU_material_flag_get(npr, GPU_MATFLAG_NPR_EMISSION);
  }
}

void DeferredLayer::end_sync(bool is_first_pass,
                             bool is_last_pass,
                             bool next_layer_has_transmission)
{
  is_first_pass_ = is_first_pass;
  composite_decals_ = this == &inst_.pipelines.deferred.opaque_layer_ && closure_count_ > 0 &&
                      inst_.decals.has_gbuffer_draws();
  if (composite_decals_) {
    classify_ps_.init();
    closure_bits_ |= inst_.decals.closure_bits();
    closure_count_ = max_ii(closure_count_, to_gbuffer_bin_count(closure_bits_));
  }
  prepass_.end_sync(inst_.pipelines.deferred.uses_hardware_shadow_prepass() ||
                        inst_.pipelines.needs_npr_normal,
                    inst_.pipelines.needs_hardware_receiver_data() || has_screen_displace_ ||
                        !local_images_.is_empty());

  const bool has_any_closure = closure_bits_ != 0;
  /* We need the feedback output in case of refraction in the next pass (see #126455). */
  const bool is_layer_refracted = (next_layer_has_transmission && has_any_closure);
  const bool has_transmit_closure = (closure_bits_ & (CLOSURE_REFRACTION | CLOSURE_TRANSLUCENT));
  const bool has_reflect_closure = (closure_bits_ & (CLOSURE_REFLECTION | CLOSURE_DIFFUSE));
  const bool has_transparent_shader_to_rgba = (closure_bits_ & CLOSURE_TRANSPARENCY) &&
                                              (closure_bits_ & CLOSURE_SHADER_TO_RGBA);
  use_raytracing_ = (has_transmit_closure || has_reflect_closure) &&
                    inst_.raytracing.use_raytracing();
  use_clamp_direct_ = inst_.sampling.use_clamp_direct();
  use_clamp_indirect_ = inst_.sampling.use_clamp_indirect();
  const bool use_npr_radiance = inst_.pipelines.deferred.header_layer_count() >=
                                GBUF_NPR_HEADER_LAYER_COUNT;
  /* Is the radiance split for the combined pass. Must match what the light evaluation writes:
   * either ray-tracing writes the indirect radiance, or the light-probe evaluation does. */
  use_split_radiance_ = use_raytracing_ || do_split_direct_indirect_radiance(inst_) || use_npr_radiance;

  /* The first pass will never have any surfaces behind it. Nothing is refracted except the
   * environment. So in this case, disable tracing and fallback to probe. */
  use_screen_transmission_ = use_raytracing_ &&
                             (has_transmit_closure || has_transparent_shader_to_rgba) &&
                             !is_first_pass;
  use_screen_reflection_ = use_raytracing_ && has_reflect_closure;

  use_feedback_output_ = (use_raytracing_ || is_layer_refracted) &&
                          (!is_last_pass || use_screen_reflection_);
  /* Keep a resolved radiance feedback for every non-first layer so transmission/refraction can
   * always sample the already composited layer behind, matching the prototype pipeline. */
  use_feedback_output_ = use_feedback_output_ || !is_first_pass;

  /* Clear AOVs in case previous layers wrote to them. First pass always get clear buffer because
   * of #BackgroundPipeline::clear(). */
  if ((inst_.film.aovs_info.color_len > 0 || inst_.film.aovs_info.value_len > 0) && !is_first_pass) {
    clear_aovs_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  {
    RenderBuffersInfoData &rbuf_data = inst_.render_buffers.data;

    /* Add the stencil classification step at the end of the GBuffer pass. */
    {
      gpu::Shader *sh = inst_.shaders.static_shader_get(
          GPU_stencil_export_support() ? DEFERRED_TILE_CLASSIFY : DEFERRED_TILE_CLASSIFY_FALLBACK);
      /* Decals can change the number of closures after the final material replay. */
      PassMain &classification = composite_decals_ ? classify_ps_ : gbuffer_ps_;
      PassMain::Sub &sub = classification.sub("StencilClassify");
      sub.subpass_transition(GPU_ATTACHMENT_WRITE, /* Needed for depth test. */
                             {GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_READ, /* Header. */
                              GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_IGNORE});
      sub.shader_set(sh);
      if (GPU_stencil_classify_buffer_workaround()) {
        /* Binding any buffer to satisfy the binding. The buffer is not actually used. */
        sub.bind_ssbo("dummy_workaround_buf", &inst_.film.aovs_info);
      }
      sub.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_ALWAYS);
      if (GPU_stencil_export_support() && !has_stencil_) {
        /* The shader sets the stencil directly in one full-screen pass. */
        sub.state_stencil(uint8_t(StencilBits::HEADER_BITS),
                          /* Set by shader */ EEVEE_STENCIL_INTERNAL_MASK,
                          EEVEE_STENCIL_INTERNAL_MASK);
        sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      }
      else {
        /* The shader cannot set the stencil directly. So we do one full-screen pass for each
         * stencil bit we need to set and accumulate the result. */
        auto set_bit = [&](StencilBits bit) {
          sub.push_constant("current_bit", int(bit));
          sub.state_stencil(uint8_t(bit), EEVEE_STENCIL_INTERNAL_MASK, EEVEE_STENCIL_INTERNAL_MASK);
          sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
        };

        if (closure_count_ > 0) {
          set_bit(StencilBits::CLOSURE_COUNT_0);
        }
        if (closure_count_ > 1) {
          set_bit(StencilBits::CLOSURE_COUNT_1);
        }
        if (closure_bits_ & CLOSURE_TRANSMISSION) {
          set_bit(StencilBits::TRANSMISSION);
        }
      }
    }

    eval_light_ps_.init();
    combine_ps_.init();
    if (!inst_.path_tracing.enabled()) {
      /* GBUF_UNLIT stores emission directly in Combined. Keep classification and combine
       * for depth, normals and auxiliary outputs. The shadow pass itself needs Eval.Light. */
      const bool skip_lighting = emission_only_ && closure_bits_ == CLOSURE_EMISSION &&
                                 is_first_pass && is_last_pass && !next_layer_has_transmission &&
                                 this == &inst_.pipelines.deferred.opaque_layer_ &&
                                 rbuf_data.shadow_id == -1 && !use_split_radiance_ &&
                                 !use_feedback_output_ && !has_stencil_ && !has_outline_ &&
                                 !has_principled_npr_v2_ && !has_surface_diffusion_ &&
                                 !use_depth_offset_lighting_data_ && !has_screen_displace_ &&
                                 local_images_.is_empty() && npr_ps_.is_empty() &&
                                 world_surface_prepass_ps_.is_empty() && !composite_decals_ &&
                                 !inst_.decals.has_final_color_draws() &&
                                 !inst_.pipelines.forward.has_surface_draws() &&
                                 !inst_.render_textures.has_enabled() && !inst_.is_baking() &&
                                 !inst_.is_dlss_guide_render;
      if (!skip_lighting) {
        PassSimple &pass = eval_light_ps_;

        /* TODO(fclem): Could also skip if no material uses thickness from shadow. */
        if (closure_bits_ & CLOSURE_TRANSMISSION) {
          PassSimple::Sub &sub = pass.sub("Eval.ThicknessFromShadow");
          sub.shader_set(inst_.shaders.static_shader_get(DEFERRED_THICKNESS_AMEND));
          sub.bind_resources(inst_.lights);
          sub.bind_resources(inst_.shadows);
          sub.bind_resources(inst_.hiz_buffer.front);
          sub.bind_resources(inst_.uniform_data);
          sub.bind_resources(inst_.sampling);
          sub.bind_resources(inst_.render_textures);
          sub.bind_texture("utility_tx", &inst_.pipelines.utility_tx);
          sub.bind_texture("gbuf_header_tx", &inst_.gbuffer.header_tx);
          sub.bind_image("gbuf_normal_img", &inst_.gbuffer.normal_tx);
          sub.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL);
          /* Render where there is transmission and the thickness from shadow bit is set. */
          uint8_t stencil_bits = uint8_t(StencilBits::TRANSMISSION) |
                                 uint8_t(StencilBits::THICKNESS_FROM_SHADOW);
          sub.state_stencil(0x0u, stencil_bits, stencil_bits);
          sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
          sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
        }
        {
          const bool use_transmission = (closure_bits_ & CLOSURE_TRANSMISSION) != 0;
          const bool use_split_indirect = do_split_direct_indirect_radiance(inst_) ||
                                          use_npr_radiance;
          const bool use_lightprobe_eval = do_merge_direct_indirect_eval(inst_);
          const int light_closure_count = min_ii(3, closure_count_);
          const ShadowSceneData &shadow_scene = inst_.shadows.get_data();
          /* Decals and NPR can change the required variants until layer sync. A ready layer
           * must not mark a pending layer ready. Light baking uses its own shader set. */
          /* Final rendering repeats this sync after pending materials resolve. Queue the
           * visible prefix now and only block on the actual layer used for drawing. */
          const bool resync = inst_.is_image_render && !inst_.is_viewport() &&
                              (inst_.materials.queued_shaders_count > 0 ||
                               inst_.materials.queued_textures_count > 0);
          if (!inst_.is_baking() && light_closure_count > 0 &&
              !inst_.shaders.request_specializations(inst_.is_image_render && !resync,
                                                     light_closure_count,
                                                     use_transmission,
                                                     rbuf_data.shadow_id,
                                                     shadow_scene.ray_count,
                                                     shadow_scene.step_count,
                                                     use_split_indirect,
                                                     use_lightprobe_eval,
                                                     inst_.raytracing.use_hardware_shadows()) &&
              !resync)
          {
            inst_.loaded_shaders &= ~DEFERRED_LIGHTING_SHADERS;
          }
          PassSimple::Sub &sub = pass.sub("Eval.Light");
          /* Stencil rejects pixels without GBuffer data. Do not also depth-test this fullscreen pass:
           * materials that write gl_FragDepth can move the prepass depth outside the fullscreen
           * triangle compare range, leaving valid GBuffer pixels unlit. */
          /* WORKAROUND: Avoid rasterizer discard by enabling stencil write, but the shaders actually
           * use no fragment output. */
          sub.state_set(deferred_light_state);
          sub.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
          sub.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
          sub.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
          auto set_specialization_constants =
              [&](PassSimple::Sub &sub, gpu::Shader *sh, bool use_transmission) {
                sub.specialize_constant(sh, "render_pass_shadow_id", rbuf_data.shadow_id);
                sub.specialize_constant(sh, "use_split_indirect", use_split_indirect);
                sub.specialize_constant(sh, "use_lightprobe_eval", use_lightprobe_eval);
                sub.specialize_constant(sh, "use_transmission", use_transmission);
                sub.specialize_constant(sh, "use_hardware_rt_shadows",
                                          inst_.raytracing.hardware_shadow_ready());
                sub.specialize_constant(sh, "shadow_ray_count", &shadow_scene.ray_count);
                sub.specialize_constant(sh, "shadow_ray_step_count", &shadow_scene.step_count);
              };
          /* Submit the more costly ones first to avoid long tail in occupancy.
           * See page 78 of "SIGGRAPH 2023: Unreal Engine Substrate" by Hillaire & de Rousiers. */

          for (int i = light_closure_count - 1; i >= 0; i--) {
            gpu::Shader *sh = inst_.shaders.static_shader_get(
                eShaderType(DEFERRED_LIGHT_SINGLE + i));
            set_specialization_constants(sub, sh, false);
            sub.shader_set(sh);
            sub.bind_image("direct_radiance_imgs", &direct_radiance_txs_);
            sub.bind_image("indirect_radiance_1_img", &indirect_result_.closures[0]);
            sub.bind_image("indirect_radiance_2_img", &indirect_result_.closures[1]);
            sub.bind_image("indirect_radiance_3_img", &indirect_result_.closures[2]);
            sub.bind_resources(inst_.uniform_data);
            sub.bind_resources(inst_.gbuffer);
            sub.bind_texture("hardware_shadow_visibility_tx",
                               inst_.raytracing.hardware_shadow_visibility_tx());
            sub.bind_texture("hardware_shadow_overlap_tx",
                             inst_.raytracing.hardware_shadow_overlap_tx());
            sub.bind_resources(inst_.lights);
            inst_.lights.bind_light_shader_resources(sub);
            sub.bind_resources(inst_.shadows);
            sub.bind_resources(inst_.sampling);
            sub.bind_resources(inst_.render_textures);
            sub.bind_resources(inst_.hiz_buffer.front);
            bind_npr_shadow_surface(sub, inst_, true);
            sub.bind_resources(inst_.sphere_probes);
            sub.bind_resources(inst_.volume_probes);
            uint8_t compare_mask = uint8_t(StencilBits::CLOSURE_COUNT_0) |
                                   uint8_t(StencilBits::CLOSURE_COUNT_1) |
                                   uint8_t(StencilBits::TRANSMISSION);
            const uint8_t closure_stencil = uint8_t((i + 1) << 4);
            sub.state_stencil(0x0u, closure_stencil, compare_mask);
            sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
            if (use_transmission) {
              /* Separate pass for transmission BSDF as their evaluation is quite costly. */
              set_specialization_constants(sub, sh, true);
              sub.shader_set(sh);
              sub.state_stencil(
                  0x0u, closure_stencil | uint8_t(StencilBits::TRANSMISSION), compare_mask);
              sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
            }
          }
        }
      }
      {
        PassSimple &pass = combine_ps_;
        gpu::Shader *sh = inst_.shaders.static_shader_get(DEFERRED_COMBINE);
        /* TODO(fclem): Could specialize directly with the pass index but this would break it for
         * OpenGL and Vulkan implementation which aren't fully supporting the specialize
         * constant. */
        pass.specialize_constant(sh,
                                 "render_pass_diffuse_light_enabled",
                                 (rbuf_data.diffuse_light_id != -1) ||
                                     (rbuf_data.diffuse_color_id != -1));
        pass.specialize_constant(sh,
                                 "render_pass_specular_light_enabled",
                                 (rbuf_data.specular_light_id != -1) ||
                                     (rbuf_data.specular_color_id != -1));
        pass.specialize_constant(sh, "use_split_radiance", use_split_radiance_);
        pass.specialize_constant(
            sh, "use_radiance_feedback", use_feedback_output_ && do_modify_radiance(inst_));
        pass.specialize_constant(sh, "render_pass_normal_enabled", rbuf_data.normal_id != -1);
        pass.specialize_constant(sh, "render_pass_position_enabled", rbuf_data.position_id != -1);
        pass.specialize_constant(
            sh, "render_passes_denoising_depth_enabled", rbuf_data.denoising_depth_id != -1);
        pass.specialize_constant(
            sh, "render_passes_denoising_normal_enabled", rbuf_data.denoising_normal_id != -1);
        pass.specialize_constant(
            sh, "render_passes_denoising_roughness_enabled", rbuf_data.denoising_roughness_id != -1);
        pass.specialize_constant(sh,
                                 "render_passes_denoising_diffuse_albedo_enabled",
                                 rbuf_data.denoising_diffuse_albedo_id != -1);
        pass.specialize_constant(sh,
                                 "render_passes_denoising_specular_albedo_enabled",
                                 rbuf_data.denoising_specular_albedo_id != -1);
        pass.specialize_constant(sh,
                                 "use_albedo_roughness_weighting",
                                 (inst_.view_layer->eevee.denoising_pass_flags &
                                  EEVEE_DENOISING_PASS_USE_ALBEDO_ROUGHNESS_WEIGHTING) != 0);
        pass.shader_set(sh);
        /* Use stencil test to reject pixels not written by this layer. */
        pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ADD_FULL | DRW_STATE_STENCIL_NEQUAL);
        /* Render where stencil is not 0. */
        pass.state_stencil(0x0u, 0x0u, uint8_t(StencilBits::HEADER_BITS));
        pass.bind_texture("direct_radiance_txs", &direct_radiance_txs_);
        pass.bind_texture("indirect_radiance_1_tx", &indirect_result_.closures[0]);
        pass.bind_texture("indirect_radiance_2_tx", &indirect_result_.closures[1]);
        pass.bind_texture("indirect_radiance_3_tx", &indirect_result_.closures[2]);
        pass.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
        pass.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
        pass.bind_image("radiance_feedback_img", &radiance_feedback_tx_);
        pass.bind_resources(inst_.gbuffer);
        pass.bind_resources(inst_.uniform_data);
        pass.bind_resources(inst_.hiz_buffer.front);
        pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
        pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      }
    }
  }
}

PassMain::Sub *DeferredLayer::prepass_add(const SurfaceDrawState &draw_state,
                                          GPUMaterial *gpumat,
                                          bool has_motion,
                                          bool hide_from_raycast,
                                          bool force_write_id)
{
  has_prepass_ = true;
  return prepass_.add(draw_state, gpumat, has_motion, hide_from_raycast, force_write_id);
}

PassMain::Sub *DeferredLayerBase::stencil_add(blender::Material *blender_mat,
                                              GPUMaterial *gpumat,
                                              Instance &inst,
                                              DRWState /*depth_state*/,
                                              bool has_motion,
                                              bool force_write_id)
{
  return material_stencil_pass_add(
      stencil_ps_, inst, blender_mat, gpumat, has_motion, force_write_id, true);
}

PassMain::Sub *DeferredLayer::stencil_add(blender::Material *blender_mat,
                                          GPUMaterial *gpumat,
                                          bool has_motion,
                                          bool force_write_id)
{
  PassMain::Sub *pass = DeferredLayerBase::stencil_add(
      blender_mat, gpumat, inst_, inst_.film.depth.test_state, has_motion, force_write_id);
  has_stencil_ |= pass != nullptr;
  has_prepass_ |= pass != nullptr;
  return pass;
}

PassMain::Sub *DeferredLayer::material_add(blender::Material *blender_mat,
                                           const SurfaceDrawState &draw_state,
                                           GPUMaterial *gpumat)
{
  eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);
  const bool depth_only = !draw_state.color_write && draw_state.depth_write;
  if (depth_only) {
    emission_only_ = false;
    return nullptr;
  }
  /* Test the original bits before the synthetic emission used for empty closures. */
  emission_only_ &= closure_bits == CLOSURE_EMISSION && !draw_state.is_outline_shell;
  if (closure_bits == eClosureBits(0)) {
    /* Fix the case where there is no active closure in the shader.
     * In this case we force the evaluation of emission to avoid disabling the entire layer by
     * accident, see #126459. */
    closure_bits |= CLOSURE_EMISSION;
  }
  closure_bits_ |= closure_bits;
  closure_count_ = max_ii(closure_count_, count_bits_i(closure_bits));
  has_principled_npr_v2_ |= GPU_material_principled_npr_v2_has(gpumat);
  has_surface_diffusion_ |= GPU_material_surface_diffusion_has(gpumat);
  /* Shader Info needs the camera lighting resources, which MAT_PT_SURFACE cannot evaluate. */
  needs_raster_alpha_ |= (closure_bits & CLOSURE_TRANSPARENCY) &&
                         GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO);
  if (!draw_state.is_outline_shell) {
    use_depth_offset_lighting_data_ |= material_uses_depth_offset_lighting_data(blender_mat,
                                                                              gpumat);
    has_outline_ = has_outline_ || inst_.materials.material_uses_outline_control(blender_mat);
  }

  const bool needs_front_light_shader = material_needs_front_light_shader_resources(gpumat,
                                                                                   closure_bits);
  const bool uses_hybrid_pipeline = material_uses_hybrid_pipeline(gpumat);
  if (emission_only_) {
    emission_only_ = !uses_hybrid_pipeline && !needs_front_light_shader &&
                     !material_needs_lightprobe_resources(gpumat) &&
                     !GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST) &&
                     !GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_SHADOW_ACCESS) &&
                     !GPU_material_has_node_shadow_cache(gpumat) &&
                     !GPU_material_has_depth_offset_output(gpumat);
    for (const int channel : IndexRange(GPU_GBUFFER_OUTPUT_COUNT)) {
      if (GPU_material_has_gbuffer_output(gpumat, eGPUMaterialGBufferOutput(channel))) {
        emission_only_ = false;
        break;
      }
    }
  }
  if (needs_front_light_shader) {
    inst_.lights.tag_front_light_shader_needed();
  }
  PassMain::Sub *pass = get_gbuffer_subpass(draw_state, gpumat, uses_hybrid_pipeline);
  PassMain::Sub *material_pass = &pass->sub(GPU_material_get_name(gpumat));
  gpu::Shader *shader = GPU_pass_shader_get(GPU_material_get_pass(gpumat));
  if (bind_shader_info_hardware_shadow(inst_, *material_pass, shader)) {
    has_hardware_shadow_surface_ = true;
  }
  bind_npr_shadow_surface(*material_pass, inst_, GPU_material_principled_npr_v2_has(gpumat));
  if (GPU_material_has_node_shadow_cache(gpumat)) {
    inst_.shadows.bind_node_cache(*material_pass, gpumat);
  }
  if (!draw_state.is_outline_shell && inst_.scene->eevee.use_outline &&
      GPU_material_has_outline_output(gpumat))
  {
    material_pass->bind_image(OUTLINE_COLOR_SLOT, &inst_.render_buffers.outline_color_tx);
    material_pass->bind_image(OUTLINE_INFO_SLOT, &inst_.render_buffers.outline_info_tx);
  }
  if (needs_front_light_shader) {
    material_pass->bind_resources(inst_.lights);
    inst_.lights.bind_front_light_shader_resources(*material_pass);
    material_pass->bind_resources(inst_.shadows);
  }
  if (material_needs_lightprobe_resources(gpumat)) {
    material_pass->bind_resources(inst_.sphere_probes);
    material_pass->bind_resources(inst_.volume_probes);
    if (inst_.planar_probes.enabled()) {
      material_pass->bind_resources(inst_.planar_probes);
    }
    else {
      material_pass->bind_resources(inst_.planar_probes.dummy_resources);
    }
  }
  if (GPU_material_planar_probe_used(gpumat)) {
    material_pass->bind_resources(inst_.planar_probes);
  }
  /* Set stencil for some deferred specialized shaders. */
  uint8_t material_stencil_bits = 0u;
  if (blender_mat != nullptr && !draw_state.is_outline_shell &&
      (blender_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW))
  {
    material_stencil_bits |= uint8_t(StencilBits::THICKNESS_FROM_SHADOW);
  }
  /* This pass is shared by ShaderKey, so it must not carry per-material user stencil state.
   * The actual material sub-pass applies user stencil tests in material_surface_stencil_state_set().
   * We only set the internal EEVEE bits here; undefined areas are discarded by the GBuffer header. */
  material_pass->state_stencil(EEVEE_STENCIL_INTERNAL_MASK,
                               material_stencil_bits,
                               EEVEE_STENCIL_INTERNAL_MASK);

  return material_pass;
}

bool DeferredLayerBase::bind_shader_info_hardware_shadow(Instance &inst,
                                                       PassMain::Sub &pass,
                                                       gpu::Shader *shader)
{
  if (shader == nullptr) {
    return false;
  }
  const int slot = GPU_shader_get_sampler_binding(shader, "shader_info_hardware_visibility_tx");
  if (slot < 0) {
    return false;
  }
  pass.shader_set(shader);
  pass.bind_texture(slot, inst.raytracing.hardware_shadow_visibility_tx());
  const int overlap_slot = GPU_shader_get_sampler_binding(shader,
                                                          "shader_info_hardware_overlap_tx");
  if (overlap_slot >= 0) {
    pass.bind_texture(overlap_slot, inst.raytracing.hardware_shadow_overlap_tx());
  }
  pass.push_constant("shader_info_hardware_shadow_layers", &shader_info_hardware_shadow_layers_);
  return true;
}

void PipelineModule::register_pt_npr_inputs(const GPUMaterial *material)
{
  if (inst_.path_tracing.enabled()) {
    const eGPUMaterialNPRFeature features = GPU_material_npr_features_get(material);
    needs_pt_colors |= bool(features & GPU_MAT_NPR_LOBE_COLOR);
    const bool split_light = bool(features & GPU_MAT_NPR_SPLIT_LIGHT);
    needs_pt_components |= split_light;
    needs_pt_global_components |= split_light;
    needs_npr_emission |= split_light;
  }
}

PassMain::Sub *DeferredLayer::npr_add(blender::Material *blender_mat, GPUMaterial *gpumat)
{
  BLI_assert(GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR));
  inst_.pipelines.register_pt_npr_inputs(gpumat);
  use_depth_offset_lighting_data_ |= material_uses_depth_offset_lighting_data(blender_mat, gpumat);
  has_outline_ = has_outline_ || inst_.materials.material_uses_outline_control(blender_mat);
  has_npr_aov_access_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_AOV);
  has_npr_refraction_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_REFRACTION);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
      GPU_material_has_glsl_light_shader_eval(gpumat) ||
      GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS))
  {
    inst_.lights.tag_front_light_shader_needed();
  }
  PassMain::Sub *pass = material_surface_cull_pass_get(
      npr_double_sided_ps_, npr_single_sided_ps_, npr_front_cull_ps_, blender_mat);

  PassMain::Sub *material_pass = &pass->sub(GPU_material_get_name(gpumat));
  inst_.lights.bind_npr_front_light_shader_resources(*material_pass);

  /* Bind the material shader before setting NPR-specific push constants. */
  GPUPass *gpupass = GPU_material_get_pass(gpumat);
  gpu::Shader *shader = GPU_pass_shader_get(gpupass);
  material_pass->shader_set(shader);
  material_pass->push_constant("use_pt_npr_channels", &inst_.pipelines.needs_pt_colors);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST)) {
    RenderBuffers &buffers = inst_.render_buffers;
    material_pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &buffers.raycast_depth_tx);
    material_pass->bind_texture(OBJECT_ID_TEX_SLOT, &buffers.raycast_object_id_tx);
    material_pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &buffers.raycast_normal_tx);
  }
  const bool needs_shadow = bind_shader_info_hardware_shadow(inst_, *material_pass, shader);
  has_hardware_shadow_surface_ |= inst_.path_tracing.enabled() && needs_shadow;
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_REFRACTION)) {
    material_pass->push_constant("npr_background_resolved", &npr_background_resolved_);
  }
  if (inst_.scene->eevee.use_outline && GPU_material_has_outline_output(gpumat)) {
    material_pass->bind_image(OUTLINE_COLOR_SLOT, &inst_.render_buffers.outline_color_tx);
    material_pass->bind_image(OUTLINE_INFO_SLOT, &inst_.render_buffers.outline_info_tx);
  }
  if (GPU_material_has_node_shadow_cache(gpumat)) {
    inst_.shadows.bind_node_cache(*material_pass, gpumat);
  }
  material_pass->push_constant("use_split_radiance", &use_split_radiance_);
  material_pass->push_constant("use_radiance_input_for_combined", inst_.path_tracing.enabled());
  if (GPU_material_planar_probe_used(gpumat)) {
    material_pass->bind_resources(inst_.planar_probes);
  }

  return material_pass;
}

gpu::Texture *DeferredLayer::render(View &main_view,
                                    View &render_view,
                                    Framebuffer &prepass_fb,
                                    Framebuffer &combined_fb,
                                    Framebuffer &gbuffer_fb,
                                    int2 extent,
                                    RayTraceBuffer &rt_buffer,
                                    gpu::Texture *radiance_behind_tx,
                                    bool &volume_compute_done,
                           const bool early_stencil_stage)
{
  const bool run_early_stencil = early_stencil_stage &&
                                 (inst_.pipelines.deferred.has_early_stencil_ ||
                                  inst_.pipelines.deferred.has_stencil_readers_ ||
                                  inst_.pipelines.deferred.has_stencil_surface_readers_);
  if (this->is_empty() && !run_early_stencil) {
    return radiance_behind_tx;
  }

  radiance_behind_tx_ = radiance_behind_tx ? radiance_behind_tx : dummy_black;
  npr_background_resolved_ = inst_.pipelines.forward.background_resolved();
  inst_.pipelines.forward.begin_deferred_layer(extent);

  RenderBuffers &rb = inst_.render_buffers;

  const bool has_aovs = inst_.film.aovs_info.color_len > 0 || inst_.film.aovs_info.value_len > 0;
  /* Keep previous layer AOVs in the live render-pass buffer for NPR AOV Input.
   * Current-layer AOV Output writes naturally override them where the current material writes. */
  const bool preserve_npr_aov_input = !is_first_pass_ && has_npr_aov_access_ && has_aovs;

  constexpr eGPUTextureUsage usage_read = GPU_TEXTURE_USAGE_SHADER_READ;
  constexpr eGPUTextureUsage usage_write = GPU_TEXTURE_USAGE_SHADER_WRITE;
  constexpr eGPUTextureUsage usage_rw = usage_read | usage_write;

  if (use_screen_transmission_) {
    /* Update for refraction. */
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredHiZUpdate);
    inst_.hiz_buffer.update();
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredPrepass);
    GPU_framebuffer_bind(prepass_fb);
    /* Clear stencil buffer so that prepass can tag it. Then draw a full-screen triangle that will
     * clear AOVs for all the pixels touched by this layer. */
    GPU_framebuffer_clear_stencil(prepass_fb, 0xFFu);
    const bool draw_world_surface = !world_surface_prepass_ps_.is_empty() &&
                                    !(inst_.pipelines.data.draw_context &
                                      world_surface_capture_mask);
    prepass_.render(render_view, rb.depth_tx, true, rb.raycast_mesh_framebuffer());
    if (draw_world_surface && inst_.pipelines.has_raycast) {
      /* The Raycast depth copy precedes hidden geometry, which writes neither IDs nor normals.
       * Preserve the corresponding attachments before stencil and World modify them. */
      rb.raycast_snapshot_prepass();
    }
    if (has_stencil_) {
      inst_.raytracing.submit_material_pass(stencil_ps_, render_view, false);
    }
    if (draw_world_surface) {
      inst_.manager->submit(world_surface_prepass_ps_, render_view);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_FRAMEBUFFER);
    }
    if (!clear_aovs_ps_.is_empty() && !preserve_npr_aov_input) {
      inst_.manager->submit(clear_aovs_ps_);
    }
  }

  if (run_early_stencil) {
    inst_.pipelines.deferred.render_early_stencil(render_view, prepass_fb);
  }
  if (this->is_empty()) {
    return radiance_behind_tx;
  }

  if (closure_count_ == 0) {
    inst_.hiz_buffer.swap_layer();
    inst_.hiz_buffer.update();
    return radiance_behind_tx;
  }

  if (!is_first_pass_ && !preserve_npr_aov_input) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredPrepass);
    GPU_framebuffer_bind(prepass_fb);
    inst_.manager->submit(aov_clear_ps_, render_view);
  }

  inst_.hiz_buffer.swap_layer();
  /* Update for lighting pass or AO node. */
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredHiZUpdate);
    inst_.hiz_buffer.update();
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainDeferredProbeSetup);
    inst_.volume_probes.set_view(render_view);
    inst_.sphere_probes.set_view(render_view);
  }
  if (!inst_.path_tracing.enabled()) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainDeferredShadowSetup);
    inst_.shadows.set_view(render_view, extent, TelemetryShadowContext::MainView);
    inst_.shadows.render(render_view, extent);
    inst_.shadows.render_node_cache(render_view, extent);
  }
  inst_.lights.eval_uniform_light_shaders(render_view);
  inst_.lights.eval_front_light_shaders(render_view, extent);

  if (has_npr_refraction_ && !volume_compute_done) {
    /* NPR Refraction consumes integrated volume data before the final resolve. The caller owns the
     * once-per-view state so a new render sample or Render Texture capture gets a fresh compute. */
    inst_.volume.draw_compute(main_view, extent);
    volume_compute_done = true;
  }

  const bool has_layer_world_surface = !world_surface_prepass_ps_.is_empty() &&
                                       !(inst_.pipelines.data.draw_context &
                                         world_surface_capture_mask);
  const bool use_layer_mask = !is_first_pass_ && !has_layer_world_surface &&
                              inst_.raytracing.use_hardware_shadows();
  TextureFromPool refract_receiver_mask = {"HWRT.RefractReceiverMask"};
  if (use_layer_mask) {
    refract_receiver_mask.acquire_2d(
        extent, gpu::TextureFormat::UNORM_8, usage_rw);
    refract_receiver_mask.clear(float4(0.0f));
    GPU_framebuffer_bind(prepass_fb);
    PassSimple mask_ps("HWRT.RefractReceiverMask");
    mask_ps.init();
    mask_ps.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL |
                      DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
    mask_ps.state_stencil(0x0u, 0x0u, uint8_t(StencilBits::THICKNESS_FROM_SHADOW));
    mask_ps.shader_set(inst_.shaders.static_shader_get(RAY_RECEIVER_MASK));
    mask_ps.bind_image("receiver_mask_img", &refract_receiver_mask);
    mask_ps.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    mask_ps.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(mask_ps);
  }

  shader_info_hardware_shadow_layers_ = 0;
  const bool trace_before_material = has_hardware_shadow_surface_ &&
                                     inst_.raytracing.use_hardware_shadows();
  if (trace_before_material) {
    inst_.raytracing.render_hardware_shadows(
        render_view,
        rb.depth_tx,
        extent,
        true,
        nullptr,
        /*batch_deferred_tiles=*/true,
        use_layer_mask ? refract_receiver_mask.gpu_texture() : nullptr);
    if (*inst_.raytracing.hardware_shadow_ready()) {
      shader_info_hardware_shadow_layers_ = inst_.lights.hardware_shadow_layer_count();
    }
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                           TelemetryStageId::MainDeferredGBufferPass);
    /* Keep the stencil values produced by the 5.1-style material stencil prepass. Replaying the
     * pass here would run against the already-filled depth buffer and can prevent behind-surface
     * writers from restoring the mask before readers shade in the GBuffer pass. */
    inst_.gbuffer.bind(inst_.pipelines.forward.gbuffer_framebuffer(gbuffer_fb),
                       false,
                       !has_stencil_,
                       inst_.pipelines.forward.coverage_enabled());
    submit_gbuffer(render_view);
    if (shader_info_hardware_shadow_layers_ > 0) {
      inst_.shadows.log_consumer(render_view, "material", "ray_visibility");
    }
  }
  if (inst_.path_tracing.enabled()) {
    /* Keep the camera GBuffer alive until PT has evaluated lighting and transmission. */
    npr_background_depth_tx_ = inst_.pipelines.forward.background_depth();
    if (!npr_background_depth_tx_) {
      npr_background_depth_tx_ = inst_.hiz_buffer.back.ref_tx_;
    }
    radiance_back_tx_ = radiance_behind_tx_;
    return nullptr;
  }
  inst_.lights.eval_light_shaders(render_view, extent);

  /* Surface nodes, deferred lighting and NPR nodes share one visibility dispatch. */
  if (!trace_before_material) {
    inst_.raytracing.render_hardware_shadows(
        render_view,
        rb.depth_tx,
        extent,
        false,
        nullptr,
        /*batch_deferred_tiles=*/true,
        use_layer_mask ? refract_receiver_mask.gpu_texture() : nullptr);
  }

  /* Only three layers of closures are ever written,. */
  direct_radiance_txs_.acquire_2d_array(
      extent, max_ii(3, closure_count_), gpu::TextureFormat::DEFERRED_RADIANCE_FORMAT, usage_rw);

  /* Ray tracing can rewrite shared feedback before the combine and NPR passes. Preserve the
   * previous layer while it still contains that layer's visible radiance. */
  TextureFromPool npr_refraction_background = {"NPR Refraction Background"};
  if (has_npr_refraction_ && !inst_.pipelines.forward.background_resolved() &&
      use_feedback_output_ && radiance_behind_tx &&
      radiance_behind_tx == rt_buffer.radiance_feedback_tx.gpu_texture())
  {
    npr_refraction_background.acquire_2d(extent, GPU_texture_format(radiance_behind_tx), usage_rw);
    GPU_texture_copy(npr_refraction_background, radiance_behind_tx);
  }

  if (use_raytracing_) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredRaytrace);
    indirect_result_ = inst_.raytracing.render(
        rt_buffer, radiance_behind_tx, closure_bits_, render_view);
  }
  else if (use_split_radiance_) {
    indirect_result_ = inst_.raytracing.alloc_only(rt_buffer);
  }
  else {
    indirect_result_ = inst_.raytracing.alloc_dummy(rt_buffer);
  }

  if (!eval_light_ps_.is_empty()) {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredEvalLight);
    GPU_framebuffer_bind(combined_fb);
    inst_.manager->submit(eval_light_ps_, render_view);
    inst_.shadows.log_consumer(render_view, "deferred", *inst_.raytracing.hardware_shadow_ready() ?
                                                            "ray_visibility" : "native_or_unshadowed");
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredSubsurface);
    inst_.subsurface.render(
        direct_radiance_txs_, indirect_result_.closures[0], closure_bits_, render_view);
    render_surface_diffusion(render_view);
  }

  radiance_feedback_tx_ = rt_buffer.feedback_ensure(!use_feedback_output_, extent);
  npr_background_depth_tx_ = inst_.pipelines.forward.background_depth() != nullptr ?
                                 inst_.pipelines.forward.background_depth() :
                                 inst_.hiz_buffer.back.ref_tx_;
  radiance_back_tx_ = inst_.pipelines.forward.background_color() != nullptr ?
                          inst_.pipelines.forward.background_color() :
                      npr_refraction_background.is_valid() ?
                          npr_refraction_background.gpu_texture() :
                          (radiance_behind_tx ? radiance_behind_tx : radiance_feedback_tx_);

  const bool modify_radiance = do_modify_radiance(inst_);

  if (use_feedback_output_ && modify_radiance) {
    /* We need to do a copy before the combine pass (otherwise we have a dependency issue) to save
     * the emission and the previous layer's radiance. */
    GPU_texture_copy(radiance_feedback_tx_, rb.combined_tx);
  }

  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredCombine);
    GPU_framebuffer_bind(combined_fb);
    inst_.manager->submit(combine_ps_, render_view);
  }

  render_npr(render_view, combined_fb, extent);

  if (this == &inst_.pipelines.deferred.opaque_layer_ && !inst_.path_tracing.enabled() &&
      inst_.decals.has_final_color_draws())
  {
    inst_.decals.render_final_color(render_view, extent);
  }

  if (npr_refraction_background.is_valid()) {
    radiance_back_tx_ = nullptr;
    npr_refraction_background.release();
  }

  if (use_feedback_output_) {
    /* The texture returned to later transmission/refraction passes must contain the final visible
     * radiance, including any NPR rewrite. The pre-combine copy above is only an intermediate
     * source used when the combine shader needs read/write-safe feedback access. */
    GPU_texture_copy(radiance_feedback_tx_, rb.combined_tx);
  }

  indirect_result_.release();
  direct_radiance_txs_.release();

  inst_.pipelines.forward.end_deferred_layer(render_view, combined_fb);
  inst_.pipelines.deferred.debug_draw(render_view, combined_fb);

  return use_feedback_output_ ? radiance_feedback_tx_ : nullptr;
}

bool DeferredLayer::render_surface_diffusion(View &render_view)
{
  if (!has_surface_diffusion_) {
    return false;
  }
  /* PT supplies precolored radiance through the GBuffer. Only the raster path acquires
   * deferred light textures, so keep their unused descriptors valid on PT. */
  const bool pt = inst_.path_tracing.enabled();
  for (int bin = 0; bin < to_gbuffer_bin_count(closure_bits_); bin++) {
    gpu::Texture *direct = pt ? dummy_black_array.gpu_texture() : direct_radiance_txs_;
    gpu::Texture *indirect = pt ? dummy_black.gpu_texture() : indirect_result_.closures[bin];
    inst_.subsurface.render(direct, indirect, closure_bits_, render_view, bin);
  }
  return true;
}

void DeferredLayer::render_npr(View &render_view, Framebuffer &combined_fb, int2 extent)
{
  RenderBuffers &rb = inst_.render_buffers;
  if (!npr_ps_.is_empty() || !local_images_.is_empty()) {
    shader_info_hardware_shadow_layers_ = *inst_.raytracing.hardware_shadow_ready() ?
                                             inst_.lights.hardware_shadow_layer_count() : 0;
    gpu::Texture *shadow_source_tx = (rb.data.shadow_id >= 0) ? rb.rp_value_tx.gpu_texture() :
                                                                 nullptr;
    {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry,
                                             TelemetryStageId::MainDeferredShadowFilter);
      inst_.pipelines.shadow_filter.set_source(shadow_source_tx, rb.data.shadow_id);
      inst_.pipelines.shadow_filter.render(render_view, extent, rb.depth_tx);
    }

    TextureFromPool npr_radiance_input = {"NPR Radiance Input"};
    npr_radiance_input.acquire_2d(
        extent, GPU_texture_format(rb.combined_tx), GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
    npr_radiance_input_tx_ = npr_radiance_input;
    GPU_texture_copy(npr_radiance_input_tx_, rb.combined_tx);
    TextureFromPool field = {"NPR Screen Displace"};
    if (has_screen_displace_) {
      field.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16,
                       GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ);
      field.clear(float4(0.0f));
    }
    TextureFromPool local_owner("NPR.Local.Owner");
    if (needs_local_owner_) {
      local_owner.acquire_2d(extent, gpu::TextureFormat::UINT_32,
                             GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ);
      local_owner.clear(uint4(0u));
    }
    if (!npr_ps_.is_empty()) {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredNPR);
      GPU_framebuffer_bind(inst_.pipelines.forward.npr_framebuffer(combined_fb, field, local_owner));
      GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
      inst_.raytracing.submit_material_pass(
          npr_ps_, render_view, true, uint64_t(layer_key_ + 1024) * 2u + 2u);
      GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    }
    if (!local_images_.is_empty()) {
      ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::NPRGraph);
      render_local_images(render_view, extent, local_owner);
      combined_fb.bind();
    }
    if (has_screen_displace_) {
      combined_fb.bind();
      resolve_screen_displace(extent, field, npr_radiance_input_tx_);
      field.release();
    }
    npr_radiance_input_tx_ = nullptr;
    npr_radiance_input.release();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Pipeline
 *
 * Closure data are written to intermediate buffer allowing screen space processing.
 * \{ */

PassMain::Sub *DeferredPipeline::stencil_surface_add(blender::Material *material,
                                                     GPUMaterial *gpumat)
{
  if (gpumat == nullptr || GPU_material_status(gpumat) != GPU_MAT_SUCCESS) {
    return nullptr;
  }
  if (!GPU_material_stencil_marker_error(gpumat).is_empty()) {
    inst_.info_append("Material {}: {}",
                      material->id.name + 2,
                      GPU_material_stencil_marker_error(gpumat).data());
    return nullptr;
  }
  has_stencil_surface_writers_ = true;
  PassMain::Sub &pass = stencil_surface_ps_.sub(GPU_material_get_name(gpumat));
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                 DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state |
                 material_surface_cull_state(material_surface_cull_method(material)));
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.velocity);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.lights);
  pass.bind_resources(inst_.render_textures);
  pass.material_set(*inst_.manager, gpumat, true);
  inst_.raytracing.bind_hardware_material_scene(pass, gpumat);
  gpu::Shader *shader = GPU_material_get_shader(gpumat);
  if (shader && GPU_shader_get_ssbo_binding(shader, "light_cull_buf") >= 0) {
    if (GPU_shader_get_sampler_binding(shader, "light_shader_tx") >= 0) {
      inst_.lights.bind_front_light_shader_resources(pass);
    }
    pass.bind_resources(inst_.shadows);
  }
  pass.push_constant("surface_cull_mode", int(material_surface_cull_method(material)));
  pass.push_constant("hwrt_cast_shadow_overlap", false);
  pass.push_constant("hwrt_shadow_receiver", false);
  pass.push_constant("stencil_writer_reference", int(material->stencil_reference & 15));
  return &pass;
}

PassMain::Sub *DeferredPipeline::early_stencil_add(blender::Material *material,
                                                   GPUMaterial *gpumat)
{
  const MaterialStencilState stencil = material_stencil_state_get(material);
  if (!stencil.enabled || gpumat == nullptr || GPU_material_status(gpumat) != GPU_MAT_SUCCESS) {
    return nullptr;
  }
  if (!GPU_material_stencil_marker_error(gpumat).is_empty()) {
    inst_.info_append("Material {}: {}",
                      material->id.name + 2,
                      GPU_material_stencil_marker_error(gpumat).data());
    return nullptr;
  }
  for (const int op :
       {material->stencil_pass_op, material->stencil_fail_op, material->stencil_zfail_op})
  {
    if (ELEM(op, MA_STENCIL_OP_INCREMENT_CLAMP, MA_STENCIL_OP_DECREMENT_CLAMP)) {
      inst_.info_append("Material {}: Clamp stencil operations are unsupported for early markers",
                        material->id.name + 2);
      return nullptr;
    }
  }

  has_early_stencil_ = true;
  PassMain::Sub &pass = early_stencil_ps_.sub(GPU_material_get_name(gpumat),
                                              material_stencil_order(material));
  DRWState state = DRW_STATE_WRITE_STENCIL | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                   inst_.film.depth.test_state | stencil.test_state |
                   material_surface_cull_state(material_surface_cull_method(material));
  state = material_ztest_state_replace(
      state, material_ztest_mode(material), inst_.film.depth.test_state);
  pass.state_set(state);
  /* The marker framebuffer has no color attachments. Do not insert a subpass transition here:
   * OpenGL transitions also set the depth write mask, bypassing the draw state cache. */
  pass.state_stencil_op(stencil.fail, stencil.zfail, stencil.pass);
  pass.state_stencil(stencil.write_mask, stencil.reference, stencil.read_mask);
  pass.state_stencil_test(stencil.test);
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.velocity);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.render_textures);
  pass.bind_resources(inst_.lights);
  pass.material_set(*inst_.manager, gpumat, true);
  inst_.raytracing.bind_hardware_material_scene(pass, gpumat);
  gpu::Shader *shader = GPU_material_get_shader(gpumat);
  if (shader && GPU_shader_get_ssbo_binding(shader, "light_cull_buf") >= 0) {
    if (GPU_shader_get_sampler_binding(shader, "light_shader_tx") >= 0) {
      inst_.lights.bind_front_light_shader_resources(pass);
    }
    pass.bind_resources(inst_.shadows);
  }
  pass.push_constant("surface_cull_mode", int(material_surface_cull_method(material)));
  pass.push_constant("hwrt_cast_shadow_overlap", false);
  pass.push_constant("hwrt_shadow_receiver", false);
  return &pass;
}

void DeferredPipeline::bind_stencil_read_resources(PassMain::Sub &pass, GPUMaterial *gpumat)
{
  if (GPU_material_stencil_surface_readable(gpumat)) {
    has_stencil_surface_readers_ = true;
    pass.bind_texture("stencil_surface_value_tx",
                      &inst_.render_buffers.stencil_surface_value_tx,
                      GPUSamplerState::default_sampler());
    pass.bind_texture("stencil_surface_depth_tx",
                      &inst_.render_buffers.stencil_surface_depth_tx,
                      GPUSamplerState::default_sampler());
    pass.push_constant("stencil_surface_extent", &stencil_surface_extent_);
  }
  if (GPU_material_stencil_value_readable(gpumat)) {
    has_stencil_readers_ = true;
    pass.bind_texture("stencil_value_tx",
                      &inst_.render_buffers.stencil_value_tx,
                      GPUSamplerState::default_sampler());
  }
}

void DeferredPipeline::render_early_stencil(View &view, Framebuffer &prepass_fb)
{
  if (has_stencil_surface_readers_) {
    RenderBuffers &buffers = inst_.render_buffers;
    stencil_surface_extent_ = buffers.extent_get();
    const int divisor = 1 << math::clamp(inst_.scene->eevee.stencil_surface_resolution, 0, 2);
    const int2 extent = has_stencil_surface_writers_ ?
                            math::max((stencil_surface_extent_ + int2(divisor - 1)) / divisor,
                                      int2(1)) :
                            int2(1);
    const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
    buffers.stencil_surface_value_tx.acquire_2d(extent, gpu::TextureFormat::UINT_8, usage);
    buffers.stencil_surface_depth_tx.acquire_2d(
        extent, gpu::TextureFormat::SFLOAT_32_DEPTH, usage);
    buffers.stencil_surface_value_tx.clear(uint4(0));
    buffers.stencil_surface_depth_tx.clear(float4(0.0f));
    if (has_stencil_surface_writers_) {
      /* Reuse the depth shader's object-ID output location; other prepass outputs are discarded.
       * This depth attachment is independent of ordinary scene depth and never written by readers.
       */
      stencil_surface_fb_.ensure(GPU_ATTACHMENT_TEXTURE(buffers.stencil_surface_depth_tx),
                                 GPU_ATTACHMENT_NONE,
                                 GPU_ATTACHMENT_TEXTURE(buffers.stencil_surface_value_tx));
      stencil_surface_fb_.bind();
      inst_.raytracing.submit_material_pass(stencil_surface_ps_, view, false);
      GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
    }
  }
  if (has_early_stencil_) {
    early_stencil_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx));
    early_stencil_fb_.bind();
    inst_.raytracing.submit_material_pass(early_stencil_ps_, view, false);
  }
  if (has_stencil_readers_) {
    /* Allocate for an actual Surface view, including Render Texture captures inside an NR
     * guide instance. The depth/velocity-only guide path never runs this stage. */
    RenderBuffers &buffers = inst_.render_buffers;
    buffers.stencil_value_tx.acquire_2d(buffers.extent_get(),
                                       gpu::TextureFormat::UINT_8,
                                       GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT);
    buffers.stencil_value_tx.clear(uint4(0));
    /* Acquire the view after the current render-buffer allocation, never across resizes. */
    stencil_source_tx_ = inst_.render_buffers.depth_tx.stencil_view();
    stencil_snapshot_fb_.ensure(GPU_ATTACHMENT_NONE,
                                GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.stencil_value_tx));
    stencil_snapshot_fb_.bind();
    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(stencil_snapshot_ps_);
    GPU_memory_barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
  }
  prepass_fb.bind();
}

void DeferredPipeline::bind_local_lighting(PassSimple &pass)
{
  pass.bind_resources(inst_.gbuffer);
  const bool pt = inst_.pipelines.needs_pt_colors;
  pass.push_constant("use_pt_npr_channels", pt);
  if (pt) {
    RenderBuffers &rb = inst_.render_buffers;
    pass.bind_texture(PT_NPR_COMPONENTS_TEX_SLOT, &rb.pt_components_tx);
    pass.bind_texture(DIRECT_RADIANCE_NPR_TX_SLOT_1, &opaque_layer_.dummy_black_array);
    for (const int i : IndexRange(3)) {
      pass.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + i, &opaque_layer_.dummy_black);
    }
  }
  else {
    pass.bind_texture(DIRECT_RADIANCE_NPR_TX_SLOT_1, &opaque_layer_.direct_radiance_txs_);
    for (const int i : IndexRange(3)) {
      pass.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + i, &opaque_layer_.indirect_result_.closures[i]);
    }
  }
  pass.push_constant("use_split_radiance", opaque_layer_.use_split_radiance_);
}

void DeferredPipeline::begin_sync()
{
  has_stencil_surface_writers_ = false;
  has_stencil_surface_readers_ = false;
  stencil_surface_ps_.init();
  has_early_stencil_ = false;
  /* A viewport preview is a reader too, even when no material contains a Stencil Value node. */
  has_stencil_readers_ = inst_.is_viewport() && inst_.v3d != nullptr &&
                         inst_.v3d->shading.render_pass == EEVEE_RENDER_PASS_STENCIL_VALUE &&
                         inst_.v3d->shading.stencil_preview_source == V3D_STENCIL_PREVIEW_SNAPSHOT;
  early_stencil_ps_.init();
  stencil_snapshot_ps_.init();
  opaque_layer_.begin_sync();
  refraction_layers_.clear();
}

void DeferredPipeline::end_sync()
{
  if (has_stencil_readers_) {
    stencil_snapshot_ps_.state_set(DRW_STATE_WRITE_COLOR);
    stencil_snapshot_ps_.shader_set(inst_.shaders.static_shader_get(STENCIL_SNAPSHOT));
    stencil_snapshot_ps_.bind_texture(
        "stencil_source_tx", &stencil_source_tx_, GPUSamplerState::default_sampler());
    stencil_snapshot_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
  DeferredLayer *last_refraction_layer = nullptr;
  for (auto &[index, layer] : refraction_layers_) {
    if (!layer->is_empty()) {
      last_refraction_layer = layer.get();
    }
  }
  opaque_layer_.end_sync(true, last_refraction_layer == nullptr, last_refraction_layer != nullptr);

  /* An empty opaque pass makes only the first non-empty refraction layer the first pass.
   * Later layers need full-size feedback even in a scene containing only refractive objects. */
  bool is_first_pass = opaque_layer_.is_empty();
  for (auto &[index, layer] : refraction_layers_) {
    const bool is_empty = layer->is_empty();
    const bool is_last_pass = layer.get() == last_refraction_layer;
    layer->end_sync(is_first_pass, is_last_pass, !is_empty && !is_last_pass);
    if (!is_empty) {
      is_first_pass = false;
    }
  }

  inst_.pipelines.data.gbuffer_additional_data_layer_id = this->normal_layer_count() - 1;

  debug_pass_sync();
}

void DeferredPipeline::debug_pass_sync()
{
  Instance &inst = opaque_layer_.inst_;
  if (!ELEM(inst.debug_mode,
            eDebugMode::DEBUG_GBUFFER_EVALUATION,
            eDebugMode::DEBUG_GBUFFER_STORAGE))
  {
    return;
  }

  PassSimple &pass = debug_draw_ps_;
  pass.init();
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_CUSTOM);
  pass.shader_set(inst.shaders.static_shader_get(DEBUG_GBUFFER));
  pass.push_constant("debug_mode", int(inst.debug_mode));
  pass.bind_resources(inst.gbuffer);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
}

void DeferredPipeline::debug_draw(draw::View &view, gpu::FrameBuffer *combined_fb)
{
  Instance &inst = opaque_layer_.inst_;
  if (!ELEM(inst.debug_mode,
            eDebugMode::DEBUG_GBUFFER_EVALUATION,
            eDebugMode::DEBUG_GBUFFER_STORAGE))
  {
    return;
  }

  switch (inst.debug_mode) {
    case eDebugMode::DEBUG_GBUFFER_EVALUATION:
      inst.info_append("Debug Mode: Deferred Lighting Cost");
      break;
    case eDebugMode::DEBUG_GBUFFER_STORAGE:
      inst.info_append("Debug Mode: Gbuffer Storage Cost");
      break;
    default:
      /* Nothing to display. */
      return;
  }

  GPU_framebuffer_bind(combined_fb);
  inst.manager->submit(debug_draw_ps_, view);
}

bool PipelineModule::hardware_shadow_classifies_receivers() const
{
  return has_hardware_shadow_classification && inst_.raytracing.use_hardware_shadows();
}

bool PipelineModule::needs_hardware_receiver_data() const
{
  return (has_hardware_shadow_classification || has_hardware_receiver_depth) &&
         inst_.raytracing.use_hardware_shadows();
}

PassMain::Sub *PipelineModule::material_add(Object *ob,
                                            blender::Material *blender_mat,
                                            GPUMaterial *gpumat,
                                            eMaterialPipeline pipeline_type,
                                            eMaterialProbe probe_capture,
                                            const SurfaceDrawState &draw_state)
{
  if (pipeline_type == MAT_PIPE_SHADOW && draw_state.is_outline_shell && ob->type != OB_MESH) {
    require_native_shadows("an outline shell casts shadows", ob->id.name + 2);
  }
  if (ELEM(probe_capture, MAT_PROBE_NONE, MAT_PROBE_PLANAR, MAT_PROBE_REFLECTION) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR) && draw_state.depth_write &&
      ob->type == OB_MESH && material_uses_depth_offset_lighting_data(blender_mat, gpumat))
  {
    has_hardware_receiver_depth = true;
  }
  if (draw_state.color_write &&
      (ELEM(probe_capture, MAT_PROBE_PLANAR, MAT_PROBE_REFLECTION) ||
       (probe_capture == MAT_PROBE_NONE &&
        !((ob->visibility_flag & OB_HIDE_CAMERA) || (ob->base_flag & BASE_INDIRECT_ONLY)))) &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR, MAT_PIPE_FORWARD))
  {
    const bool forward_hardware_shadow = pipeline_type == MAT_PIPE_FORWARD &&
                                         forward_material_has_hardware_shadow(gpumat);
    if (GPU_material_flag_get(gpumat, GPU_MATFLAG_RAW_SHADOW_MAP)) {
      require_native_shadows("custom shader reads shadow-map texels", blender_mat->id.name + 2);
    }
    if (ob->type != OB_MESH &&
        (GPU_material_has_depth_offset_output(gpumat) ||
         GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_FOREACH_LIGHT | GPU_MATFLAG_LIGHTING))) {
      require_native_shadows("material lighting queries require a mesh receiver", blender_mat->id.name + 2);
    }
    if (GPU_material_has_shader_info_shadow_classification(gpumat)) {
      if (GPU_backend_get_type() == GPU_BACKEND_VULKAN && pipeline_type != MAT_PIPE_FORWARD &&
          ob->type == OB_MESH && draw_state.depth_write)
      {
        has_hardware_shadow_classification = true;
      }
      else if (!forward_hardware_shadow) {
        require_native_shadows("a material needs unsupported shadow classification", blender_mat->id.name + 2);
      }
    }
    if (pipeline_type == MAT_PIPE_FORWARD && forward_material_needs_lighting(gpumat) &&
        !forward_hardware_shadow)
    {
      require_native_shadows("a forward material uses unsupported lighting", blender_mat->id.name + 2);
    }
    else if (!forward_hardware_shadow && GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) &&
             (ob->type != OB_MESH || !draw_state.depth_write))
    {
      require_native_shadows("Shader Info requires a mesh receiver with depth or forward shadow data", blender_mat->id.name + 2);
    }
    else if (material_needs_native_shadows(
                 gpumat, *blender_mat, pipeline_type == MAT_PIPE_FORWARD, forward_hardware_shadow))
    {
      require_native_shadows("a material uses native shadow-map lighting", blender_mat->id.name + 2);
    }
    else if (GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_SHADOW_ACCESS) && ob->type != OB_MESH)
    {
      require_native_shadows("custom shadow lookup requires a mesh receiver", blender_mat->id.name + 2);
    }
  }

  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST)) {
    has_raycast = true;
  }
  if (pipeline_type == MAT_PIPE_DEFERRED_NPR) {
    needs_npr_emission |= GPU_material_flag_get(gpumat, GPU_MATFLAG_NPR_EMISSION);
  }
  const bool hide_from_raycast = ob->visibility_flag & OB_HIDE_RAYCAST;
  material_tag_shadow_resources(inst_.shadows, gpumat, pipeline_type);
  if (GPU_material_has_node_shadow_cache(gpumat) && probe_capture == MAT_PROBE_NONE &&
      ELEM(pipeline_type, MAT_PIPE_DEFERRED, MAT_PIPE_DEFERRED_NPR) && ob->type == OB_MESH &&
      !GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) &&
      !GPU_material_has_depth_offset_output(gpumat) && draw_state.depth_write &&
      draw_state.color_write && !draw_state.is_outline_shell)
  {
    inst_.shadows.tag_node_cache_needed(GPU_material_node_shadow_cache_quality(gpumat));
  }
  if (probe_capture == MAT_PROBE_REFLECTION) {
    switch (pipeline_type) {
      case MAT_PIPE_PREPASS_DEFERRED:
        return probe.prepass_add(blender_mat, gpumat, hide_from_raycast);
      case MAT_PIPE_DEFERRED:
        return probe.material_add(blender_mat, gpumat);
      case MAT_PIPE_DEFERRED_NPR:
        return probe.npr_add(blender_mat, gpumat);
      default:
        BLI_assert_unreachable();
        break;
    }
  }
  if (probe_capture == MAT_PROBE_PLANAR) {
    switch (pipeline_type) {
      case MAT_PIPE_PREPASS_PLANAR:
        return planar.prepass_add(blender_mat, gpumat, hide_from_raycast);
      case MAT_PIPE_DEFERRED:
        return planar.material_add(blender_mat, gpumat);
      case MAT_PIPE_DEFERRED_NPR:
        return planar.npr_add(blender_mat, gpumat);
      default:
        BLI_assert_unreachable();
        break;
    }
  }

  switch (pipeline_type) {
    case MAT_PIPE_OUTLINE_FREESTYLE:
      return inst_.outline.material_add(gpumat);
    case MAT_PIPE_OUTLINE_SHELL_SELF_DEPTH:
      /* Registered per instance, in its own depth-only framebuffer. */
      return nullptr;
    case MAT_PIPE_PREPASS_DEFERRED:
      return deferred.prepass_add(
          blender_mat, draw_state, gpumat, false, ob->refraction_layer_index, hide_from_raycast);
    case MAT_PIPE_PREPASS_FORWARD:
      return forward.prepass_opaque_add(ob, draw_state, gpumat, false);
    case MAT_PIPE_PREPASS_OVERLAP:
      return forward.outline_occlusion_add(blender_mat, gpumat);

    case MAT_PIPE_PREPASS_DEFERRED_VELOCITY:
      return deferred.prepass_add(
          blender_mat, draw_state, gpumat, true, ob->refraction_layer_index, hide_from_raycast);
    case MAT_PIPE_PREPASS_FORWARD_VELOCITY:
      return forward.prepass_opaque_add(ob, draw_state, gpumat, true);

    case MAT_PIPE_DEFERRED:
      return deferred.material_add(
          blender_mat, draw_state, gpumat, ob->refraction_layer_index);
    case MAT_PIPE_DEFERRED_NPR:
      return deferred.npr_add(blender_mat, gpumat, ob->refraction_layer_index);
    case MAT_PIPE_FORWARD:
      if (!draw_state.color_write) {
        return nullptr;
      }
      if (!draw_state.depth_write) {
        return forward.material_no_depth_add(ob, blender_mat, draw_state, gpumat);
      }
      return forward.material_opaque_add(ob, draw_state, gpumat);
    case MAT_PIPE_SHADOW:
      return shadow.surface_material_add(
          blender_mat, gpumat, draw_state.is_outline_shell);
    case MAT_PIPE_CAPTURE:
      return capture.surface_material_add(ob, blender_mat, gpumat);
    case MAT_PIPE_FILTER:
      BLI_assert_msg(0, "Filter shaders are evaluated by the filter material module.");
      return nullptr;
    case MAT_PIPE_WORLD_SURFACE_SKY:
      BLI_assert_msg(0, "World sky shaders are registered by the World module.");
      return nullptr;
    case MAT_PIPE_BAKE_COLOR:
      BLI_assert_msg(0, "Bake shaders are evaluated by the Eevee bake callback.");
      return nullptr;
    case MAT_PIPE_DECAL:
    case MAT_PIPE_MESH_DECAL:
    case MAT_PIPE_ORTHO_DECAL:
      BLI_assert_msg(0, "Projectors are submitted by the decal module.");
      return nullptr;
    case MAT_PIPE_HARDWARE_SHELL_GEOMETRY:
    case MAT_PIPE_PT_SURFACE:
      BLI_assert_msg(0, "Hardware hit shaders are submitted by PT surface evaluation.");
      return nullptr;

    case MAT_PIPE_VOLUME_OCCUPANCY:
    case MAT_PIPE_VOLUME_MATERIAL:
      BLI_assert_msg(0, "Volume shaders must register to the volume pipeline directly.");
      return nullptr;

    case MAT_PIPE_PREPASS_PLANAR:
      /* Should be handled by the `probe_capture == MAT_PROBE_PLANAR` case. */
      BLI_assert_unreachable();
      return nullptr;
  }
  return nullptr;
}

int DeferredPipeline::header_layer_count() const
{
  int count = opaque_layer_.header_layer_count();
  for (const auto &[index, layer] : refraction_layers_) {
    count = max_ii(count, layer->header_layer_count());
  }
  /* Render Texture captures and the main view share the same camera material shaders. */
  return inst_.pipelines.needs_pt_colors ? max_ii(count, GBUF_NPR_COLOR_LAYER + 3) : count;
}

DeferredLayer &DeferredPipeline::layer_for(blender::Material *material, const short index)
{
  /* All refractors in an NPR reader's layer share a depth test. Drawing a sibling
   * shell earlier would bake it into the background and hide the underlying AOVs.
   * Layers without a reader keep physical glass in the main PT GBuffer. */
  if ((material->blend_flag & MA_BL_SS_REFRACTION) && inst_.raytracing.use_raytracing() &&
      (!inst_.path_tracing.enabled() || inst_.pipelines.forward.is_refraction_layer(material, index)))
  {
    return get_refraction_layer(index);
  }
  return opaque_layer_;
}

PassMain::Sub *DeferredPipeline::prepass_add(blender::Material *blender_mat,
                                             const SurfaceDrawState &draw_state,
                                             GPUMaterial *gpumat,
                                             bool has_motion,
                                             short refraction_layer,
                                             bool hide_from_raycast,
                                             bool force_write_id)
{
  return layer_for(blender_mat, refraction_layer)
      .prepass_add(draw_state, gpumat, has_motion, hide_from_raycast, force_write_id);
}

PassMain::Sub *DeferredPipeline::material_add(blender::Material *blender_mat,
                                              const SurfaceDrawState &draw_state,
                                              GPUMaterial *gpumat,
                                              short refraction_layer)
{
  return layer_for(blender_mat, refraction_layer).material_add(blender_mat, draw_state, gpumat);
}

PassMain::Sub *DeferredPipeline::stencil_add(blender::Material *blender_mat,
                                             GPUMaterial *gpumat,
                                             short refraction_layer,
                                             bool has_motion,
                                             bool force_write_id)
{
  return layer_for(blender_mat, refraction_layer)
      .stencil_add(blender_mat, gpumat, has_motion, force_write_id);
}

PassMain::Sub *DeferredPipeline::npr_add(blender::Material *blender_mat,
                                         GPUMaterial *gpumat,
                                         short refraction_layer)
{
  DeferredLayer &layer = layer_for(blender_mat, refraction_layer);
  layer.has_screen_displace_ |= bool(GPU_material_npr_features_get(gpumat) &
                                     GPU_MAT_NPR_SCREEN_DISPLACE);
  return layer.npr_add(blender_mat, gpumat);
}

bool DeferredPipeline::uses_hardware_shadow_prepass() const
{
  if (!inst_.raytracing.use_hardware_shadows()) {
    return false;
  }
  if (opaque_layer_.has_hardware_shadow_surface_ ||
      inst_.pipelines.planar.has_hardware_shadow_surface_ ||
      inst_.pipelines.probe.has_hardware_shadow_surface())
  {
    return true;
  }
  for (const auto &entry : refraction_layers_) {
    if (entry.second->has_hardware_shadow_surface_) {
      return true;
    }
  }
  return false;
}

void DeferredLayer::render_dlss_guides(View &view, Framebuffer &framebuffer)
{
  if (is_empty()) {
    return;
  }
  framebuffer.bind();
  GPU_framebuffer_clear_stencil(framebuffer, 0xFFu);
  prepass_.render(view, inst_.render_buffers.depth_tx, false);
  if (has_stencil_) {
    inst_.raytracing.submit_material_pass(stencil_ps_, view, false);
  }
  if (!world_surface_prepass_ps_.is_empty()) {
    inst_.manager->submit(world_surface_prepass_ps_, view);
  }
}

void DeferredLayer::render_prepass_only(View &render_view, Framebuffer &prepass_fb)
{
  if (is_empty()) {
    return;
  }

  GPU_framebuffer_bind(prepass_fb);
  GPU_framebuffer_clear_stencil(prepass_fb, 0xFFu);
  prepass_.render(render_view, inst_.render_buffers.depth_tx, true);
  if (has_stencil_) {
    inst_.raytracing.submit_material_pass(stencil_ps_, render_view, false);
  }
}

void DeferredLayer::submit_gbuffer(View &view)
{
  inst_.raytracing.submit_material_pass(
      gbuffer_ps_, view, true, uint64_t(layer_key_ + 1024) * 2u + 1u);
  if (composite_decals_) {
    inst_.decals.render(view, inst_.render_buffers.extent_get());
    inst_.manager->submit(classify_ps_, view);
  }
}

void DeferredLayer::render_gbuffer_only(View &render_view,
                                        Framebuffer &prepass_fb,
                                        Framebuffer &gbuffer_fb)
{
  shader_info_hardware_shadow_layers_ = 0;
  render_prepass_only(render_view, prepass_fb);
  if (closure_count_ == 0) {
    return;
  }

  /* Keep a valid radiance binding. Materials that consume its lighting data use the full
   * capture path instead. */
  radiance_behind_tx_ = dummy_black;
  /* The shared GBuffer pass binds probe textures even for unlit materials. Initialize these
   * resources before submission, just as the full deferred path does. */
  inst_.volume_probes.set_view(render_view);
  inst_.sphere_probes.set_view(render_view);
  inst_.hiz_buffer.swap_layer();
  inst_.hiz_buffer.update();
  inst_.gbuffer.bind(gbuffer_fb, false, !has_stencil_);
  submit_gbuffer(render_view);
}

void DeferredPipeline::render_dlss_guides(View &view, Framebuffer &framebuffer)
{
  opaque_layer_.render_dlss_guides(view, framebuffer);
  for (auto &entry : refraction_layers_) {
    entry.second->render_dlss_guides(view, framebuffer);
  }
}

void DeferredPipeline::render(View &main_view,
                              View &render_view,
                              Framebuffer &prepass_fb,
                              Framebuffer &combined_fb,
                              Framebuffer &gbuffer_fb,
                              int2 extent,
                              RayTraceBuffer &rt_buffer_opaque_layer,
                              RayTraceBuffer &rt_buffer_refract_layer,
                              bool &volume_compute_done,
                              const float2 camera_jitter)
{
  inst_.render_buffers.raycast_use_prepass();
  inst_.pipelines.forward.begin_view();
  inst_.outline_shell.render(render_view, extent);
  gpu::Texture *feedback_tx = nullptr;
  const bool pt = inst_.path_tracing.enabled();
  const bool capture = inst_.pipelines.data.draw_context & DRAW_CONTEXT_RENDER_TEXTURE_CAPTURE;
  if (pt && opaque_layer_.closure_count_ == 0) {
    /* No GBuffer draw to clear pooled headers before tracing the world. */
    inst_.gbuffer.header_tx.clear(uint4(0));
  }

  GPU_debug_group_begin("Deferred.Opaque");
  {
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredOpaque);
    feedback_tx = opaque_layer_.render(main_view,
                                       render_view,
                                       prepass_fb,
                                       combined_fb,
                                       gbuffer_fb,
                                       extent,
                                       rt_buffer_opaque_layer,
                                       feedback_tx,
                                       volume_compute_done,
                        true);
    if (pt) {
      /* Freeze the traced camera result, including NPR rewrites, before drawing backgrounds
       * and refractors. A Render Texture must never advance the main camera's history. */
      if (!capture) {
        ScopedTelemetrySample pt_sample(
            inst_.telemetry, TelemetryStageId::MainDeferredPathTracing, "Opaque");
        inst_.path_tracing.render(render_view, main_view, combined_fb, camera_jitter, opaque_layer_);
      }
      opaque_layer_.render_npr(render_view, combined_fb, extent);
      if (inst_.decals.has_final_color_draws()) {
        inst_.decals.render_final_color(render_view, extent);
      }
      inst_.pipelines.forward.end_deferred_layer(render_view, combined_fb);
    }
  }
  GPU_debug_group_end();

  /* Capture opaque depth BEFORE refraction layers overwrite depth_tx, once per frame. */
  if (!pt && !capture && inst_.sequence.screen_sequence_active() &&
      !inst_.camera.is_panoramic() && !inst_.motion_blur.is_requested() &&
      inst_.sequence.should_capture_final_history() && inst_.render_buffers.depth_tx.is_valid())
  {
    gpu::Texture *src_depth = inst_.render_buffers.depth_tx.gpu_texture();
    rt_buffer_opaque_layer.prev_depth_tx.ensure_2d(
        GPU_texture_format(src_depth),
        int2(GPU_texture_width(src_depth), GPU_texture_height(src_depth)),
        GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT);
    if (rt_buffer_opaque_layer.prev_depth_tx.is_valid()) {
      GPU_texture_copy(rt_buffer_opaque_layer.prev_depth_tx, src_depth);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
      inst_.sequence.mark_depth_captured();
    }
  }

  if (!pt && feedback_tx == nullptr && !refraction_layers_.empty()) {
    /* An empty opaque layer has no feedback output, but NPR Refraction still needs the actual
     * background that precedes the first refraction layer. Seed the existing opaque feedback only
     * after rendering the opaque layer so its ray-tracing inputs keep their original semantics. */
    feedback_tx = rt_buffer_opaque_layer.feedback_ensure(false, extent);
    GPU_texture_copy(feedback_tx, inst_.render_buffers.combined_tx);
  }

  if (inst_.pipelines.forward.layered_active()) {
    inst_.pipelines.forward.resolve_background_volume(main_view, extent, volume_compute_done);
  }
  GPU_debug_group_begin("Deferred.Refract");
  for (auto &[index, layer] : refraction_layers_) {
    if (inst_.pipelines.forward.layered_active()) {
      Framebuffer transparent = {"NPR Layer Transparent"};
      inst_.pipelines.forward.render_before(index,
                                            render_view,
                                            inst_.render_buffers.depth_tx,
                                            prepass_fb,
                                            transparent,
                                            combined_fb,
                                            extent);
    }
    if (pt || inst_.pipelines.forward.layered_active()) {
      /* Legacy mode excludes Forward draws, but still needs the previous Deferred color and
       * its matching depth, including for the first layer over an empty world. */
      inst_.pipelines.forward.snapshot_background();
    }
    if (pt) {
      feedback_tx = inst_.pipelines.forward.background_color();
    }
    ScopedTelemetrySample telemetry_sample(inst_.telemetry, TelemetryStageId::MainDeferredRefract);
    feedback_tx = layer->render(main_view,
                                render_view,
                                prepass_fb,
                                combined_fb,
                                gbuffer_fb,
                                extent,
                                rt_buffer_refract_layer,
                                feedback_tx,
                                volume_compute_done);
    if (pt) {
      if (!capture && layer->closure_count_ > 0) {
        ScopedTelemetrySample pt_sample(
            inst_.telemetry, TelemetryStageId::MainDeferredPathTracing, "Refract");
        inst_.path_tracing.render_refraction_layer(
            render_view, combined_fb, layer->use_raytracing_ || layer->has_principled_npr_v2(), *layer);
      }
      layer->render_npr(render_view, combined_fb, extent);
      inst_.pipelines.forward.end_deferred_layer(render_view, combined_fb);
    }
  }
  GPU_debug_group_end();
}

void DeferredPipeline::render_prepass_only(View &render_view, Framebuffer &prepass_fb)
{
  const int2 extent(GPU_texture_width(inst_.render_buffers.depth_tx),
                    GPU_texture_height(inst_.render_buffers.depth_tx));
  inst_.outline_shell.render(render_view, extent);
  opaque_layer_.render_prepass_only(render_view, prepass_fb);
  for (auto &entry : refraction_layers_) {
    entry.second->render_prepass_only(render_view, prepass_fb);
  }
}

void DeferredPipeline::render_gbuffer_only(View &render_view,
                                           Framebuffer &prepass_fb,
                                           Framebuffer &gbuffer_fb)
{
  const int2 extent(GPU_texture_width(inst_.render_buffers.depth_tx),
                    GPU_texture_height(inst_.render_buffers.depth_tx));
  inst_.outline_shell.render(render_view, extent);
  opaque_layer_.render_gbuffer_only(render_view, prepass_fb, gbuffer_fb);
  for (auto &entry : refraction_layers_) {
    entry.second->render_gbuffer_only(render_view, prepass_fb, gbuffer_fb);
  }
}

DeferredLayer &DeferredPipeline::get_refraction_layer(short index)
{
  auto layer_it = refraction_layers_.find(index);
  if (layer_it == refraction_layers_.end()) {
    auto layer = std::make_unique<DeferredLayer>(inst_);
    layer->set_layer_key(int(index) + 1);
    layer->begin_sync(true);
    layer_it = refraction_layers_.emplace(index, std::move(layer)).first;
  }
  return *layer_it->second;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Layer
 *
 * \{ */

void VolumeLayer::sync()
{
  object_bounds_.clear();
  combined_screen_bounds_ = std::nullopt;
  use_hit_list = false;
  is_empty = true;
  finalized = false;
  has_scatter = false;
  needs_refinement = false;
  has_absorption = false;

  draw::PassMain &layer_pass = volume_layer_ps_;
  layer_pass.init();
  layer_pass.clear_stencil(0x0u);
  {
    PassMain::Sub &pass = layer_pass.sub("occupancy_ps");
    /* Always double sided to let all fragments be invoked. */
    pass.state_set(DRW_STATE_WRITE_DEPTH);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.volume.occupancy);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.render_textures);
    occupancy_ps_ = &pass;
  }
  {
    PassMain::Sub &pass = layer_pass.sub("material_ps");
    /* Double sided with stencil equal to ensure only one fragment is invoked per pixel. */
    pass.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_NEQUAL);
    pass.state_stencil(0x1u, 0x1u, 0x1u);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.volume.properties);
    inst_.volume.properties.bind_lighting(pass);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.render_textures);
    material_ps_ = &pass;
  }
}

PassMain::Sub *VolumeLayer::occupancy_add(const Object *ob,
                                          const blender::Material *blender_mat,
                                          GPUMaterial *gpumat)
{
  BLI_assert_msg((ob->type == OB_VOLUME) || GPU_material_has_volume_output(gpumat),
                 "Only volume material should be added here");
  bool use_fast_occupancy = (ob->type == OB_VOLUME) ||
                            (blender_mat->volume_intersection_method == MA_VOLUME_ISECT_FAST);
  use_hit_list |= !use_fast_occupancy;
  is_empty = false;

  PassMain::Sub *pass = &occupancy_ps_->sub(GPU_material_get_name(gpumat));
  pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  pass->push_constant("use_fast_method", use_fast_occupancy);
  return pass;
}

PassMain::Sub *VolumeLayer::material_add(const Object *ob,
                                         const blender::Material * /*blender_mat*/,
                                         GPUMaterial *gpumat)
{
  BLI_assert_msg((ob->type == OB_VOLUME) || GPU_material_has_volume_output(gpumat),
                 "Only volume material should be added here");
  UNUSED_VARS_NDEBUG(ob);

  PassMain::Sub *pass = &material_ps_->sub(GPU_material_get_name(gpumat));
  pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_SCATTER)) {
    has_scatter = true;
    needs_refinement |= GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_NEEDS_REFINEMENT);
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_ABSORPTION)) {
    has_absorption = true;
  }
  return pass;
}

bool VolumeLayer::bounds_overlaps(const VolumeObjectBounds &object_bounds) const
{
  /* First check the biggest area. */
  if (bounds::intersect(object_bounds.screen_bounds, combined_screen_bounds_)) {
    return true;
  }
  /* Check against individual bounds to try to squeeze the new object between them. */
  for (const std::optional<Bounds<float2>> &other_aabb : object_bounds_) {
    if (bounds::intersect(object_bounds.screen_bounds, other_aabb)) {
      return true;
    }
  }
  return false;
}

void VolumeLayer::add_object_bound(const VolumeObjectBounds &object_bounds)
{
  object_bounds_.append(object_bounds.screen_bounds);
  combined_screen_bounds_ = bounds::merge(combined_screen_bounds_, object_bounds.screen_bounds);
}

void VolumeLayer::render(View &view, Texture &occupancy_tx)
{
  if (is_empty) {
    return;
  }
  if (finalized == false) {
    finalized = true;
    if (use_hit_list) {
      /* Add resolve pass only when needed. Insert after occupancy, before material pass. */
      occupancy_ps_->shader_set(inst_.shaders.static_shader_get(VOLUME_OCCUPANCY_CONVERT));
      occupancy_ps_->barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
      occupancy_ps_->draw_procedural(GPU_PRIM_TRIS, 1, 3);
    }
  }
  /* TODO(fclem): Move this clear inside the render pass. */
  occupancy_tx.clear(uint4(0u));
  inst_.manager->submit(volume_layer_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Pipeline
 * \{ */

void VolumePipeline::sync()
{
  object_integration_range_ = std::nullopt;
  capture_corners_.clear();
  has_scatter_ = false;
  has_absorption_ = false;
  for (auto &layer : layers_) {
    layer->sync();
  }
}

void VolumePipeline::render(View &view, Texture &occupancy_tx)
{
  for (auto &layer : layers_) {
    layer->render(view, occupancy_tx);
  }
}

VolumeObjectBounds::VolumeObjectBounds(const Camera &camera,
                                       const ObjectHandle &ob_handle,
                                       int instance_index)
{
  /* TODO(fclem): For panoramic camera, we will have to do this check for each cube-face. */
  const float4x4 &view_matrix = camera.data_get().viewmat;
  /* Note in practice we only care about the projection type since we only care about 2D overlap,
   * and this is independent of FOV. */
  const float4x4 &projection_matrix = camera.data_get().winmat;

  const Bounds<float3> bounds =
      BKE_object_boundbox_get(ob_handle.object).value_or(Bounds(float3(0.0f)));

  world_corners = bounds::corners(bounds);

  screen_bounds = std::nullopt;
  z_range = std::nullopt;

  for (float3 &ws_corner : world_corners) {
    ws_corner = math::transform_point(ob_handle.object_to_world(instance_index), ws_corner);
    /* Split view and projection for precision. */
    float3 vs_corner = math::transform_point(view_matrix, ws_corner);
    float3 ss_corner = math::project_point(projection_matrix, vs_corner);

    z_range = bounds::min_max(z_range, vs_corner.z);
    if (camera.is_perspective() && vs_corner.z >= 1.0e-8f) {
      /* If the object is crossing the z=0 plane, we can't determine its 2D bounds easily.
       * In this case, consider the object covering the whole screen.
       * Still continue the loop for the Z range. */
      screen_bounds = Bounds<float2>(float2(-1.0f), float2(1.0f));
    }
    else {
      screen_bounds = bounds::min_max(screen_bounds, ss_corner.xy());
    }
  }
}

VolumeLayer *VolumePipeline::register_and_get_layer(const VolumeObjectBounds &object_bounds)
{
  if (math::reduce_max(object_bounds.screen_bounds->size()) < 1e-5) {
    /* WORKAROUND(fclem): Fixes an issue with 0 scaled object (see #132889).
     * Is likely to be an issue somewhere else in the pipeline but it is hard to find. */
    return nullptr;
  }

  object_integration_range_ = bounds::merge(object_integration_range_, object_bounds.z_range);
  if (inst_.render_textures.has_enabled()) {
    capture_corners_.extend(object_bounds.world_corners);
  }

  /* Do linear search in all layers in order. This can be optimized. */
  for (auto &layer : layers_) {
    if (!layer->bounds_overlaps(object_bounds)) {
      layer->add_object_bound(object_bounds);
      return layer.get();
    }
  }
  /* No non-overlapping layer found. Create new one. */
  int64_t index = layers_.append_and_get_index(std::make_unique<VolumeLayer>(inst_));
  (*layers_[index]).add_object_bound(object_bounds);
  return layers_[index].get();
}

std::optional<Bounds<float>> VolumePipeline::object_integration_range(
    const float4x4 *capture_view) const
{
  if (!capture_view) {
    return object_integration_range_;
  }
  std::optional<Bounds<float>> range;
  for (const float3 &corner : capture_corners_) {
    range = bounds::min_max(range, math::transform_point(*capture_view, corner).z);
  }
  return range;
}

bool VolumePipeline::use_hit_list() const
{
  for (const auto &layer : layers_) {
    if (layer->use_hit_list) {
      return true;
    }
  }
  return false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Probe Pipeline
 *
 * Closure data are written to intermediate buffer allowing screen space processing.
 * \{ */

void DeferredProbePipeline::begin_sync()
{
  opaque_layer_.has_hardware_shadow_surface_ = false;
  opaque_layer_.prepass_.init({}, false, true, [&](PassMain &pass, bool first) {
    if (first) {
      pass.clear_stencil(0x00u);
    }
    pass.bind_resources(inst_.render_textures);
  });

  opaque_layer_.gbuffer_pass_sync(inst_);
  opaque_layer_.npr_pass_sync(inst_, [&]() {
    PassMain &npr_ps = opaque_layer_.npr_ps_;
    npr_ps.bind_texture(NPR_RADIANCE_TEX_SLOT, &npr_radiance_input_tx_);
    for (int i : IndexRange(3)) {
      npr_ps.bind_texture(DIRECT_RADIANCE_NPR_TX_SLOT_1 + i, &direct_radiance_txs_[i]);
      npr_ps.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + i, &indirect_radiance_txs_[i]);
    }
    npr_ps.bind_texture(BACK_RADIANCE_TX_SLOT, &dummy_black);
    npr_ps.bind_texture(BACK_HIZ_TX_SLOT, &dummy_black);
  });
}

void DeferredProbePipeline::end_sync()
{
  opaque_layer_.prepass_.end_sync(inst_.pipelines.deferred.uses_hardware_shadow_prepass(),
                                  inst_.pipelines.needs_hardware_receiver_data());
  if (!opaque_layer_.gbuffer_ps_.is_empty()) {
    PassSimple &pass = eval_light_ps_;
    pass.init();
    /* Use depth test to reject background pixels. */
    pass.state_set(deferred_probe_light_state);
    gpu::Shader *shader = inst_.shaders.static_shader_get(DEFERRED_CAPTURE_EVAL);
    pass.specialize_constant(shader, "use_hardware_rt_shadows",
                             inst_.raytracing.hardware_shadow_ready());
    pass.shader_set(shader);
    pass.bind_texture("hardware_shadow_visibility_tx",
                      inst_.raytracing.hardware_shadow_visibility_tx());
    pass.bind_texture("hardware_shadow_overlap_tx", inst_.raytracing.hardware_shadow_overlap_tx());
    bind_npr_shadow_surface(pass, inst_, true);
    pass.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
    pass.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.gbuffer);
    pass.bind_resources(inst_.lights);
    inst_.lights.bind_light_shader_resources(pass);
    pass.bind_resources(inst_.shadows);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_resources(inst_.volume_probes);
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_image("direct_radiance_1_img", &direct_radiance_txs_[0]);
    pass.bind_image("direct_radiance_2_img", &direct_radiance_txs_[1]);
    pass.bind_image("direct_radiance_3_img", &direct_radiance_txs_[2]);
    pass.bind_image("indirect_radiance_1_img", &indirect_radiance_txs_[0]);
    pass.bind_image("indirect_radiance_2_img", &indirect_radiance_txs_[1]);
    pass.bind_image("indirect_radiance_3_img", &indirect_radiance_txs_[2]);
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

PassMain::Sub *DeferredProbePipeline::prepass_add(blender::Material *blender_mat,
                                                  GPUMaterial *gpumat,
                                                  bool hide_from_raycast,
                                                  bool force_write_id)
{
  return opaque_layer_.prepass_.add(
      surface_draw_state_body(*blender_mat), gpumat, false, hide_from_raycast, force_write_id);
}

PassMain::Sub *DeferredProbePipeline::material_add(blender::Material *blender_mat,
                                                   GPUMaterial *gpumat)
{
  eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);
  if (closure_bits == eClosureBits(0)) {
    /* Fix the case where there is no active closure in the shader.
     * In this case we force the evaluation of emission to avoid disabling the entire layer by
     * accident, see #126459. */
    closure_bits |= CLOSURE_EMISSION;
  }
  opaque_layer_.closure_bits_ |= closure_bits;
  opaque_layer_.closure_count_ = max_ii(opaque_layer_.closure_count_, count_bits_i(closure_bits));
  opaque_layer_.has_principled_npr_v2_ |= GPU_material_principled_npr_v2_has(gpumat);
  opaque_layer_.use_depth_offset_lighting_data_ |= material_uses_depth_offset_lighting_data(
      blender_mat, gpumat);

  const bool needs_front_light_shader = material_needs_front_light_shader_resources(gpumat,
                                                                                   closure_bits);
  const bool uses_hybrid_pipeline = material_uses_hybrid_pipeline(gpumat);
  if (needs_front_light_shader) {
    inst_.lights.tag_front_light_shader_needed();
  }

  PassMain::Sub *pass = opaque_layer_.get_gbuffer_subpass(
      surface_draw_state_body(*blender_mat), gpumat, uses_hybrid_pipeline);
  PassMain::Sub *material_pass = &pass->sub(GPU_material_get_name(gpumat));
  opaque_layer_.has_hardware_shadow_surface_ |= opaque_layer_.bind_shader_info_hardware_shadow(
      inst_, *material_pass, GPU_material_get_shader(gpumat));
  bind_npr_shadow_surface(*material_pass, inst_, GPU_material_principled_npr_v2_has(gpumat));
  if (GPU_material_has_node_shadow_cache(gpumat)) {
    inst_.shadows.bind_node_cache(*material_pass, gpumat);
  }
  if (needs_front_light_shader) {
    material_pass->bind_resources(inst_.lights);
    inst_.lights.bind_front_light_shader_resources(*material_pass);
    material_pass->bind_resources(inst_.shadows);
  }
  if (material_needs_lightprobe_resources(gpumat)) {
    material_pass->bind_resources(inst_.sphere_probes);
    material_pass->bind_resources(inst_.volume_probes);
    material_pass->bind_resources(inst_.planar_probes.dummy_resources);
  }
  return material_pass;
}

PassMain::Sub *DeferredProbePipeline::npr_add(blender::Material *blender_mat, GPUMaterial *gpumat)
{
  PassMain::Sub *pass = material_surface_cull_pass_get(opaque_layer_.npr_double_sided_ps_,
                                                       opaque_layer_.npr_single_sided_ps_,
                                                       opaque_layer_.npr_front_cull_ps_,
                                                       blender_mat);
  opaque_layer_.use_depth_offset_lighting_data_ |= material_uses_depth_offset_lighting_data(
      blender_mat, gpumat);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
      GPU_material_has_glsl_light_shader_eval(gpumat) ||
      GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS))
  {
    inst_.lights.tag_front_light_shader_needed();
  }

  PassMain::Sub *material_ps = &pass->sub(GPU_material_get_name(gpumat));
  inst_.lights.bind_npr_front_light_shader_resources(*material_ps);
  GPUPass *gpupass = GPU_material_get_pass(gpumat);
  material_ps->shader_set(GPU_pass_shader_get(gpupass));
  material_ps->push_constant("use_pt_npr_channels", false);
  opaque_layer_.has_hardware_shadow_surface_ |= opaque_layer_.bind_shader_info_hardware_shadow(
      inst_, *material_ps, GPU_pass_shader_get(gpupass));
  material_ps->push_constant("use_split_radiance", true);
  material_ps->push_constant("use_radiance_input_for_combined", false);

  return material_ps;
}

void DeferredProbePipeline::render(View &view,
                                   Framebuffer &prepass_fb,
                                   Framebuffer &combined_fb,
                                   Framebuffer &gbuffer_fb,
                                   int2 extent,
                                   gpu::Texture *combined_tx)
{
  GPU_debug_group_begin("Probe.Render");

  opaque_layer_.radiance_behind_tx_ = dummy_black;
  inst_.lights.set_view(view, extent);

  const bool has_npr_pass = !opaque_layer_.npr_ps_.is_empty();
  const eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  for (int i = 0; i < ARRAY_SIZE(direct_radiance_txs_); i++) {
    const int2 target_extent = (opaque_layer_.closure_count_ > i) ? extent : int2(1);
    direct_radiance_txs_[i].acquire_2d(
        target_extent, gpu::TextureFormat::DEFERRED_RADIANCE_FORMAT, usage_rw);
    indirect_radiance_txs_[i].acquire_2d(
        target_extent, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw);
    if (has_npr_pass) {
      direct_radiance_txs_[i].clear(uint4(0));
      indirect_radiance_txs_[i].clear(float4(0.0f));
    }
  }

  prepass_fb.bind();
  prepass_fb.clear_depth(inst_.film.depth.clear_value);
  prepass_fb.clear_color(float4(0.0f));
  if (inst_.pipelines.needs_hardware_receiver_data()) {
    /* prepass_fb.clear_color() zeroes the integer receiver ID attachment instead of the
     * invalid sentinel used by hardware shadow classification. */
    inst_.render_buffers.hwrt_receiver_id_tx.clear(uint4(0xFFFFFFFFu, 0u, 0u, 0u));
  }
  opaque_layer_.prepass_.render(view, inst_.render_buffers.depth_tx, true);

  inst_.hiz_buffer.set_source(&inst_.render_buffers.depth_tx);
  inst_.hiz_buffer.update();

  inst_.shadows.set_view(view, extent, TelemetryShadowContext::CaptureProbe);
  inst_.shadows.render(view, extent);
  inst_.volume_probes.set_view(view);
  inst_.sphere_probes.set_view(view);
  inst_.lights.eval_uniform_light_shaders(view);
  inst_.lights.eval_front_light_shaders(view, extent);

  /* Update for lighting pass. */
  inst_.hiz_buffer.update();

  opaque_layer_.shader_info_hardware_shadow_layers_ = 0;
  const bool early_shadows = opaque_layer_.has_hardware_shadow_surface_ &&
                             inst_.raytracing.use_hardware_shadows();
  if (early_shadows) {
    inst_.raytracing.render_hardware_shadows(view, inst_.render_buffers.depth_tx, extent, true);
    if (*inst_.raytracing.hardware_shadow_ready()) {
      opaque_layer_.shader_info_hardware_shadow_layers_ =
          inst_.lights.hardware_shadow_layer_count();
    }
  }

  inst_.gbuffer.bind(gbuffer_fb);
  inst_.raytracing.submit_material_pass(opaque_layer_.gbuffer_ps_, view);
  inst_.lights.eval_light_shaders(view, extent);

  if (!early_shadows && inst_.raytracing.use_hardware_shadows()) {
    inst_.raytracing.render_hardware_shadows(view, inst_.render_buffers.depth_tx, extent);
  }

  combined_fb.bind();
  inst_.manager->submit(eval_light_ps_, view);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  if (has_npr_pass) {
    opaque_layer_.shader_info_hardware_shadow_layers_ = *inst_.raytracing.hardware_shadow_ready() ?
                                                            inst_.lights.hardware_shadow_layer_count() :
                                                            0;
    TextureFromPool npr_radiance_input = {"NPR Radiance Input"};
    {
      npr_radiance_input.acquire_2d(
          extent,
          GPU_texture_format(combined_tx),
          GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ);
      npr_radiance_input_tx_ = npr_radiance_input;
      Framebuffer npr_radiance_fb;
      npr_radiance_fb.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(npr_radiance_input_tx_));
      GPU_framebuffer_blit(combined_fb, 0, npr_radiance_fb, 0, GPU_COLOR_BIT);
    }

    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    inst_.raytracing.submit_material_pass(opaque_layer_.npr_ps_, view);
    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);

    npr_radiance_input_tx_ = nullptr;
    npr_radiance_input.release();
  }
  for (int i = 0; i < ARRAY_SIZE(direct_radiance_txs_); i++) {
    direct_radiance_txs_[i].release();
    indirect_radiance_txs_[i].release();
  }

  GPU_debug_group_end();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Planar Probe Pipeline
 *
 * \{ */

void PlanarProbePipeline::begin_sync()
{
  has_hardware_shadow_surface_ = false;
  prepass_.init(DRW_STATE_NO_DRAW, false, true, [&](PassMain &pass, bool first) {
    if (first) {
      pass.clear_stencil(0x00u);
    }
    pass.bind_ubo(CLIP_PLANE_BUF, inst_.planar_probes.world_clip_buf_);
    pass.bind_resources(inst_.render_textures);
  });

  this->gbuffer_pass_sync(inst_);
  this->npr_pass_sync(inst_, [&]() {
    npr_ps_.bind_texture(NPR_RADIANCE_TEX_SLOT, &npr_radiance_input_tx_);
    for (int i : IndexRange(3)) {
      npr_ps_.bind_texture(DIRECT_RADIANCE_NPR_TX_SLOT_1 + i, &direct_radiance_txs_[i]);
      npr_ps_.bind_texture(INDIRECT_RADIANCE_NPR_TX_SLOT_1 + i, &indirect_radiance_txs_[i]);
    }
    npr_ps_.bind_texture(BACK_RADIANCE_TX_SLOT, &dummy_black_);
    npr_ps_.bind_texture(BACK_HIZ_TX_SLOT, &dummy_black_);
  });

  closure_bits_ = CLOSURE_NONE;
  closure_count_ = 0;
  use_depth_offset_lighting_data_ = false;
  has_principled_npr_v2_ = false;
}

void PlanarProbePipeline::end_sync()
{
  prepass_.end_sync(inst_.pipelines.deferred.uses_hardware_shadow_prepass(),
                    inst_.pipelines.needs_hardware_receiver_data());
  if (!gbuffer_ps_.is_empty()) {
    PassSimple &pass = eval_light_ps_;
    pass.init();
    pass.state_set(deferred_probe_light_state);
    gpu::Shader *shader = inst_.shaders.static_shader_get(DEFERRED_PLANAR_EVAL);
    pass.specialize_constant(shader, "use_hardware_rt_shadows",
                             inst_.raytracing.hardware_shadow_ready());
    pass.shader_set(shader);
    pass.bind_texture("hardware_shadow_visibility_tx",
                      inst_.raytracing.hardware_shadow_visibility_tx());
    pass.bind_texture("hardware_shadow_overlap_tx", inst_.raytracing.hardware_shadow_overlap_tx());
    bind_npr_shadow_surface(pass, inst_, true);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.gbuffer);
    pass.bind_resources(inst_.lights);
    inst_.lights.bind_light_shader_resources(pass);
    pass.bind_resources(inst_.shadows);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.render_textures);
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_resources(inst_.volume_probes);
    pass.bind_image("direct_radiance_1_img", &direct_radiance_txs_[0]);
    pass.bind_image("direct_radiance_2_img", &direct_radiance_txs_[1]);
    pass.bind_image("direct_radiance_3_img", &direct_radiance_txs_[2]);
    pass.bind_image("indirect_radiance_1_img", &indirect_radiance_txs_[0]);
    pass.bind_image("indirect_radiance_2_img", &indirect_radiance_txs_[1]);
    pass.bind_image("indirect_radiance_3_img", &indirect_radiance_txs_[2]);
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

PassMain::Sub *PlanarProbePipeline::prepass_add(blender::Material *blender_mat,
                                                GPUMaterial *gpumat,
                                                bool hide_from_raycast,
                                                bool force_write_id)
{
  return prepass_.add(
      surface_draw_state_body(*blender_mat), gpumat, false, hide_from_raycast, force_write_id);
}

PassMain::Sub *PlanarProbePipeline::material_add(blender::Material *blender_mat,
                                                 GPUMaterial *gpumat)
{
  eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);
  if (closure_bits == eClosureBits(0)) {
    /* Fix the case where there is no active closure in the shader.
     * In this case we force the evaluation of emission to avoid disabling the entire layer by
     * accident, see #126459. */
    closure_bits |= CLOSURE_EMISSION;
  }
  closure_bits_ |= closure_bits;
  closure_count_ = max_ii(closure_count_, count_bits_i(closure_bits));
  has_principled_npr_v2_ |= GPU_material_principled_npr_v2_has(gpumat);
  use_depth_offset_lighting_data_ |= material_uses_depth_offset_lighting_data(blender_mat, gpumat);

  const bool needs_front_light_shader = material_needs_front_light_shader_resources(gpumat,
                                                                                   closure_bits);
  const bool uses_hybrid_pipeline = material_uses_hybrid_pipeline(gpumat);
  if (needs_front_light_shader) {
    inst_.lights.tag_front_light_shader_needed();
  }

  PassMain::Sub *pass = get_gbuffer_subpass(
      surface_draw_state_body(*blender_mat), gpumat, uses_hybrid_pipeline);
  PassMain::Sub *material_pass = &pass->sub(GPU_material_get_name(gpumat));
  has_hardware_shadow_surface_ |= bind_shader_info_hardware_shadow(
      inst_, *material_pass, GPU_material_get_shader(gpumat));
  bind_npr_shadow_surface(*material_pass, inst_, GPU_material_principled_npr_v2_has(gpumat));
  if (GPU_material_has_node_shadow_cache(gpumat)) {
    inst_.shadows.bind_node_cache(*material_pass, gpumat);
  }
  if (needs_front_light_shader) {
    material_pass->bind_resources(inst_.lights);
    inst_.lights.bind_front_light_shader_resources(*material_pass);
    material_pass->bind_resources(inst_.shadows);
  }
  if (material_needs_lightprobe_resources(gpumat)) {
    material_pass->bind_resources(inst_.sphere_probes);
    material_pass->bind_resources(inst_.volume_probes);
    material_pass->bind_resources(inst_.planar_probes.dummy_resources);
  }
  return material_pass;
}

PassMain::Sub *PlanarProbePipeline::npr_add(blender::Material *blender_mat, GPUMaterial *gpumat)
{
  PassMain::Sub *pass = material_surface_cull_pass_get(
      npr_double_sided_ps_, npr_single_sided_ps_, npr_front_cull_ps_, blender_mat);
  use_depth_offset_lighting_data_ |= material_uses_depth_offset_lighting_data(blender_mat, gpumat);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_SHADER_INFO) ||
      GPU_material_has_glsl_light_shader_eval(gpumat) ||
      GPU_material_flag_get(gpumat, GPU_MATFLAG_GLSL_LIGHT_ACCESS))
  {
    inst_.lights.tag_front_light_shader_needed();
  }

  PassMain::Sub *material_ps = &pass->sub(GPU_material_get_name(gpumat));
  inst_.lights.bind_npr_front_light_shader_resources(*material_ps);
  GPUPass *gpupass = GPU_material_get_pass(gpumat);
  material_ps->shader_set(GPU_pass_shader_get(gpupass));
  material_ps->push_constant("use_pt_npr_channels", false);
  has_hardware_shadow_surface_ |= bind_shader_info_hardware_shadow(
      inst_, *material_ps, GPU_pass_shader_get(gpupass));
  material_ps->push_constant("use_split_radiance", true);
  material_ps->push_constant("use_radiance_input_for_combined", false);

  return material_ps;
}

void PlanarProbePipeline::render(View &view,
                                 gpu::Texture *depth_layer_tx,
                                 Framebuffer &prepass_fb,
                                 Framebuffer &gbuffer_fb,
                                 Framebuffer &combined_fb,
                                 int2 extent,
                                 gpu::Texture *combined_tx)
{
  GPU_debug_group_begin("Planar.Capture");

  radiance_behind_tx_ = dummy_black_;

  const eGPUTextureUsage usage_rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  for (int i = 0; i < ARRAY_SIZE(direct_radiance_txs_); i++) {
    const int2 target_extent = (closure_count_ > i) ? extent : int2(1);
    direct_radiance_txs_[i].acquire_2d(
        target_extent, gpu::TextureFormat::DEFERRED_RADIANCE_FORMAT, usage_rw);
    indirect_radiance_txs_[i].acquire_2d(
        target_extent, gpu::TextureFormat::RAYTRACE_RADIANCE_FORMAT, usage_rw);
  }

  inst_.pipelines.data.ray_type = RAY_TYPE_GLOSSY;
  inst_.uniform_data.pipeline.push_update();
  inst_.lights.set_view(view, extent);

  inst_.shadows.set_view(view, extent, TelemetryShadowContext::PlanarProbe);
  GPU_framebuffer_bind(prepass_fb);
  GPU_framebuffer_clear_depth(prepass_fb, inst_.film.depth.clear_value);
  prepass_.render(view, depth_layer_tx, true);

  /* TODO(fclem): This is the only place where we use the layer source to HiZ.
   * This is because the texture layer view is still a layer texture. */
  inst_.hiz_buffer.set_source(&depth_layer_tx, 0);
  inst_.hiz_buffer.update();

  inst_.shadows.set_view(view, extent, TelemetryShadowContext::PlanarProbe);
  inst_.shadows.render(view, extent);
  inst_.volume_probes.set_view(view);
  inst_.sphere_probes.set_view(view);
  inst_.lights.eval_uniform_light_shaders(view);
  inst_.lights.eval_front_light_shaders(view, extent);

  /* Clear before the GBuffer pass so direct surface radiance written there survives capture.
   * The GBuffer color attachment is shared with the planar radiance target. */
  GPU_framebuffer_bind(combined_fb);
  GPU_framebuffer_clear_color(combined_fb, double4(0.0));

  shader_info_hardware_shadow_layers_ = 0;
  const bool early_shadows = has_hardware_shadow_surface_ && inst_.raytracing.use_hardware_shadows();
  if (early_shadows) {
    inst_.raytracing.render_hardware_shadows(view, depth_layer_tx, extent, true);
    if (*inst_.raytracing.hardware_shadow_ready()) {
      shader_info_hardware_shadow_layers_ = inst_.lights.hardware_shadow_layer_count();
    }
  }
  inst_.gbuffer.bind(gbuffer_fb, true);
  inst_.raytracing.submit_material_pass(gbuffer_ps_, view);
  inst_.lights.eval_light_shaders(view, extent);

  if (!early_shadows && inst_.raytracing.use_hardware_shadows()) {
    inst_.raytracing.render_hardware_shadows(view, depth_layer_tx, extent);
  }
  GPU_framebuffer_bind(combined_fb);
  inst_.manager->submit(eval_light_ps_, view);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  inst_.pipelines.data.ray_type = RAY_TYPE_CAMERA;
  inst_.uniform_data.pipeline.push_update();

  inst_.pipelines.background.render(view, combined_fb);

  if (!npr_ps_.is_empty()) {
    shader_info_hardware_shadow_layers_ = *inst_.raytracing.hardware_shadow_ready() ?
                                              inst_.lights.hardware_shadow_layer_count() :
                                              0;
    TextureFromPool npr_radiance_input = {"NPR Radiance Input"};
    {
      npr_radiance_input.acquire_2d(
          extent,
          GPU_texture_format(combined_tx),
          GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ);
      npr_radiance_input_tx_ = npr_radiance_input;
      Framebuffer npr_radiance_fb;
      npr_radiance_fb.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(npr_radiance_input_tx_));
      GPU_framebuffer_blit(combined_fb, 0, npr_radiance_fb, 0, GPU_COLOR_BIT);
    }

    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    inst_.raytracing.submit_material_pass(npr_ps_, view);
    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);

    npr_radiance_input_tx_ = nullptr;
    npr_radiance_input.release();
  }
  for (int i = 0; i < ARRAY_SIZE(direct_radiance_txs_); i++) {
    direct_radiance_txs_[i].release();
    indirect_radiance_txs_[i].release();
  }

  GPU_debug_group_end();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Capture Pipeline
 *
 * \{ */

void CapturePipeline::sync()
{
  surface_ps_.init();
  /* Surfel output is done using a SSBO, so no need for a fragment shader output color or depth. */
  /* WORKAROUND: Avoid rasterizer discard, but the shaders actually use no fragment output. */
  surface_ps_.state_set(DRW_STATE_WRITE_STENCIL);
  surface_ps_.framebuffer_set(&inst_.volume_probes.bake.empty_raster_fb_);

  surface_ps_.bind_ssbo(SURFEL_BUF_SLOT, &inst_.volume_probes.bake.surfels_buf_);
  surface_ps_.bind_ssbo(CAPTURE_BUF_SLOT, &inst_.volume_probes.bake.capture_info_buf_);

  surface_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  /* TODO(fclem): Remove. Bind to get the camera data,
   * but there should be no view dependent behavior during capture. */
  surface_ps_.bind_resources(inst_.uniform_data);
  surface_ps_.bind_resources(inst_.sampling);
  surface_ps_.bind_resources(inst_.render_textures);
}

PassMain::Sub *CapturePipeline::surface_material_add(Object *ob,
                                                     blender::Material *blender_mat,
                                                     GPUMaterial *gpumat)
{
  if (pointcloud_is_gsplat(ob)) {
    /* GSplat objects are not currently supported by volume probe captures, so we do not sync. */
    return nullptr;
  }

  PassMain::Sub &sub_pass = surface_ps_.sub(GPU_material_get_name(gpumat));
  GPUPass *gpupass = GPU_material_get_pass(gpumat);
  sub_pass.shader_set(GPU_pass_shader_get(gpupass));
  sub_pass.push_constant("is_double_sided",
                         bool(blender_mat->blend_flag & MA_BL_LIGHTPROBE_VOLUME_DOUBLE_SIDED));
  return &sub_pass;
}

void CapturePipeline::render(View &view)
{
  inst_.manager->submit(surface_ps_, view);
}

/** \} */

}  // namespace blender::eevee
