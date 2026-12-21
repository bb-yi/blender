/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 */

#include <climits>
#include <variant>

#include "BLI_string.hh"
#include "BLI_task_c.hh"

#include "GPU_attribute_convert.hh"

#include "BKE_attribute.hh"
#include "BKE_editmesh.hh"
#include "BKE_editmesh_tangent.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_tangent.hh"

#include "DRW_render.hh"
#include "extract_mesh.hh"

#include "draw_subdivision.hh"

namespace blender::draw {

static Array<Array<float4>> mesh_uv_tangents(const Mesh &mesh,
                                             Span<bool> sharp_faces,
                                             Span<float3> face_normals,
                                             Span<float3> corner_normals,
                                             Span<StringRef> uv_names)
{
  Array<VArraySpan<float2>> uv_maps(uv_names.size());
  Array<Span<float2>> uv_map_spans(uv_names.size());
  const bke::AttributeAccessor attributes = mesh.attributes();
  for (const int i : uv_names.index_range()) {
    uv_maps[i] = *attributes.lookup<float2>(uv_names[i], bke::AttrDomain::Corner);
    uv_map_spans[i] = uv_maps[i];
  }
  return bke::mesh::calc_uv_tangents(mesh.vert_positions(),
                                     mesh.faces(),
                                     mesh.corner_verts(),
                                     mesh.corner_tris(),
                                     mesh.corner_tri_faces(),
                                     sharp_faces,
                                     mesh.vert_normals(),
                                     face_normals,
                                     corner_normals,
                                     uv_map_spans);
}

template<typename T>
static void pack_tangents(MutableSpan<T> output, Span<Array<float4>> tangents)
{
  int64_t index = 0;
  for (const Array<float4> &layer : tangents) {
    for (const float4 &tangent : layer) {
      T packed = gpu::convert_normal<T>(float3(tangent));
      if constexpr (std::is_same_v<T, short4>) {
        packed.w = tangent.w > 0.0f ? SHRT_MAX : SHRT_MIN;
      }
      else {
        packed.w = tangent.w > 0.0f ? 1 : -2;
      }
      output[index++] = packed;
    }
  }
  BLI_assert(index == output.size());
}

static Array<Array<float4>> extract_tan_init_common(const MeshRenderData &mr,
                                                    const MeshBatchCache &cache,
                                                    GPUVertFormat *format,
                                                    gpu::VertAttrType gpu_attr_type,
                                                    TaskGraph *task_graph = nullptr,
                                                    gpu::VertBufPtr *deferred_vbo = nullptr)
{
  GPU_vertformat_deinterleave(format);

  VectorSet<std::string> tan_layers = cache.cd_used.tan;
  bool use_orco_tan = cache.cd_used.tan_orco;

  const StringRef active_name = mr.mesh->active_uv_map_name();
  const StringRef default_name = mr.mesh->default_uv_map_name();

  /* FIXME(#91838): This is to avoid a crash when orco tangent was requested but there are valid
   * uv layers. It would be better to fix the root cause. */
  if (tan_layers.is_empty() && use_orco_tan && !default_name.is_empty()) {
    tan_layers.add(default_name);
    use_orco_tan = false;
  }

  if (use_orco_tan) {
    Array<float4> tangents;
    if (mr.extract_type == MeshExtractType::BMesh) {
      Array<float3> positions = BM_mesh_vert_coords_alloc(mr.bm);
      BKE_mesh_orco_verts_transform(const_cast<Mesh *>(mr.mesh), positions, false);
      tangents = BKE_editmesh_orco_tangents_calc(
          mr.bm, mr.edit_bmesh->looptris, mr.bm_face_normals, mr.bm_loop_normals, positions);
    }
    else {
      Span<float3> orco;
      Array<float3> orco_allocated;
      if (const float3 *orco_ptr = static_cast<const float3 *>(
              CustomData_get_layer(&mr.mesh->vert_data, CD_ORCO)))
      {
        orco = Span(orco_ptr, mr.verts_num);
      }
      else {
        orco_allocated = mr.vert_positions;
        /* TODO: This is not thread-safe. Draw extraction should not modify the mesh. */
        BKE_mesh_orco_verts_transform(const_cast<Mesh *>(mr.mesh), orco_allocated, false);
        orco = orco_allocated;
      }
      tangents = bke::mesh::calc_orco_tangents(mr.vert_positions,
                                               mr.faces,
                                               mr.corner_verts,
                                               mr.mesh->corner_tris(),
                                               mr.mesh->corner_tri_faces(),
                                               mr.sharp_faces,
                                               mr.mesh->vert_normals(),
                                               mr.face_normals,
                                               mr.corner_normals,
                                               orco);
    }

    char attr_name[32], attr_safe_name[GPU_MAX_SAFE_ATTR_NAME];
    GPU_vertformat_safe_attr_name("orco", attr_safe_name, GPU_MAX_SAFE_ATTR_NAME);
    SNPRINTF(attr_name, "t%s", attr_safe_name);
    GPU_vertformat_attr_add(format, attr_name, gpu_attr_type);
    GPU_vertformat_alias_add(format, "t");
    GPU_vertformat_alias_add(format, "at");

    return {std::move(tangents)};
  }

  Vector<StringRef> uv_names;
  for (const StringRef name : tan_layers.as_span().take_front(MAX_MTFACE)) {
    if (tan_layers.contains(name)) {
      char attr_name[32], attr_safe_name[GPU_MAX_SAFE_ATTR_NAME];
      GPU_vertformat_safe_attr_name(name, attr_safe_name, GPU_MAX_SAFE_ATTR_NAME);
      /* Tangent layer name. */
      SNPRINTF(attr_name, "t%s", attr_safe_name);
      GPU_vertformat_attr_add(format, attr_name, gpu_attr_type);
      /* Active render layer name. */
      if (name == default_name) {
        GPU_vertformat_alias_add(format, "t");
      }
      /* Active display layer name. */
      if (name == active_name) {
        GPU_vertformat_alias_add(format, "at");
      }

      uv_names.append(name);
    }
  }

  if (uv_names.is_empty()) {
    GPU_vertformat_attr_add(format, "dummy", gpu::VertAttrType::SFLOAT_32);
    return {};
  }

  Array<Array<float4>> results;
  if (mr.extract_type == MeshExtractType::BMesh) {
    results = BKE_editmesh_uv_tangents_calc(
        mr.bm, mr.edit_bmesh->looptris, mr.bm_face_normals, mr.bm_loop_normals, uv_names);
  }
  else {
    /* Only retain the final packed result until the draw thread can publish it. Each worker
     * releases its temporary float layers as soon as the tangent calculation finishes. */
    const bool use_hq = gpu_attr_type == gpu::VertAttrType::SNORM_16_16_16_16;
    const size_t result_count = size_t(mr.corners_num) * uv_names.size();
    const size_t result_bytes = result_count * (use_hq ? sizeof(short4) : sizeof(int1010102_norm));
    if (task_graph && mr.corners_num >= 2048 &&
        DRWContext::get_active().reserve_deferred_tangent_result(result_bytes))
    {
      struct Job {
        const Mesh &mesh;
        Span<float3> face_normals;
        Span<float3> corner_normals;
        Vector<std::string> uv_names;
        std::variant<Array<short4>, Array<int1010102_norm>> packed;
        gpu::VertBuf *output;
        bool use_hq;
      };
      deferred_vbo->reset(GPU_vertbuf_create_with_format(*format));
      gpu::VertBuf *output = deferred_vbo->get();
      GPU_vertbuf_data_alloc(*output, mr.corners_num);
      auto *job = new Job{*mr.mesh,
                          mr.face_normals,
                          mr.corner_normals,
                          {},
                          {},
                          output,
                          use_hq};
      for (const StringRef name : uv_names) {
        job->uv_names.append(std::string(name));
      }
      GPU_vertbuf_handle_ref_add(output);
      TaskNode *task = BLI_task_graph_node_create(
          task_graph,
          [](void *data) {
            Job &job = *static_cast<Job *>(data);
            Vector<StringRef> names;
            for (const std::string &name : job.uv_names) {
              names.append(name);
            }
            const VArraySpan<bool> sharp_faces = *job.mesh.attributes().lookup<bool>(
                "sharp_face", bke::AttrDomain::Face);
            const Array<Array<float4>> tangents = mesh_uv_tangents(
                job.mesh, sharp_faces, job.face_normals, job.corner_normals, names);
            const int64_t count = int64_t(job.mesh.corners_num) * names.size();
            if (job.use_hq) {
              pack_tangents(job.packed.emplace<Array<short4>>(count).as_mutable_span(), tangents);
            }
            else {
              pack_tangents(job.packed.emplace<Array<int1010102_norm>>(count).as_mutable_span(),
                            tangents);
            }
          },
          job,
          [](void *data) {
            Job *job = static_cast<Job *>(data);
            /* Publish on the draw thread after joining. A later request for the same mesh may
             * have cleared this VBO while the CPU job ran. */
            if (job->output->flag != GPU_VERTBUF_INVALID) {
              std::visit(
                  [&]<typename T>(const Array<T> &packed) {
                    job->output->data<T>().copy_from(packed);
                  },
                  job->packed);
            }
            GPU_vertbuf_handle_ref_remove(job->output);
            delete job;
          });
      BLI_task_graph_node_push_work(task);
      return {};
    }
    results = mesh_uv_tangents(
        *mr.mesh, mr.sharp_faces, mr.face_normals, mr.corner_normals, uv_names);
  }

  if (format->attr_len == 0) {
    GPU_vertformat_attr_add(format, "dummy", gpu::VertAttrType::SFLOAT_32);
  }

  return results;
}

gpu::VertBufPtr extract_tangents(const MeshRenderData &mr,
                                 const MeshBatchCache &cache,
                                 const bool use_hq,
                                 TaskGraph *task_graph)
{
  const gpu::VertAttrType attr_type = use_hq ? gpu::VertAttrType::SNORM_16_16_16_16 :
                                               gpu::VertAttrType::SNORM_10_10_10_2;
  GPUVertFormat format = {};
  gpu::VertBufPtr vbo;
  const Array<Array<float4>> tangents = extract_tan_init_common(
      mr, cache, &format, attr_type, task_graph, &vbo);
  if (!vbo) {
    vbo.reset(GPU_vertbuf_create_with_format(format));
    GPU_vertbuf_data_alloc(*vbo, mr.corners_num);
    if (use_hq) {
      pack_tangents(vbo->data<short4>(), tangents);
    }
    else {
      pack_tangents(vbo->data<int1010102_norm>(), tangents);
    }
  }
  return vbo;
}

static const GPUVertFormat &get_coarse_tan_format()
{
  static GPUVertFormat format = GPU_vertformat_from_attribute(
      "tan", gpu::VertAttrType::SFLOAT_32_32_32_32);
  return format;
}

gpu::VertBufPtr extract_tangents_subdiv(const MeshRenderData &mr,
                                        const DRWSubdivCache &subdiv_cache,
                                        const MeshBatchCache &cache)
{
  gpu::VertAttrType gpu_attr_type = gpu::VertAttrType::SFLOAT_32_32_32_32;
  GPUVertFormat format = {0};
  const Array<Array<float4>> tangents = extract_tan_init_common(mr, cache, &format, gpu_attr_type);

  gpu::VertBufPtr vbo = gpu::VertBufPtr(
      GPU_vertbuf_create_on_device(format, subdiv_cache.num_subdiv_loops));

  gpu::VertBuf *coarse_vbo = GPU_vertbuf_calloc();
  /* Dynamic as we upload and interpolate layers one at a time. */
  GPU_vertbuf_init_with_format_ex(*coarse_vbo, get_coarse_tan_format(), GPU_USAGE_DYNAMIC);
  GPU_vertbuf_data_alloc(*coarse_vbo, mr.corners_num);

  /* Index of the tangent layer in the compact buffer. Used layers are stored in a single buffer.
   */
  int pack_layer_index = 0;
  for (const int i : tangents.index_range()) {
    float4 *tan_data = coarse_vbo->data<float4>().data();
    const Span<float4> values = tangents[i];
    for (int corner = 0; corner < mr.corners_num; corner++) {
      *tan_data = values[corner];
      (*tan_data)[3] = (values[corner][3] > 0.0f) ? 1.0f : -1.0f;
      tan_data++;
    }

    /* Ensure data is uploaded properly. */
    GPU_vertbuf_tag_dirty(coarse_vbo);
    /* Include stride in offset. */
    const int dst_offset = int(subdiv_cache.num_subdiv_loops) * 4 * pack_layer_index++;
    draw_subdiv_interp_custom_data(subdiv_cache, *coarse_vbo, *vbo, GPU_COMP_F32, 4, dst_offset);
  }

  GPU_vertbuf_discard(coarse_vbo);
  return vbo;
}

}  // namespace blender::draw
