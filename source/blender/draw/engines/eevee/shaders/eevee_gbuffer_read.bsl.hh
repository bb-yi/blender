/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * G-buffer: Packing and unpacking of G-buffer data.
 *
 * See #GBuffer for a breakdown of the G-buffer layout.
 *
 * There is two way of indexing closure data from the GBuffer:
 * - per "bin": same closure indices as during the material evaluation pass.
 *              Can have none-closures.
 * - per "layer": gbuffer internal storage order. Tightly packed, will only have none-closures at
 *                the end of the array.
 *
 * Indexing per bin is better to avoid parameter discontinuity for a given closure
 * (i.e: for denoising), whereas indexing per layer is better for iterating through the closure
 * without dealing with none-closures.
 */

#include "eevee_gbuffer_types.bsl.hh"

namespace gbuffer::detail {

/* -------------------------------------------------------------------- */
/** \name G-buffer Read
 * \{ */

ClosureUndetermined unpack_closure(ClosurePacking cl_in)
{
  ClosureUndetermined cl = {};
  cl.npr = closure_npr_direct_default();
  cl.type = gbuffer::mode_to_closure_type(cl_in.mode);
  /* Common to all configs. */
  cl.color = gbuffer::closure_color_unpack(cl_in.data0);
  cl.N = cl_in.N;
  /* Some closures require additional unpacking. */
  switch (cl_in.mode) {
    case GBUF_HAIR:
      gbuffer::Hair::unpack_additional(cl, cl_in.data1);
      break;
    case GBUF_REFLECTION:
      gbuffer::Reflection::unpack_additional(cl, cl_in.data1);
      break;
    case GBUF_REFLECTION_COLORLESS:
      gbuffer::ReflectionColorless::unpack_additional(cl, cl_in.data0);
      break;
    case GBUF_REFRACTION:
      gbuffer::Refraction::unpack_additional(cl, cl_in.data1);
      break;
    case GBUF_REFRACTION_COLORLESS:
      gbuffer::RefractionColorless::unpack_additional(cl, cl_in.data0);
      break;
    case GBUF_THIN_REFRACTION:
      gbuffer::ThinRefraction::unpack_additional(cl, cl_in.data1);
      break;
    case GBUF_THIN_REFRACTION_COLORLESS:
      gbuffer::ThinRefractionColorless::unpack_additional(cl, cl_in.data0);
      break;
    case GBUF_SUBSURFACE:
      gbuffer::Subsurface::unpack_additional(cl, cl_in.data1);
      break;
    default:
      break;
  }
  return cl;
}

}  // namespace gbuffer::detail

namespace gbuffer {

using Header = gbuffer::Header;

/* Result of reading the GBuffer. Data are to be indexed by layers.
 * Note that the normal of the first closure is always guaranteed to be valid even if the closure
 * has invalid type.*/
struct Layers {
  ClosureUndetermined layer[GBUFFER_LAYER_MAX];
  Header header;

  float3 surface_N() const
  {
    return this->layer[0].N;
  }

  bool has_any_closure() const
  {
    return this->layer[0].type != CLOSURE_NONE_ID;
  }
  bool has_no_closure() const
  {
    return this->layer[0].type == CLOSURE_NONE_ID;
  }

  ClosureUndetermined layer_get(uchar i) const
  {
    switch (i) {
      case 0:
        return this->layer[0];
      case 1:
        return this->layer[1];
      case 2:
        return this->layer[2];
    }
    assert(false);
    return this->layer[0];
  }
};

struct Reader {
  [[sampler(GBUF_HEADER_TEX_SLOT)]] usampler2DArray gbuf_header_tx;
  [[sampler(GBUF_CLOSURE_TEX_SLOT)]] sampler2DArray gbuf_closure_tx;
  [[sampler(GBUF_NORMAL_TEX_SLOT)]] sampler2DArray gbuf_normal_tx;

  uint fetch_object_id(int2 texel) const
  {
    return texelFetch(gbuf_header_tx, int3(texel, 1), 0).r & GBUF_OBJECT_ID_MASK;
  }

  float4 fetch_data(int2 texel, uchar layer) const
  {
#if defined(GPU_NVIDIA) && defined(GPU_OPENGL)
    /* WORKAROUND: Compiler bug where the loads are somehow invalid inside the ray tile
     * classification shader. */
    layer = min(layer, 9999u);
#endif
    return texelFetch(gbuf_closure_tx, int3(texel, int(layer)), 0);
  }

