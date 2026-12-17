/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_npr_local_image_infos.hh"
#include "eevee_npr_motion_lib.bsl.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_npr_local_image)

/* Region coordinates always use screen pixels, independent of the image resolution. */
void extend_region(int2 p)
{
  uint coverage = texelFetch(coverage_tx, p, 0).r;
  int2 offset = coverage == 2u ? texelFetch(offset_tx, p, 0).xy : int2(0);
  if (coverage == 0u) {
    float target_depth = texelFetch(depth_tx, p + origin, 0).r;
    int best_distance = radius * radius;
    float best_depth = -1.0f;
    int best_index = -1;
    int first_word = max(0, p.x - radius) >> 5;
    int last_word = min(roi_size.x - 1, p.x + radius) >> 5;
    /* Search rows in order of increasing distance. Stop when even an aligned texel would
     * be farther away. Equal distances use depth, then raster order, regardless of traversal. */
    for (int row = 0; row <= 2 * radius; row++) {
      int dy = (row & 1) == 0 ? row / 2 : -(row + 1) / 2;
      if (dy * dy > best_distance) {
        break;
      }
      int y = p.y + dy;
      if (y < 0 || y >= roi_size.y) {
        continue;
      }
      for (int word = first_word; word <= last_word; word++) {
        uint bits = texelFetch(row_mask_tx, int2(word, y), 0).r;
        if (bits == 0u) {
          continue;
        }
        int center = p.x - word * 32;
        uint left = center < 0 ? 0u : bits & (0xffffffffu >> uint(31 - min(center, 31)));
        uint right = bits ^ left;
        while ((left | right) != 0u) {
          /* Only occluded candidates require a second lookup on the same side. */
          int l = findMSB(left);
          int r = findLSB(right);
          bool use_left = right == 0u || (left != 0u && center - l <= r - center);
          int x = use_left ? l : r;
          int dx = x - center;
          int distance_sq = dx * dx + dy * dy;
          if (distance_sq > best_distance) {
            break;
          }
          int2 q = int2(word * 32 + x, y);
          int index = q.y * roi_size.x + q.x;
          if (texelFetch(coverage_tx, q, 0).r == 2u) {
            q -= texelFetch(offset_tx, q, 0).xy;
          }
          /* Reverse Z. Depth and offsets always refer to the original surface. */
          float z = texelFetch(depth_tx, q + origin, 0).r;
          if (z < target_depth) {
            left &= ~(1u << uint(x));
            right &= ~(1u << uint(x));
            continue;
          }
          if (distance_sq < best_distance || z > best_depth ||
              (z == best_depth && index < best_index))
          {
            best_depth = z;
            best_distance = distance_sq;
            best_index = index;
            offset = p - q;
            coverage = 2u;
          }
          if (use_left) {
            left = 0u;
          }
          else {
            right = 0u;
          }
        }
      }
    }
  }
  imageStore(coverage_img, p, uint4(coverage));
  /* An invalid offset lets a branch query use one signed sampler without another mask. */
  imageStore(offset_img, p, int4(coverage == 0u ? int2(32767) : offset, 0, 0));
}

/* The union must be commutative even for two paths of the same cumulative radius.
 * Choose the nearest original surface, then frontmost depth and raster order. */
void merge_regions(int2 p)
{
  uint a = texelFetch(coverage_tx, p, 0).r;
  uint b = texelFetch(row_mask_tx, p, 0).r;
  int2 delta = int2(32767);
  uint mask = max(a, b);
  if (mask == 1u) {
    delta = int2(0);
  }
  if (mask == 2u) {
    int2 x = texelFetch(offset_tx, p, 0).xy;
    int2 y = texelFetch(other_offset_tx, p, 0).xy;
    delta = a == 2u ? x : y;
    if (a == 2u && b == 2u) {
      float d1 = dot(float2(x), float2(x));
      float d2 = dot(float2(y), float2(y));
      float z1 = texelFetch(depth_tx, p + origin - x, 0).r;
      float z2 = texelFetch(depth_tx, p + origin - y, 0).r;
      bool earlier = y.y > x.y || (y.y == x.y && y.x > x.x);
      if (d2 < d1 || (d2 == d1 && (z2 > z1 || (z2 == z1 && earlier)))) {
        delta = y;
      }
    }
  }
  imageStore(coverage_img, p, uint4(mask));
  imageStore(offset_img, p, int4(delta, 0, 0));
}

/* Each dispatch has a single writer per pixel. Job barriers serialize the reduction.
 * Store a source texel, so depth and full instance identity never get quantized. */
uint source_key(int2 q)
{
  return uint(q.x + q.y * imageSize(combined_img).x) + 1u;
}

bool nominate_source(int2 p, int2 q, int2 overlap_p, float4 color)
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
      return false;
    }
  }
  imageStore(winner_img, overlap_p, uint4(source_key(q)));
  imageStore(overlay_img, overlap_p, color);
  return true;
}

void main()
{
  int2 p = int2(gl_GlobalInvocationID.xy);
  if (radius == -1) {
    if (all(lessThan(p, overlap_size)) && imageLoad(winner_img, p).r != 0u) {
      float4 color = imageLoad(overlay_img, p);
      float4 background = imageLoad(combined_img, p + overlap_origin);
      imageStore(combined_img, p + overlap_origin, float4(color.rgb, 0.0f) + background * (1.0f - color.a));
    }
    return;
  }
  if (any(greaterThanEqual(p, roi_size))) {
    return;
  }
  if (radius == -2) {
    merge_regions(p);
    return;
  }
  int2 screen_p = p + origin;
  if (radius > 0) {
    extend_region(p);
  }
  else if (source_layer < 0) {
    bool member = (texelFetch(instance_tx, screen_p, 0).r & 0x7fffffffu) == uint(instance_id) &&
                  (tree_id == 0 || texelFetch(owner_tx, screen_p, 0).r == uint(tree_id));
    float4 color = texelFetch(snapshot_tx, screen_p, 0);
    color.a = 1.0f - color.a;
    imageStore(coverage_img, p, uint4(member ? 1u : 0u));
    imageStore(result_img, int3(p, 0), member ? color : float4(0.0f));
  }
  else if (imageLoad(coverage_img, p).r != 0u) {
    float2 uv = (float2(p) + 0.5f) / float2(roi_size);
    float4 color = textureLod(source_tx, float3(uv, float(source_layer)), 0.0f);
    if (imageLoad(coverage_img, p).r == 1u) {
      imageStore(combined_img, screen_p, float4(color.rgb, 1.0f - color.a));
    }
    else if (color.a > 0.0f) {
      int2 overlap_p = screen_p - overlap_origin;
      bool competing = all(greaterThanEqual(overlap_p, int2(0))) &&
                       all(lessThan(overlap_p, overlap_size));
      if (competing || extension_origin.x >= 0) {
        int2 q = screen_p - texelFetch(offset_tx, p, 0).xy;
        if (competing && !nominate_source(screen_p, q, overlap_p, color)) {
          return;
        }
        if (extension_origin.x >= 0) {
          uint guide = eevee::npr_motion::encode(screen_p, q, color.a, uint(extension_owner));
          imageStore(extension_img, screen_p - extension_origin, uint4(guide));
        }
      }
      if (competing) {
        return;
      }
      float4 background = imageLoad(combined_img, screen_p);
      imageStore(combined_img, screen_p, float4(color.rgb, 0.0f) + background * (1.0f - color.a));
    }
  }
}
