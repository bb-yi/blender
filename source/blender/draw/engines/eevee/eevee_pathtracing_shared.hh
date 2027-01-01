/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared path tracing scene data between host and shader code.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

/* 材质行为标志位 */
#define PT_MAT_FLAG_HAS_TRANSMISSION (1u << 0u)
#define PT_MAT_FLAG_TRANSPARENT_SHADOW (1u << 1u)
#define PT_MAT_FLAG_THIN_WALLED (1u << 2u)
#define PT_MAT_FLAG_IS_FALLBACK (1u << 3u)
#define PT_MAT_FLAG_HAS_ALPHA (1u << 4u)
#define PT_MAT_FLAG_TRANSLUCENT (1u << 5u)
#define PT_MAT_FLAG_IS_HAIR (1u << 6u)
#define PT_MAT_FLAG_HAS_SSS (1u << 7u)

/* flags[8..11]: dominant_bounce (0=Auto, 1=Surface, 2=Transmission, 3=Reflection)
 * flags[12..15]: nested_priority (0..15) */
#define PT_MAT_DOMINANT_SHIFT 8u
#define PT_MAT_NESTED_SHIFT 12u
#define PT_MAT_FLAG_PSD_EXCLUDE (1u << 16u)
#define PT_MAT_FLAG_BLOCK_MV (1u << 17u)
#define PT_MAT_FLAG_SSS_LEGACY (1u << 18u)
#ifndef PT_MAT_FLAG_SHADOW_THIN_WALLED
#  define PT_MAT_FLAG_SHADOW_THIN_WALLED (1u << 19u)
#endif
#ifndef PT_MAT_FLAG_SHADOW_RAYCAST_ONLY_ALPHA
#  define PT_MAT_FLAG_SHADOW_RAYCAST_ONLY_ALPHA (1u << 23u)
#endif
#ifndef PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP
#  define PT_MAT_FLAG_SHADOW_TRANSPARENT_SKIP (1u << 24u)
#endif
#ifndef PT_MAT_FLAG_SHADOW_BACKFACE_SKIP
#  define PT_MAT_FLAG_SHADOW_BACKFACE_SKIP (1u << 25u)
#endif
#ifndef PT_MAT_FLAG_SHADOW_FRONTFACE_SKIP
#  define PT_MAT_FLAG_SHADOW_FRONTFACE_SKIP (1u << 26u)
#endif
#ifndef PT_MAT_FLAG_TRANSPARENT_DIFFUSE
#  define PT_MAT_FLAG_TRANSPARENT_DIFFUSE (1u << 27u)
#endif
#ifndef PT_MAT_FLAG_TRANSPARENT_GLOSSY
#  define PT_MAT_FLAG_TRANSPARENT_GLOSSY (1u << 28u)
#endif
#ifndef PT_MAT_FLAG_TRANSPARENT_TRANSMISSION
#  define PT_MAT_FLAG_TRANSPARENT_TRANSMISSION (1u << 29u)
#endif
#ifndef PT_MAT_FLAG_COLOR_GLOSSY
#  define PT_MAT_FLAG_COLOR_GLOSSY (1u << 30u)
#endif
#ifndef PT_MAT_FLAG_SINGLE_GGX
#  define PT_MAT_FLAG_SINGLE_GGX (1u << 31u)
#endif
#ifndef PT_RAY_RAYCAST
#  define PT_RAY_RAYCAST (1u << 7u)
#endif
#ifndef PT_INST_FLAG_SHADOW_SHELL
#  define PT_INST_FLAG_SHADOW_SHELL (1u << 10u)
#endif
#ifndef PT_INST_FLAG_CURVES
#  define PT_INST_FLAG_CURVES (1u << 11u)
#endif
#ifndef PT_INST_FLAG_CURVES_2PLANE
#  define PT_INST_FLAG_CURVES_2PLANE (1u << 12u)
#endif
/* Camera coverage is independent of the low-byte TLAS shadow visibility mask. */
#define PT_INST_FLAG_CAMERA_ALPHA (1u << 13u)
#define PT_INST_FLAG_DEFORMING (1u << 14u)
#ifndef PT_SURFACE_COLOR
#  define PT_SURFACE_COLOR (1u << 0u)
#endif
#ifndef PT_SURFACE_EMISSION
#  define PT_SURFACE_EMISSION (1u << 1u)
#endif
#ifndef PT_SURFACE_ROUGHNESS
#  define PT_SURFACE_ROUGHNESS (1u << 2u)
#endif
#ifndef PT_SURFACE_METALLIC
#  define PT_SURFACE_METALLIC (1u << 3u)
#endif
#ifndef PT_SURFACE_TRANSMISSION
#  define PT_SURFACE_TRANSMISSION (1u << 4u)
#endif
#ifndef PT_SURFACE_ALPHA
#  define PT_SURFACE_ALPHA (1u << 5u)
#endif
#ifndef PT_SURFACE_TWO_SIDED
#  define PT_SURFACE_TWO_SIDED (1u << 6u)
#endif
#ifndef PT_SURFACE_VIEW_DEPENDENT
#  define PT_SURFACE_VIEW_DEPENDENT (1u << 7u)
#endif
#ifndef PT_SURFACE_PER_OBJECT
#  define PT_SURFACE_PER_OBJECT (1u << 8u)
#endif

