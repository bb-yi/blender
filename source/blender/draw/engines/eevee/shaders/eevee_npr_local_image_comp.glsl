/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_local_image)

/* Local images store premultiplied color. A negative alpha tags pixels outside the
 * pass domain. Transparent samples *inside* the domain remain valid. */
#define LOCAL_OUTSIDE float4(0.0f, 0.0f, 0.0f, -1.0f)

bool owns_pixel(int2 p)
{
  return (texelFetch(instance_tx, p, 0).r & 0x7fffffffu) == uint(instance_id);
}

/* Each dispatch has a single writer per pixel. Job barriers serialize the reduction.
 * Store a source texel, so depth and full instance identity never get quantized. */
uint source_key(int2 q)
{
  return uint(q.x + q.y * imageSize(combined_img).x) + 1u;
}

void nominate_source(int2 p, int2 q, int2 overlap_p)
{
  uint key = imageLoad(winner_img, overlap_p).r;
  if (key != 0u) {
    int width = imageSize(combined_img).x;
    int2 other = int2(int(key - 1u) % width, int(key - 1u) / width);
    float z = texelFetch(depth_tx, q, 0).r;
    float other_z = texelFetch(depth_tx, other, 0).r;
    float d = dot(float2(q - p), float2(q - p));
    float other_d = dot(float2(other - p), float2(other - p));
    uint other_id = texelFetch(instance_tx, other, 0).r & 0x7fffffffu;
    bool later = uint(instance_id) == other_id ? source_key(q) >= key : uint(instance_id) > other_id;
    if (z < other_z || (z == other_z && (d > other_d || (d == other_d && later)))) {
      return;
    }
  }
  imageStore(winner_img, overlap_p, uint4(source_key(q)));
}

float4 local_sample(int2 p)
{
  if (any(lessThan(p, int2(0))) || any(greaterThanEqual(p, roi_size))) {
    return LOCAL_OUTSIDE;
  }
  return texelFetch(source_tx, int3(p, 0), 0);
}

/* Track the original surface even through successive extensions and filters. */
int2 source_offset(int2 p)
{
  if (textureSize(source_tx, 0).z > 1) {
    return int2(texelFetch(source_tx, int3(p, 1), 0).xy);
  }
  return int2(0);
}

void store_pixel(int2 p, float4 color, int2 delta)
{
  imageStore(result_img, int3(p, 0), color);
  if (imageSize(result_img).z > 1) {
    imageStore(result_img, int3(p, 1), float4(float2(delta), 0.0f, 0.0f));
  }
}

float4 extend_row(int2 p)
{
  for (int i = 0; i <= radius; i++) {
    if (local_sample(p - int2(i, 0)).a >= 0.0f) {
      return float4(float(-i), 0.0f, 0.0f, 1.0f);
    }
    if (i != 0 && local_sample(p + int2(i, 0)).a >= 0.0f) {
      return float4(float(i), 0.0f, 0.0f, 1.0f);
    }
  }
  return LOCAL_OUTSIDE;
}

void extend_column(int2 p, float4 center)
{
  if (center.a >= 0.0f || owns_pixel(origin + p)) {
    store_pixel(p, center, source_offset(p));
    return;
  }
  int best = radius * radius + 1;
  int2 best_p = p;
  float target_depth = texelFetch(depth_tx, origin + p, 0).r;
  for (int y = max(-radius, -p.y); y <= min(radius, roi_size.y - p.y - 1); y++) {
    float4 seed = texelFetch(seed_tx, int3(p + int2(0, y), 0), 0);
    int dx = int(seed.x);
    int d2 = dx * dx + y * y;
    if (seed.a < 0.0f || d2 >= best) {
      continue;
    }
    int2 q = p + int2(dx, y);
    /* The main depth buffer uses reverse Z. */
    if (texelFetch(depth_tx, origin + q - source_offset(q), 0).r >= target_depth) {
      best = d2;
      best_p = q;
    }
  }
  float4 color = best <= radius * radius ? local_sample(best_p) * opacity : LOCAL_OUTSIDE;
  store_pixel(p, color, p - best_p + source_offset(best_p));
}

float4 blur_axis(int2 p, float4 center, int2 axis)
{
  if (center.a < 0.0f) {
    return LOCAL_OUTSIDE;
  }
  /* Recurrence for normalized binomial weights, starting at the central coefficient. */
  float4 sum = center;
  float weight = 1.0f;
  float total = 1.0f;
  for (int i = 1; i <= radius; i++) {
    weight *= float(radius - i + 1) / float(radius + i);
    float4 a = local_sample(p - i * axis);
    float4 b = local_sample(p + i * axis);
    sum += weight * ((a.a < 0.0f ? float4(0.0f) : a) + (b.a < 0.0f ? float4(0.0f) : b));
    total += weight * 2.0f;
  }
  return sum / total;
}

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, roi_size))) {
    return;
  }
  int2 screen_p = p + origin;
  int2 overlap_p = screen_p - overlap_origin;
  bool shared_pixel = all(greaterThanEqual(overlap_p, int2(0))) &&
                      all(lessThan(overlap_p, overlap_size));
  if (operation == NPR_LOCAL_COMPOSITE) {
    if (shared_pixel && imageLoad(winner_img, overlap_p).r != 0u) {
      float4 layer = imageLoad(overlay_img, overlap_p);
      float4 background = imageLoad(combined_img, screen_p);
      imageStore(combined_img, screen_p, float4(layer.rgb, 0.0f) + background * (1.0f - layer.a));
    }
    return;
  }
  if (operation == NPR_LOCAL_EXTRACT) {
    float4 color = imageLoad(combined_img, screen_p);
    color.a = 1.0f - color.a;
    bool member = owns_pixel(screen_p) &&
                  (tree_id == 0 || texelFetch(owner_tx, screen_p, 0).r == uint(tree_id));
    store_pixel(p, member ? color : LOCAL_OUTSIDE, int2(0));
    return;
  }
  float4 center = local_sample(p);
  if (operation == NPR_LOCAL_NOMINATE || operation == NPR_LOCAL_SELECT) {
    int2 delta = source_offset(p);
    if (shared_pixel && center.a >= 0.0f && any(notEqual(delta, int2(0)))) {
      int2 q = screen_p - delta;
      if (operation == NPR_LOCAL_NOMINATE) {
        nominate_source(screen_p, q, overlap_p);
      }
      else if (imageLoad(winner_img, overlap_p).r != source_key(q)) {
        center = LOCAL_OUTSIDE;
      }
    }
    if (operation == NPR_LOCAL_SELECT) {
      store_pixel(p, center, delta);
    }
    return;
  }
  if (operation == NPR_LOCAL_SEED) {
    imageStore(result_img, int3(p, 0), extend_row(p));
  }
  else if (operation == NPR_LOCAL_EXTEND) {
    extend_column(p, center);
  }
  else if (operation == NPR_LOCAL_BLUR_X || operation == NPR_LOCAL_BLUR_Y) {
    store_pixel(p, blur_axis(p, center, operation == NPR_LOCAL_BLUR_X ? int2(1, 0) : int2(0, 1)),
                source_offset(p));
  }
  else if (center.a >= 0.0f) {
    float4 result = float4(center.rgb, 1.0f - center.a);
    if (!owns_pixel(screen_p)) {
      if (shared_pixel) {
        imageStore(overlay_img, overlap_p, center);
        return;
      }
      float4 background = imageLoad(combined_img, screen_p);
      result = float4(center.rgb, 0.0f) + background * (1.0f - center.a);
    }
    imageStore(combined_img, screen_p, result);
  }
}
