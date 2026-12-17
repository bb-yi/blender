/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

namespace blender::nodes {

/* Only render image sockets use this library. Their logical grid can differ from
 * the pass, the viewport and the padded GPU array. They expose a single level. */
inline constexpr char glsl_image_handle_source[] = R"GLSL(
ivec2 npr_handle_textureSize(TextureHandle img, int level)
{
  if (level != 0) return ivec2(0);
#if defined(MAT_FILTER)
  return filter_source_extent(img);
#elif defined(MAT_DEFERRED_NPR)
  return npr_image_extent();
#else
  return ivec2(eevee_uniform_data_get().film.render_extent);
#endif
}

int npr_handle_textureQueryLevels(TextureHandle img)
{
  return 1;
}

vec4 npr_handle_texture(TextureHandle img, vec2 uv)
{
  return TextureHandle_eval_uv(img, uv);
}

vec4 npr_handle_texture(TextureHandle img, vec2 uv, float bias)
{
  return npr_handle_texture(img, uv);
}

vec4 npr_handle_textureLod(TextureHandle img, vec2 uv, float lod)
{
  return npr_handle_texture(img, uv);
}

vec4 npr_handle_textureGrad(TextureHandle img, vec2 uv, vec2 dx, vec2 dy)
{
  return npr_handle_texture(img, uv);
}

vec4 npr_handle_texelFetch(TextureHandle img, ivec2 pixel, int level)
{
  if (level != 0) return vec4(0.0);
  ivec2 size = npr_handle_textureSize(img, 0);
  vec2 uv = (vec2(pixel) + 0.5) / vec2(size);
#if defined(MAT_FILTER)
  return filter_sample_uv(img, uv, false);
#else
  return npr_handle_texture(img, uv);
#endif
}

vec4 npr_handle_textureGather(TextureHandle img, vec2 uv, int component)
{
  ivec2 p = ivec2(floor(uv * vec2(npr_handle_textureSize(img, 0)) - 0.5));
  return vec4(npr_handle_texelFetch(img, p + ivec2(0, 1), 0)[component],
              npr_handle_texelFetch(img, p + ivec2(1, 1), 0)[component],
              npr_handle_texelFetch(img, p + ivec2(1, 0), 0)[component],
              npr_handle_texelFetch(img, p, 0)[component]);
}

vec4 npr_handle_textureGather(TextureHandle img, vec2 uv)
{
  return npr_handle_textureGather(img, uv, 0);
}
)GLSL";

}  // namespace blender::nodes