/* PathTracingData::pad0 标志位（低位保留给 debug_flags）。 */
#define PT_DATA_FLAG_HAS_TRANSPARENT_SHADOW (1u << 6u)
#define PT_DATA_FLAG_PREV_COMPOSED_VALID (1u << 7u)
#define PT_DATA_FLAG_USE_SHARC (1u << 8u)
#define PT_DATA_FLAG_RESET_SHARC (1u << 9u)
#define PT_DATA_FLAG_DECAY_SHARC (1u << 10u)
#define PT_DATA_FLAG_USE_NEEAT (1u << 11u)
#define PT_DATA_FLAG_DLSS_RR_MODE (1u << 12u)
#define PT_DATA_FLAG_RESET_NEEAT (1u << 13u)
#define PT_DATA_FLAG_HAS_VOLUMES (1u << 14u)
#define PT_DATA_FLAG_USE_SSS (1u << 15u)
#define PT_DATA_FLAG_USE_PSR (1u << 16u)
#define PT_DATA_FLAG_DISABLE_RR (1u << 17u)
#define PT_DATA_FLAG_DENOISE_OFF (1u << 18u)
#define PT_DATA_FLAG_RAW_ONLY (1u << 19u)
#define PT_DATA_FLAG_USE_RESTIR_GI (1u << 20u)
#define PT_DATA_FLAG_RESET_RESTIR_GI (1u << 21u)
#define PT_DATA_FLAG_USE_REGIR (1u << 22u)
#define PT_DATA_FLAG_PREV_MOTION_VALID (1u << 23u)
#define PT_DATA_FLAG_NPR_COMPONENTS (1u << 24u)
#define PT_DATA_FLAG_SHADOW_PASS (1u << 25u)
#define PT_DATA_FLAG_RASTER_VOLUME (1u << 26u)
#define PT_DATA_FLAG_REFRACTION_LAYER (1u << 27u)
#define PT_DATA_FLAG_SHARED_LIGHTING (1u << 28u)
#define PT_DATA_FLAG_FILTER_DIRECT (1u << 29u)
#define PT_DATA_FLAG_SIGMA_SUN (1u << 30u)
#define PT_DATA_FLAG_USE_DEFORM_MV (1u << 31u)
#define PT_DATA_FLAG2_GLOBAL_COMPONENTS (1u << 0u)
#define PT_DATA_FLAG2_FILM_TRANSPARENT (1u << 1u)
#define PT_DATA_FLAG2_HAS_SHADOW_CATCHER (1u << 2u)
#define PT_DATA_FLAG2_HAS_LIGHT_LINKING (1u << 3u)
#define PT_DATA_FLAG2_REFERENCE_PRESET (1u << 4u)
#define PT_DATA_FLAG2_FINAL_RENDER (1u << 5u)
#define PT_DATA_FLAG2_GPU_FROXEL_VOLUME (1u << 6u)
#define PT_DATA_FLAG2_GPU_FROXEL_EMIT_CAM_ONLY (1u << 7u)
#define PT_DATA_FLAG2_NAVIGATING (1u << 8u)
#define PT_DATA_FLAG2_VOLUMETRIC_SHADOWS (1u << 9u)
#define PT_DATA_FLAG2_CYCLES_ALIGNMENT (1u << 10u)
#define PT_DATA_FLAG2_FULL_SPEC_DEPTH (1u << 11u)
#define PT_DATA_FLAG2_HAS_DEFERRED_ALPHA (1u << 12u)
/* Bits 13..14 live in eevee_pathtracing_ray_flags.h. */
#define PT_DATA_FLAG2_DIRECT_RECONSTRUCT (1u << 15u)
#define PT_DATA_FLAG2_NRD_SH (1u << 16u)
#define PT_DATA_FLAG2_DISABLE_DIFFUSE (1u << 17u)
#define PT_DATA_FLAG2_OIDN3_MODE (1u << 18u)
#define PT_DATA_FLAG2_DISABLE_SPECULAR (1u << 19u)
#define PT_DATA_FLAG2_RIGID_MV (1u << 22u)
#define PT_DATA_FLAG2_COVERAGE_REUSE (1u << 23u)
#define PT_DATA_FLAG2_NPR_RR (1u << 24u)