  float4 fetch_normal(int2 texel, uchar layer) const
  {
#if defined(GPU_NVIDIA) && defined(GPU_OPENGL)
    /* WORKAROUND: Compiler bug where the loads are somehow invalid inside the ray tile
     * classification shader. */
    layer = min(layer, 9999u);
#endif
    return texelFetch(gbuf_normal_tx, int3(texel, int(layer)), 0);
  }

  float4 fetch_additional_data(int2 texel) const
  {
    auto &samp = gbuf_normal_tx;
    return texelFetch(samp, int3(texel, textureSize(samp, 0).z - 1), 0);
  }

  /* Read only one layer from the GBuffer. */
  ClosureUndetermined read_layer(
      uchar normal_id, uchar closure_len, GBufferMode bin_mode, int2 texel, uchar layer_id) const
  {
    if (bin_mode == GBUF_NONE) {
      return closure_new(ClosureType(CLOSURE_NONE_ID));
    }

    ClosurePacking cl_in;
    cl_in.mode = bin_mode;

    float2 packed_N = fetch_normal(texel, normal_id).xy;
    cl_in.N = normal_unpack(packed_N);

    cl_in.data0 = fetch_data(texel, layer_id);
    if (cl_in.use_data1()) {
      cl_in.data1 = fetch_data(texel, layer_id + closure_len);
    }
    return detail::unpack_closure(cl_in);
  }

  Header read_header(int2 texel) const
  {
    return Header::from_data(texelFetch(gbuf_header_tx, int3(texel, 0), 0).r);
  }

  bool has_npr_neighbor(int2 texel, int2 size) const
  {
    /* Cover single-pixel dither as well as the lower-resolution trace footprint. */
    for (int i = 0; i < 9; i++) {
      const int2 delta = int2(i % 3, i / 3) - 1;
      if (i != 4 && read_header(clamp(texel + delta, int2(0), size - 1)).has_npr_payload()) {
        return true;
      }
      if ((i & 1) != 0 && read_header(clamp(texel + delta * 2, int2(0), size - 1)).has_npr_payload()) {
        return true;
      }
    }
    return false;
  }

  float3 read_npr_radiance(int2 texel, uint layer) const
  {
    return rgb9e5_decode(texelFetch(gbuf_header_tx, int3(texel, layer), 0).r);
  }

  float3 read_npr_rim(Header header, int2 texel) const
  {
    return header.has_npr_payload() ? read_npr_radiance(texel, GBUF_NPR_RIM_LAYER) : float3(0.0f);
  }

  ClosureUndetermined read_npr_payload(
      Header header, int2 texel, uint bin, ClosureUndetermined cl) const
  {
    if (header.has_npr_payload() && cl.type != CLOSURE_NONE_ID) {
      cl.color = read_npr_radiance(texel, GBUF_NPR_COLOR_LAYER + bin);
      cl.npr.enabled = header.npr_direct_enabled(bin);
      cl.npr.additive = read_npr_radiance(texel, GBUF_NPR_ADDITIVE_LAYER + bin);
      cl.npr.indirect_weight = read_npr_radiance(texel, GBUF_NPR_INDIRECT_WEIGHT_LAYER)[bin];
      cl.npr.light_policy.code = texelFetch(
          gbuf_header_tx, int3(texel, GBUF_NPR_LIGHT_POLICY_LAYER + bin), 0).r;
      cl.npr.light_policy.strength = read_npr_radiance(texel, GBUF_NPR_SHADOW_STRENGTH_LAYER)[bin];
      cl.npr.light_policy.direct_gain = read_npr_radiance(texel, GBUF_NPR_DIRECT_GAIN_LAYER)[bin];
      if (cl.npr.enabled) {
        cl.npr.multiplier = read_npr_radiance(texel, GBUF_NPR_MULTIPLIER_LAYER + bin);
      }
    }
    if (header.has_npr_sss_additive() && cl.type == CLOSURE_BSSRDF_BURLEY_ID) {
      cl.npr.additive = read_npr_radiance(texel, GBUF_NPR_ADDITIVE_LAYER);
    }
    if (header.has_surface_diffusion() && cl.type != CLOSURE_NONE_ID) {
      cl.npr.diffusion = float4(
          read_npr_radiance(texel, GBUF_DIFFUSION_RADIUS_LAYER + bin),
          uintBitsToFloat(texelFetch(
              gbuf_header_tx, int3(texel, GBUF_DIFFUSION_STRENGTH_LAYER + bin), 0).r));
    }
    return cl;
  }

