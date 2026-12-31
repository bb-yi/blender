/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * A view is either:
 * - The entire main view.
 * - A portion of the main view (for panoramic projections).
 * - A light-probe view (either planar, cube-map, irradiance grid).
 *
 * A pass is a container for scene data. It is view agnostic but has specific logic depending on
 * its type. Passes are shared between views.
 */

#pragma once

#include "DRW_render.hh"

#include "eevee_camera.hh"
#include "eevee_depth_of_field.hh"
#include "eevee_pipeline.hh"
#include "eevee_renderbuffers.hh"
#include "eevee_shader.hh"
#include "eevee_velocity.hh"

namespace blender::eevee {

class Instance;
class Film;

/* -------------------------------------------------------------------- */
/** \name ShadingView
 *
 * Render the scene and fill all render passes data.
 * \{ */

class ShadingView {
 private:
  Instance &inst_;
  /** Static string pointer. Used as debug name and as UUID for texture pool. */
  const char *name_;
  /** Cubemap face index. Used by panoramic views and film reprojection. */
  ePanoramicFace face_id_;

  /** Ray-tracing persistent buffers. Only opaque and refraction can have surface tracing. */
  RayTraceBuffer rt_buffer_opaque_;
  RayTraceBuffer rt_buffer_refract_;
  DepthOfFieldBuffer dof_buffer_;
  DepthOfFieldBuffer outline_dof_buffer_;

  Framebuffer prepass_fb_ = {"prepass_fb_"};
  Framebuffer combined_fb_ = {"combined_fb_"};
  Framebuffer gbuffer_fb_ = {"gbuffer_fb_"};
  Framebuffer transparent_fb_ = {"transparent"};
  Framebuffer stencil_preview_fb_ = {"stencil_preview"};
  TextureFromPool postfx_tx_;
  TextureFromPool outline_postfx_tx_;

  /** Main views is created from the camera (or is from the viewport). It is not jittered. */
  View main_view_ = {"main_view"};
  /**
   * Sub views is jittered versions or the main views. This allows jitter updates without trashing
   * the visibility culling cache.
   */
  View jitter_view_ = {"jitter_view"};
  /** Same as jitter_view_ but has Depth Of Field jitter applied. */
  View render_view_;

  /** Render size of the view. Can change between scene sample eval. */
  int2 extent_ = {-1, -1};

  /** Sub-pixel jitter used by the jittered views this frame, in render pixels. */
  float2 render_jitter_ = float2(0.0f);

  bool is_enabled_ = false;

 public:
  ShadingView(Instance &inst, const char *name, ePanoramicFace face_id)
      : inst_(inst),
        name_(name),
        face_id_(face_id),
        render_view_(name) {};

  ~ShadingView() {};

  bool is_enabled() const
  {
    return is_enabled_;
  }
  View &main_view()
  {
    return main_view_;
  }
  RayTraceBuffer &opaque_rt_buffer()
  {
    return rt_buffer_opaque_;
  }
  float2 last_render_jitter() const
  {
    return render_jitter_;
  }

  void init();

  void sync();

  void render();
  void render_dlss_guides(Film &film);

 private:
  void render_transparent_pass(RenderBuffers &rbufs);

  bool is_stencil_value_preview() const;
  void render_stencil_value_preview();

  gpu::Texture *render_postfx(gpu::Texture *input_tx,
                              TextureFromPool &postfx_tx,
                              DepthOfFieldBuffer &dof_buffer,
                              bool use_filter_materials);

  void update_view();
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Main View
 *
 * Container for all views needed to render the final image.
 * We might need up to 6 views for panoramic cameras.
 * All views are always available but only enabled for if needed.
 * \{ */

class MainView {
 private:
  /* WORKAROUND: Defining this as an array does not seems to work on GCC < 9.4.
   * It tries to use the copy constructor and fails because ShadingView is non-copyable and
   * non-movable. */
  ShadingView shading_views_0;
  ShadingView shading_views_1;
  ShadingView shading_views_2;
  ShadingView shading_views_3;
  ShadingView shading_views_4;
  ShadingView shading_views_5;
#define shading_views_ (&shading_views_0)

 public:
  MainView(Instance &inst)
      : shading_views_0(inst, "posX_view", PANORAMIC_FACE_POS_X),
        shading_views_1(inst, "negX_view", PANORAMIC_FACE_NEG_X),
        shading_views_2(inst, "posY_view", PANORAMIC_FACE_POS_Y),
        shading_views_3(inst, "negY_view", PANORAMIC_FACE_NEG_Y),
        shading_views_4(inst, "posZ_view", PANORAMIC_FACE_POS_Z),
        shading_views_5(inst, "negZ_view", PANORAMIC_FACE_NEG_Z)
  {
  }

  void init()
  {
    for (auto i : IndexRange(6)) {
      shading_views_[i].init();
    }
  }

  void sync()
  {
    for (auto i : IndexRange(6)) {
      shading_views_[i].sync();
    }
  }

  void render()
  {
    for (auto i : IndexRange(6)) {
      shading_views_[i].render();
    }
  }

  View &surface_eval_view()
  {
    for (auto i : IndexRange(6)) {
      if (shading_views_[i].is_enabled()) {
        return shading_views_[i].main_view();
      }
    }
    return shading_views_0.main_view();
  }

  void render_dlss_guides(Film &film)
  {
    for (auto i : IndexRange(6)) {
      shading_views_[i].render_dlss_guides(film);
    }
  }

  RayTraceBuffer &opaque_rt_buffer()
  {
    return shading_views_[PANORAMIC_FACE_NEG_Z].opaque_rt_buffer();
  }

  float2 last_render_jitter() const
  {
    return shading_views_[PANORAMIC_FACE_NEG_Z].last_render_jitter();
  }

#undef shading_views_
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Capture View
 *
 * View for capturing cube-map renders outside a ShadingView.
 * \{ */

class CaptureView {
 private:
  Instance &inst_;
  Framebuffer combined_fb_ = {"Capture.Combined"};
  Framebuffer gbuffer_fb_ = {"Capture.Gbuffer"};

 public:
  CaptureView(Instance &inst) : inst_(inst) {}
  void render_world();
  void render_probes();
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Lookdev View
 *
 * View for rendering the lookdev HDRI spheres.
 * \{ */

class LookdevView {
 private:
  Instance &inst_;

  View view_ = {"Lookdev.View"};

 public:
  LookdevView(Instance &inst) : inst_(inst) {}
  void render();
};

/** \} */

}  // namespace blender::eevee