/* Shared REBLUR hit-distance normalization constants (keep synced with vk_nrd.cc). */
#define PT_NRD_HITDIST_A 3.0f
#define PT_NRD_HITDIST_B 0.05f
#define PT_NRD_HITDIST_C 20.0f

#define PT_VDB_FLAG_EMIT_USE_FLAME (1u << 0u)
#define PT_VDB_FLAG_EMIT_CAMERA_ONLY (1u << 1u)
#define PT_VDB_FLAG_HIDE_CAMERA (1u << 2u)
#define PT_VOL_FLAG_HIDE_CAMERA (1u << 0u)

#define PT_SHARC_CAPACITY (1u << 20u)    /* 1,048,576 slots (~80MB VRAM) */
#define PT_SHARC_KEY_EMPTY 0u
#define PT_SHARC_KEY_TOMBSTONE 0xFFFFFFFFu
#define PT_LIGHT_BVH_MAX_DEPTH 24
#define PT_REGIR_CAPACITY (1u << 12u)    /* 4,096 ReGIR 1.3 Onion cells (~0.6MB VRAM) */
#define PT_ONION_DETAIL_LAYERS 4
#define PT_ONION_COVERAGE_LAYERS 14
#define PT_ONION_BUF_FLOAT4_COUNT 76     /* 8 LayerGroups * 3 + 52 Rings * 1 */

/* Light classification flags (LightRecord::light_flags). */
#define PT_LIGHT_FLAG_SURFACE_DIFFUSE  (1u << 0u)
#define PT_LIGHT_FLAG_SURFACE_SPECULAR (1u << 1u)
#define PT_LIGHT_FLAG_VOLUME           (1u << 2u)
#define PT_LIGHT_FLAG_CASTS_SHADOW     (1u << 3u)
#define PT_LIGHT_FLAG_POINT_DEPENDENT  (1u << 4u)
#define PT_LIGHT_FLAG_UNIFORM_NODE     (1u << 5u)
#define PT_LIGHT_FLAG_HAS_CUTOFF       (1u << 6u)
#define PT_LIGHT_FLAG_AREA             (1u << 7u)
#define PT_LIGHT_FLAG_MESH             (1u << 8u)

#define PT_BVH_ROOT_INVALID 0xFFFFFFFFu
#define PT_MAX_ENUM_UNSHADOWED_LIGHTS 64u
#define PT_MAX_ENUM_SHADOWED_LIGHTS 4u

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