  /* Read the entirety of the GBuffer by layer. */
  Layers read_layers(int2 texel) const
  {
    Layers layers;

    layers.header = Header::from_data(texelFetch(gbuf_header_tx, int3(texel, 0), 0).r);
    uint3 layer_types = layers.header.bin_types_per_layer();
    uchar closure_count = layers.header.closure_len();
    uint3 bin_indices = layers.header.bin_index_per_layer();

    for (int i = 0; i < 3 /* GBUFFER_LAYER_MAX */; i++) [[unroll]] {
      layers.layer[i] = read_layer(
          layers.header.tangent_space_id(i), closure_count, GBufferMode(layer_types[i]), texel, i);
      layers.layer[i] = read_npr_payload(layers.header, texel, bin_indices[i], layers.layer[i]);
    }
    return layers;
  }

  /* Read only one bin from the GBuffer. */
  ClosureUndetermined read_bin(Header header, int2 texel, uchar bin_index) const
  {
    GBufferMode bin_mode = header.bin_type(bin_index);

    uchar layer_id = header.bin_to_layer(bin_index);
    uchar normal_id = header.tangent_space_id(layer_id);
    uchar closure_count = header.closure_len();

    return read_npr_payload(
        header, texel, bin_index, read_layer(normal_id, closure_count, bin_mode, texel, layer_id));
  }
  ClosureUndetermined read_bin(int2 texel, uchar bin_index) const
  {
    Header header = Header::from_data(texelFetch(gbuf_header_tx, int3(texel, 0), 0).r);
    GBufferMode bin_mode = header.bin_type(bin_index);

    uchar layer_id = header.bin_to_layer(bin_index);
    uchar normal_id = header.tangent_space_id(layer_id);
    uchar closure_count = header.closure_len();

    return read_npr_payload(
        header, texel, bin_index, read_layer(normal_id, closure_count, bin_mode, texel, layer_id));
  }

  /* Load thickness data only if available. Return 0 otherwise. */
  Thickness read_thickness(Header header, int2 texel) const
  {
    if (!header.has_additional_data()) {
      return Thickness::zero();
    }
    float2 data_packed = fetch_additional_data(texel).rg;
    return AdditionalInfo::unpack(data_packed).thickness;
  }

  float read_surface_depth(Header header, int2 texel, float fallback_depth) const
  {
    if (!header.use_surface_depth()) {
      return fallback_depth;
    }
    float2 data_packed = fetch_additional_data(texel).rg;
    return AdditionalInfo::unpack(data_packed).surface_depth;
  }

  /* Returns the first world normal stored in the gbuffer. Assume gbuffer header is non-null. */
  float3 read_normal(int2 texel) const
  {
    return normal_unpack(fetch_normal(texel, 0).rg);
  }

  /* Returns the object id stored in the gbuffer. Assume gbuffer header is non-null and object id
   * is stored. */
  uint read_object_id(int2 texel) const
  {
    return fetch_object_id(texel);
  }
};

Header read_header(int2 texel)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_header(texel);
}

Layers read_layers(int2 texel)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_layers(texel);
}

ClosureUndetermined read_bin(Header header, int2 texel, uchar bin_index)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_bin(header, texel, bin_index);
}

ClosureUndetermined read_bin(int2 texel, uchar bin_index)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_bin(texel, bin_index);
}

Thickness read_thickness(Header header, int2 texel)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_thickness(header, texel);
}

float read_surface_depth(Header header, int2 texel, float fallback_depth)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_surface_depth(header, texel, fallback_depth);
}

float3 read_normal(int2 texel)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_normal(texel);
}

uint read_object_id(int2 texel)
{
  [[resource_table]] const gbuffer::Reader &reader = resource_table_get(gbuffer::Reader);
  return reader.read_object_id(texel);
}

/** \} */

}  // namespace gbuffer