struct [[host_shared]] PathTracingData {
  uint2 resolution;
  uint instance_count;
  uint primitive_count;
  uint material_count;
  uint light_count;
  uint sample_index;
  uint pad0;
  float4 background;
  float4x4 prev_world_to_view;
  float4x4 prev_view_to_clip;
  float4x4 curr_world_to_view;
  float4x4 curr_view_to_clip;
  uint max_bounces;
  float clamp_direct;
  float clamp_indirect;
  uint taa_history_valid;
  float2 curr_jitter;
  float2 prev_jitter;
  float4 world_env_params; /* Enabled, strength, compact source alias table offset and length. */
  float4x4 world_to_env;
  float4 caustic_bounds_min;
  float4 caustic_bounds_max;
  uint sharc_capacity;
  uint mat_tex_count;
  uint light_bvh_node_count;
  uint sun_light_count;
  /* 解析光源（Sun/Point/Spot/Area）数量；[analytical, light_count) 为自发光三角形与 LightCluster。 */
  uint analytical_light_count;
  uint pt_pad1;
  uint pt_pad2;
  uint pt_pad3;
  uint4 neeat_params;          /* xy = tile_dims (16x16), z = tile_count, w = frame_jitter */
  float4 world_vol_scatter_g;  /* rgb = sigma_s, a = anisotropy g */
  float4 world_vol_absorb_em;  /* rgb = sigma_a, a = volume_count (as uint bits or float) */
  float4 world_vol_emission;   /* rgb = emission, a = max_world_dist */
  uint volume_count;
  float direct_scale;
  float indirect_scale;
  uint vol_pad2;
  uint4 pt_tuning;    /* x=diffuse_bounces, y=neeat_candidates, z=caustic_grid, w=volume_steps */
  float4 pt_tuning_f; /* x=sharc_scale, y=sharc_min_roughness, z=debug_view, w=0 */
  float4 world_caustic_dir;  /* xyz = dir TO HDRI hotspot, w = enabled (1/0) */
  float4 world_caustic_flux; /* rgb = directional excess irradiance (W/m^2), a = 0 */
  float4 sharc_auto_params;  /* x = auto_scene_scale, y = has_env_cdf, zw = alias table extent */
  float4 regir_center_cell;  /* xyz = world-snapped onion origin, w = cell_size */
  float4 regir_onion_factors;/* x = numLayerGroups, y = cubicRootFactor, z = linearFactor, w = samplingJitter */
  uint4 regir_counts;        /* x = onion_cell_count, y = lights_per_cell (8), z = clamp_vol_direct_bits, w = clamp_vol_indirect_bits */
  float4 vol_lpv_min_voxel;  /* xyz = LPV 世界原点(按体素对齐), w = lpv_voxel_size */
  uint4  vol_lpv_dims_count; /* xyz = LPV 分辨率 (64,64,64), w = vdb_grid_count (>0 才走 VDB 路径) */
  float4 vol_atlas_inv_size; /* xyz = 1.0 / brick_atlas_tex_dims, w = 10.0 */
  uint4  vol_lpv_params;     /* x = lpv_prop_steps, y = has_lpv (0/1), z = unbiased_ms (0/1), w = pad */
  float4 sub_sample_params;  /* x = blend_weight (1/(sub+1)), y = sub_index, z = spp_count, w = is_last_sub (1.0 on final sub-sample) */
  uint4  light_bvh_roots;    /* x=primary_ris, y=all_surface, z=mesh, w=regir (PT_BVH_ROOT_INVALID = none) */
  uint4  light_domain_counts;/* x=local_unshadowed, y=local_shadowed, z=surface_local_analytic, w=local light sample */
  float4 light_bvh_fluxes;   /* x=primary_ris_flux, y=all_surface_flux, z=mesh_flux, w=regir_flux */
  float4 camera_pos_pad;     /* xyz=true main_view.location(), w=0 */
  float4x4 froxel_winmat_finite;
  float4 froxel_depth_params; /* x=depth_near, y=depth_far, z=depth_distribution, w=is_persp(1/0) */
  float4 froxel_info;         /* x=anisotropy_g, y=emission_z_scale, z=max_dist, w=froxel_slices */
  uint4 reuse_params;         /* x = successful SHaRC train dispatches. */
};

struct [[host_shared]] PTShadowPassHeader {
  float4x4 viewinv;
  float4x4 wininv;
  int4 resolution_receiver;   /* xy = extent, z = receiver_source (0=gbuf,1=prepass,2=prepass_smooth,3=hit_receiver), w = light_count */
  float4 shadow_params;       /* x = sample_count, y = color_intensity, z = shadow_transparency, w = max_cutoff */
  uint4 options;              /* x = sample_index, y = flags (bit0=classify, bit1=overlap, bit2=use_receiver_surface_depth, bit3=has_position_fetch, bit4=has_transparent_shadows, bit5=soft_terminator, bit6=receiver_mask, bit8=layer_mask), z = instance_count, w = primitive_count */
};

struct [[host_shared]] PTShadowLightRecord {
  int4 layer_type_slot_pad;   /* x = shadow_layer, y = light_type (0=SUN, else local type), z = world_sun_slot (-1 if none), w = pad */
  uint4 link_mask_pad;        /* xy = shadow_link_mask, zw = pad */
  int4 receiver_rect;         /* xy = offset, zw = size */
  float4 dir_or_pos_radius;   /* xyz = sun dir or local pos, w = sun angle or local shadow_radius */
  float4 x_axis_size_x;       /* xyz = light x_axis, w = area_size_x */
  float4 y_axis_size_y;       /* xyz = light y_axis, w = area_size_y */
  float4 shadow_offset_infl;  /* xyz = local shadow_offset, w = influence_radius */
  float4 z_axis_spot_tan;     /* xyz = normalized light z_axis, w = spot_tan (<= 0 for non-spot) */
  float4 spot_size_inv_pad;   /* xy = spot_size_inv, z = shape_radius, w = 0 */
};

struct [[host_shared]] EnvAliasRecord {
  float prob;
  uint alias_idx;
  float pdf;
  uint subtable_offset; /* Zero for sky leaves. Source table entries store a flat texel index. */
};

struct [[host_shared]] InstanceRecord {
  float4x4 object_to_world;
  float4x4 prev_object_to_world;
  uint primitive_offset;
  uint primitive_count;
  uint material_offset;
  uint object_id;
  uint visibility_mask;
  uint flags;
  uint blocker_shadow_set; /* [0..7]=blocker_shadow_set, [8..15]=receiver_light_set, [16]=world_env_disabled */
  uint emissive_end; /* Exclusive primitive limit for the mesh light sampler. */
  uint2 emissive_excluded_light_sets;
  uint2 _pad_emissive_link; /* Hardware raycast source ID and shadow triangle attribute offset. */
};

/* Pack the normals and tangent as octahedral SNORM16x2 to keep PrimitiveRecord in two 16-byte rows.
 * Match the StructuredBuffer layout in pt_trace_core.slangh. */
struct [[host_shared]] PrimitiveRecord {
  uint normal_packed;
  float area;
  uint normal0_packed;
  uint material_id;
  uint normal1_packed;
  /* Triangle indices are non-negative ints. Bit 31 marks a negative tangent frame. */
  uint material_triangle_and_sign;
  uint normal2_packed;
  uint tangent_packed;
};

struct [[host_shared]] TriAuxRecord {
  float2 uv0;
  float2 uv1;
  float2 uv2;
};

struct [[host_shared]] CurveSegRecord {
  uint tangent_packed; /* Octahedral SNORM16x2 unit tangent */
  uint uv_packed;      /* packHalf2x16(u_start, u_end) along strand [0..1] */
  uint material_id;    /* material slot index (0 for curves) */
  uint flags_radius;   /* low 16 = half-float radius, high 16 = flags */
};

struct [[host_shared]] MaterialRecord {
  float4 base_color;     /* rgb = base color, a = alpha */
  float4 params;         /* x = roughness, y = metallic, z = transmission, w = ior */
  float4 emission;       /* rgb = emission, a = diffuse roughness or Chiang hair weight */
  float4 extra_params;   /* x = coat weight, y = coat or hair radial roughness, z = specular IOR level, w = alpha */
  float4 specular_tint;  /* rgb = specular_tint, a = anisotropic */
  float4 coat_tint;      /* rgb = coat_tint, a = coat_ior */
  float4 sheen_params;   /* rgb = sheen_tint, a = sheen_weight */
  float4 sss_params;     /* rgb = subsurface_radius * scale, a = subsurface_weight */
  float4 film_params;    /* x = thin_film_thickness_nm, y = thin_film_ior, z = sheen_roughness, w = aniso_rot */
  float4 volume_params;  /* rgb = attenuation_color, a = attenuation_distance */
  float4 tex_tint;       /* rgb = basecolor/avg(tex) 调色乘子, a = normal_strength */
  float4 tex_uv_st;      /* xy = uv scale, zw = uv offset */
  int4 tex_indices0;     /* x = basecolor, y = roughness, z = metallic, w = normal (-1 = 无) */
  int4 tex_indices1;     /* x = emission, y = alpha, z = transmission, w = 4x4bit ORM 通道索引 */
  uint flags;
  float dispersion_inv_abbe;
  float tex_uv_rot;
  float sss_anisotropy;
  uint4 surface_grid; /* Offset, samples per edge, evaluated channels, proposal luminance bits. */
  float4 ray_length_fade; /* x=from_min, y=from_max, z=to_min, w=to_max; inactive when y <= x || y <= 0. */
  float4 translucent_color; /* rgb = pure translucent branch color for Mix(Diffuse, Translucent). */
};

struct [[host_shared]] SharcSlot {
  uint key_lo;
  uint key_hi;
  uint accum_r;
  uint accum_g;
  uint accum_b;
  uint accum_samples;
  uint age;
  uint pad0;
  float4 resolved; /* rgb = 平滑输出辐射度, a = 有效样本权重 (0..64) */
  uint accum_dir_x;
  uint accum_dir_y;
  uint accum_dir_z;
  uint accum_dir_w;
  float4 guiding_vmf; /* xyz = 亮度加权方向矩 S_ema, w = 亮度总权重 W_ema */
};

struct [[host_shared]] PathTracingAux {
  /* NRD factor and SIGMA weight or RGB9E5 world diffuse. RR uses transmittance and volume emission. */
  float4 diff_factor;
  float4 spec_factor;
  float4 emission; /* w: [0, 1] camera transmittance, -1 composited foreground, 2 shadow catcher. */
  float4 psr_throughput;
};

struct [[host_shared]] LightRecord {
  float4 position_type;
  float4 direction_power;
  float4 color_radius;
  float4 spot_flags;
  float4 area_right;
  float4 area_up;
  float4 influence_shadow;
  float volume_factor;
  float fade_inverse_range;
  uint2 excluded_shadow_sets;
  uint falloff_exponent; /* Distance multiplier of Light Falloff: 0 quadratic, 1 linear, 2 constant. */
  float falloff_smooth;
  int shader_slot; /* Same encoding as LightShaderEvalData, before light culling. */
  float shader_inv_sqr_range;
  uint2 excluded_light_sets;
  uint light_flags;
  uint _pad_light_link;
};

struct [[host_shared]] LightBVHNode {
  float4 bbox_min;      /* xyz = aabb min, w = total_flux */
  float4 bbox_max;      /* xyz = aabb max, w = cos_theta_e */
  float4 cone_axis;     /* xyz = 主方向/法线, w = cos_theta_o */
  uint left_or_first;   /* 内部节点: 左子节点; 叶子: light_bvh_indices 起始 */
  uint right_or_count;  /* 内部节点: 右子节点; 叶子: 光源数 */
  uint is_leaf;
  uint pad0;
};

struct [[host_shared]] NEEATTileSlot {
  /* Discrete proposal over the eight reservoir slots with stored cell-center BVH PDFs. */
  uint4 cand_lights0;   /* 8 reservoir slot light IDs (0..3) */
  uint4 cand_lights1;   /* (4..7) */
  float4 cand_probs0;   /* Exact discrete draw PMF p_cell(slot) for slots 0..3 (sum=1 if valid, else 0) */
  float4 cand_probs1;   /* (4..7) */
  float4 cand_bvh_pdf0; /* Exact Light BVH PDF at cell center for slots 0..3 */
  float4 cand_bvh_pdf1; /* (4..7) */
};

struct [[host_shared]] VolumeRecord {
  float4x4 world_to_local;
  float4 local_min;    /* xyz = aabb min, w = anisotropy g */
  float4 local_max;    /* xyz = aabb max, w = active */
  float4 sigma_s;      /* rgb = scattering coeff */
  float4 sigma_a;      /* rgb = absorption coeff */
  float4 emission;     /* rgb = emission */
  uint4 link_pad;      /* x = receiver_light_set, y = world_env_disabled */
};

struct [[host_shared]] VolumeGridRecord {
  float4x4 world_to_grid;      /* 世界坐标 -> VDB 连续体素坐标 [0, grid_dims] */
  float4x4 grid_to_prev_world; /* 当前体素坐标(含速度回溯后) -> 上帧世界坐标 */
  float4 grid_dims_vox;        /* xyz = 体素网格尺寸, w = 世界体素尺寸 */
  uint4  ind_dims_zoff;        /* xyz = brick 网格尺寸, w = vol_indirection 中的 Z 起始偏移 */
  float4 scatter_g1;           /* rgb = 散射基色 * density_scale, w = 前向相位 g1 */
  float4 absorb_g2;            /* rgb = 吸收基色 * density_scale, w = 后向相位 g2 */
  float4 emission_bb;          /* rgb = 直接发射色 * emission_strength, w = blackbody_intensity */
  float4 bb_tint_temp;         /* rgb = blackbody_tint, w = temp_scale_kelvin */
  float4 phase_soot;           /* x = dual_lobe_blend, y = flame_opacity, z = soot_absorb_scale, w = vel_scale */
  uint4 link_pad;              /* x = receiver_light_set, y = world_env_disabled, z = flags (PT_VDB_FLAG_*), w = pad */
};

struct [[host_shared]] RestirGIReservoir {
  float4 x1_dist; /* xyz = bounce-1 hit pos (or sky dir), w = dist (>0), -2 (sky), <=0 invalid */
  float4 rad_w;   /* xyz = unmodulated bounce-1 incoming radiance, w = unbiased reservoir weight W */
  float4 x0_vz;   /* xyz = primary hit pos, w = abs(viewz) */
  uint4 meta;     /* x = pack(n0), y = pack(n1), z = floatBitsToUint(M), w = pack(vol_tr) */
};

struct [[host_shared]] PrimarySurfaceRecord {
  float4 disocc_age_flags_pad; /* x=prev_disoccluded, y=hist_age, z=npr_pixel_flags, w=0 */
  float4 sss_params;           /* SSS radius and weight, or strand tangent and -roughness. */
  float4 npr_direct_inst;      /* rgb=NPR direct or camera background, a=snapped_inst_id (or -1) */
  int4 src_px_prim_pad;        /* xy=raster texel, z=snapped primitive or -1, w=sky 0, surface 1, glass 2 */
};

/* ReSTIR PT Enhanced (48B AOS Reservoir, Novum 44B 布局 + 16B 对齐尾槽) */
#define RPTE_SHIFT_IS_NEE            (1u << 0u)
#define RPTE_SHIFT_IS_ENV            (1u << 1u)
#define RPTE_SHIFT_K_LESS_D_MINUS_1  (1u << 2u)
#define RPTE_SHIFT_K_IS_D            (1u << 3u)
#define RPTE_SHIFT_KREL_MASK         (RPTE_SHIFT_K_IS_D | RPTE_SHIFT_K_LESS_D_MINUS_1)
#define RPTE_RC_IDX_UNFOUND          0u
#define RPTE_RC_IDX_FULL_REPLAY      0xFFu
#define RPTE_RC_IDX_DIR_COPY         0xFEu

struct [[host_shared]] PtRestirReservoir {
  uint4 desc_geo;  /* x = rc_inst_id, y = rc_prim_idx, z = packUnorm16(bary), w = packOct(rc_wi) */
  uint4 desc_misc; /* x = rgb9e5(rc_rad), y = pathFlags(M|len|rcIdx|type_4b|x1_spec_1b), z = jac_denom, w = nee_pdf */
  uint4 x1_pos_n;  /* xyz = floatBitsToUint(x_1 world pos), w = packOct(n_1) */
  uint4 tail;      /* x = asuint(W), y = rgb9e5(F), z = init_seed, w = stagnant_age:8 | prim_mid:24 */
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
