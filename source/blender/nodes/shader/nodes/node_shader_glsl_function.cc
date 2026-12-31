/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

 /** \file
  * \ingroup shdnodes
  */

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <sstream>

#include "node_exec.hh"
#include "node_shader_glsl_interface.hh"
#include "node_shader_glsl_image_handle.hh"
#include "node_shader_util.hh"
#include "NOD_shader_numeric.hh"

#include "BLO_read_write.hh"

#include "BKE_image.hh"
#include "BKE_image_gpu.hh"
#include "BKE_idtype.hh"
#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_main_invariants.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_text.h"

#include "DNA_material_types.h"
#include "DNA_text_types.h"

#include "BLI_fileops.hh"
#include "BLI_ghash.hh"
#include "BLI_hash.hh"
#include "BLI_map.hh"
#include "BLI_memory_utils.hh"
#include "BLI_path_utils.hh"
#include "BLI_set.hh"
#include "BLI_string.hh"
#include "BLI_string_utf8.hh"
#include "CLG_log.h"

#include "GPU_capabilities.hh"
#include "GPU_context.hh"
#include "GPU_material_profile.hh"
#include "GPU_shader.hh"

#include "IMB_imbuf_types.hh"

#include "MEM_guardedalloc.h"

#include "intern/gpu_node_graph.hh"
#include "intern/gpu_shader_create_info.hh"

#include "NOD_sync_sockets.hh"
#include "NOD_geometry_nodes_closure_signature.hh"
#include "NOD_shader.h"
#include "NOD_shader_glsl_bundle.hh"
#include "NOD_geometry_nodes_bundle_signature.hh"
#include "../../geometry/include/NOD_geo_bundle.hh"
#include "NOD_node_declaration.hh"
#include "NOD_socket.hh"
#include "NOD_trace_values.hh"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "BKE_context.hh"
#include "BKE_main.hh"

#include "DNA_space_types.h"

#include "UI_interface_c.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender
{

  namespace nodes::node_shader_glsl_function_cc
  {

    NODE_STORAGE_FUNCS(NodeShaderGLSLFunction)

    static CLG_LogRef LOG = { "node.shader.glsl_function" };
    static thread_local Set<std::string> active_closure_helper_keys;
    static thread_local Vector<const bNode*> active_closure_helper_nodes;

    static void copy_glsl_define_value(NodeShaderGLSLDefineValue& dst,
      const NodeShaderGLSLDefineValue& src)
    {
      STRNCPY(dst.name, src.name);
      dst.type = src.type;
      dst.value = src.value;
    }

    static const char* glsl_function_material_name(GPUMaterial* mat)
    {
      if (mat == nullptr)
      {
        return "<unknown>";
      }
      if (Material* material = GPU_material_get_material(mat))
      {
        return material->id.name + 2;
      }
      const char* gpu_material_name = GPU_material_get_name(mat);
      return gpu_material_name != nullptr ? gpu_material_name : "<unknown>";
    }

    static void node_storage_free(bNode* node)
    {
      NodeShaderGLSLFunction* storage = static_cast<NodeShaderGLSLFunction*>(node->storage);
      if (storage == nullptr)
      {
        return;
      }
      for (bNodeSocket* socket : node->input_sockets())
      {
        RNA_node_socket_glsl_int_choices_unregister(socket);
      }
      MEM_SAFE_DELETE(storage->packed_source);
      MEM_SAFE_DELETE(storage->edit_source);
      RNA_shader_node_glsl_define_value_choices_unregister(storage->define_values,
                                                           storage->define_values_num);
      MEM_SAFE_DELETE(storage->define_values);
      MEM_delete(storage);
      node->storage = nullptr;
    }

    static void node_storage_copy(bNodeTree* /*dst_ntree*/, bNode* dest_node, const bNode* src_node)
    {
      const NodeShaderGLSLFunction* src_storage = static_cast<const NodeShaderGLSLFunction*>(
        src_node->storage);
      if (src_storage == nullptr)
      {
        dest_node->storage = nullptr;
        return;
      }

      NodeShaderGLSLFunction* dst_storage = MEM_dupalloc(src_storage);
      dst_storage->define_values = nullptr;
      if (src_storage->packed_source != nullptr)
      {
        dst_storage->packed_source = BLI_strdup(src_storage->packed_source);
      }
      if (src_storage->edit_source != nullptr)
      {
        dst_storage->edit_source = BLI_strdup(src_storage->edit_source);
      }
      if (src_storage->define_values != nullptr && src_storage->define_values_num > 0)
      {
        dst_storage->define_values = MEM_new_array<NodeShaderGLSLDefineValue>(
          src_storage->define_values_num, __func__);
        for (int i = 0; i < src_storage->define_values_num; i++)
        {
          copy_glsl_define_value(dst_storage->define_values[i], src_storage->define_values[i]);
        }
      }
      else
      {
        dst_storage->define_values_num = 0;
      }
      dest_node->storage = dst_storage;
    }

    static void node_storage_blend_write(const bNodeTree& /*tree*/,
                                         const bNode& node,
                                         BlendWriter& writer)
    {
      const NodeShaderGLSLFunction& storage = node_storage(node);
      writer.write_string(storage.packed_source);
      writer.write_string(storage.edit_source);
      writer.write_struct_array(storage.define_values_num, storage.define_values);
    }

    static std::string make_split_vec4_w_socket_identifier(const StringRef identifier);

    static bool uses_matrix_columns(const bNode &node)
    {
      return (node_storage(node).flags & SHD_GLSL_FUNCTION_MATRIX_COLUMNS) != 0;
    }

    static void node_storage_blend_read(bNodeTree& /*tree*/,
                                        bNode& node,
                                        BlendDataReader& reader)
    {
      static constexpr int legacy_text_edit_baseline_flag = 1 << 2;
      NodeShaderGLSLFunction& storage = node_storage(node);
      /* Early builds saved the unused Native setting with a split interface. The socket types
       * and labels are already available here, before the first declaration refresh. */
      for (const auto *sockets : {&node.inputs, &node.outputs}) {
        for (const bNodeSocket &socket : *sockets) {
          const StringRef identifier(socket.identifier);
          if ((identifier.endswith("_c0") || identifier.endswith("_c1") ||
               identifier.endswith("_c2") || identifier.endswith("_c3")) &&
              (STREQ(socket.idname, "NodeSocketVector") || STREQ(socket.idname, "NodeSocketVector2D")))
          {
            storage.flags |= SHD_GLSL_FUNCTION_MATRIX_COLUMNS;
            continue;
          }
          const bNodeSocket *w = socket.next;
          if (storage.interface_mode == SHD_GLSL_FUNCTION_INTERFACE_NATIVE && w &&
              STREQ(socket.idname, "NodeSocketVector") && STREQ(w->idname, "NodeSocketFloat") &&
              StringRef(w->identifier) == make_split_vec4_w_socket_identifier(identifier) &&
              StringRef(w->name) == std::string(socket.name) + " W")
          {
            storage.interface_mode = SHD_GLSL_FUNCTION_INTERFACE_LEGACY;
          }
        }
      }
      BLO_read_string(&reader, &storage.packed_source);
      BLO_read_string(&reader, &storage.edit_source);
      if ((storage.flags & SHD_GLSL_FUNCTION_EDIT_FUNCTION) != 0)
      {
        STRNCPY(storage.function_name, storage.edit_function_name);
      }
      storage.flags &= ~SHD_GLSL_FUNCTION_EDIT_FUNCTION;
      storage.edit_function_name[0] = '\0';
      storage.edit_source_session_uid = 0;
      storage.edit_source_hash = 0;
      if ((storage.flags & legacy_text_edit_baseline_flag) != 0)
      {
        MEM_SAFE_DELETE(storage.edit_source);
        storage.flags &= ~legacy_text_edit_baseline_flag;
      }
      BLO_read_array_and_validate_size(&reader,
                                       &storage.define_values,
                                       &storage.define_values_num);
      if (storage.define_values_num <= 0)
      {
        storage.define_values_num = 0;
        storage.define_values = nullptr;
      }
    }

    enum class GLSLBoundaryType {
      Unsupported = 0,
      Float,
      Int,
      UInt,
      Bool,
      Vec2,
      Vec3,
      Vec4,
      IVec2,
      IVec3,
      IVec4,
      UVec2,
      UVec3,
      UVec4,
      BVec2,
      BVec3,
      BVec4,
      Mat2,
      Mat3,
      Mat4,
      Sample2D,
      Sample3D,
      SampleCube,
      Struct,
      Void,
    };

    struct GLSLToken
    {
      enum class Kind
      {
        Identifier,
        Punctuation,
      };

      Kind kind;
      std::string text;
      char punctuation = '\0';
      int64_t source_start = 0;
      int64_t source_end = 0;
    };

    struct GLSLFunctionParam
    {
      enum class Qualifier
      {
        In,
        Out,
        InOut,
      };

      struct IntChoiceItem
      {
        int value = 0;
        std::string label;
      };

      struct Meta
      {
        bool has_default_value = false;
        float4 default_value = float4(0.0f);
        std::optional<int> int_default_value;
        int4 int_vector_default = int4(0);
        std::optional<std::string> default_expression;
        std::optional<std::string> panel_name;
        std::optional<std::string> description;
        std::optional<std::string> label;
        bool has_min = false;
        float min_value = 0.0f;
        std::optional<int> int_min_value;
        bool has_max = false;
        float max_value = 0.0f;
        std::optional<int> int_max_value;
        bool hide_value = false;
        std::optional<PropertySubType> subtype;
        Vector<IntChoiceItem> int_choices;
        bool int_choices_show_label = false;

        bool has_any() const
        {
          return has_default_value || default_expression.has_value() || panel_name.has_value() ||
            description.has_value() || label.has_value() || has_min || has_max || hide_value ||
            subtype.has_value() || !int_choices.is_empty() || int_choices_show_label;
        }
      };

      GLSLBoundaryType type = GLSLBoundaryType::Unsupported;
      Qualifier qualifier = Qualifier::In;
      std::string type_name;
      std::string name;
      std::string identifier;
      int dimensions = 0;
      bool is_array = false;
      bool split_vec4 = false;
      std::shared_ptr<GLSLBundleField> bundle;
      int64_t type_source_start = -1;
      int64_t type_source_end = -1;
      Meta meta;
    };

    struct GLSLPanelMeta
    {
      std::string name;
      bool default_closed = true;
    };

    struct GLSLDefineMeta
    {
      std::string name;
      int type = SHD_GLSL_FUNCTION_DEFINE_BOOL;
      int default_value = 0;
      std::optional<int> min_value;
      std::optional<int> max_value;
      std::optional<std::string> label;
      std::optional<std::string> description;
      Vector<GLSLFunctionParam::IntChoiceItem> int_choices;
      bool int_choices_show_label = false;
    };

    struct GLSLDefineValueState
    {
      char name[64] = "";
      int type = SHD_GLSL_FUNCTION_DEFINE_BOOL;
      int value = 0;
    };

    struct GLSLSourceRange
    {
      int64_t start = 0;
      int64_t end = 0;
    };

    struct GLSLFunctionDefinition
    {
      std::string name;
      std::string return_type_name;
      GLSLBoundaryType return_type = GLSLBoundaryType::Unsupported;
      bool native_vectors = false;
      bool matrix_columns = false;

      bool split_return() const
      {
        return !native_vectors && return_type == GLSLBoundaryType::Vec4;
      }

      void set_interface(const bool native)
      {
        native_vectors = native;
        for (GLSLFunctionParam &param : params) {
          param.split_vec4 = !native && param.type == GLSLBoundaryType::Vec4;
        }
      }

      GLSLFunctionParam::Meta return_meta;
      std::shared_ptr<GLSLBundleField> return_bundle;
      Vector<GLSLFunctionParam> params;
      Vector<GLSLPanelMeta> panels;
      int body_token_start = -1;
      int body_token_end = -1;
      int64_t body_source_start = -1;
      int64_t body_source_end = -1;
    };

    struct GLSLClosureCallback
    {
      GLSLFunctionDefinition function;
      std::optional<std::string> label;
      std::optional<std::string> description;
    };

    /* Immutable, source-only analysis. No node, socket, evaluated ID or GPU resource pointers.
     * Node-specific validation, identifiers and generated sources stay in GLSLParseResult. */
    struct GLSLSourceAnalysis
    {
      bool ok = false;
      bool uses_geometry_access = false;
      bool uses_lightprobe_access = false;
      bool uses_eevee_light_access = false;
      bool uses_matrix_access = false;
      bool shadow_independent = false;
      bool defines_parsed = false;
      bool defines_panel_default_closed = false;
      bool all_functions_valid = false;
      std::string error;
      std::string source;
      std::string source_hash_hex;
      std::string all_functions_error;
      Vector<GLSLToken> tokens;
      Vector<GLSLFunctionDefinition> all_functions;
      Vector<std::string> function_names;
      Vector<std::string> global_names;
      Vector<std::string> light_parameter_names;
      Vector<GLSLDefineMeta> defines;
      Vector<GLSLClosureCallback> closure_callbacks;
      GLSLFunctionDefinition function;
      int signature_hash = 0;
      int meta_hash = 0;
      int define_hash = 0;
    };

    static const std::shared_ptr<const GLSLSourceAnalysis> &empty_glsl_source_analysis()
    {
      static const auto empty = std::make_shared<const GLSLSourceAnalysis>();
      return empty;
    }

    struct GLSLParseResult
    {
      std::shared_ptr<const GLSLSourceAnalysis> analysis = empty_glsl_source_analysis();
      bool ok = false;
      bool keep_existing_sockets = false;
      std::string error;
      std::string source_filename;
      std::string source_prefix;
      std::string wrapper_filename;
      std::string wrapper_name;
    };

    struct GLSLSample2DUsage
    {
      int texture_calls = 0;
      bool uses_texture_bias = false;
      bool uses_texture_lod = false;
      bool uses_texture_grad = false;
      bool uses_texture_size = false;
      bool uses_texel_fetch = false;
      bool uses_texture_gather = false;
    };

    enum class GLSLSamplerSourceKind : uint8_t
    {
      None = 0,
      FallbackWhite,
      ImageToClosure,
      ImageHandle,
      ClosureOutput,
      GLSLFunction,
      GroupInput,
      Deferred,
      Unsupported,
    };

    static bool node_is_group_input(const bNode& node)
    {
      return node.is_group_input() || node.is_type("NodeGroupInput"_ustr);
    }

    struct GLSLRawParamMeta
    {
      int version = 1;
      std::optional<std::string> default_value;
      std::optional<std::string> min_value;
      std::optional<std::string> max_value;
      std::optional<std::string> hide_value;
      std::optional<std::string> subtype;
      std::optional<std::string> items;
      std::optional<std::string> show_label;
      std::optional<std::string> panel_name;
      std::optional<std::string> description;
      std::optional<std::string> label;

      bool has_any() const
      {
        return default_value.has_value() || min_value.has_value() || max_value.has_value() ||
          hide_value.has_value() || subtype.has_value() || items.has_value() ||
          show_label.has_value() || panel_name.has_value() || description.has_value() ||
          label.has_value();
      }

      bool has_sampler_unsupported_meta() const
      {
        return default_value.has_value() || min_value.has_value() || max_value.has_value() ||
          hide_value.has_value() || subtype.has_value() || items.has_value() ||
          show_label.has_value();
      }

      bool has_only_output_supported_meta(const GLSLBoundaryType type) const
      {
        const bool color = type == GLSLBoundaryType::Vec4 && subtype == "color";
        return (label.has_value() || color) && !default_value.has_value() && !min_value.has_value() &&
          !max_value.has_value() && !hide_value.has_value() && (!subtype.has_value() || color) &&
          !items.has_value() && !show_label.has_value() && !panel_name.has_value() &&
          !description.has_value();
      }
    };

    struct GLSLRawClosureMeta
    {
      std::optional<std::string> label;
      std::optional<std::string> description;
      Map<std::string, GLSLRawParamMeta> items;
    };

    struct GLSLClosureSampleHelper
    {
      std::string param_name;
      std::string helper_name;
      std::string uv_global_name;
      std::string sub_function_name;
      GPUType coordinate_type = GPU_VEC2;
      GPUType return_type = GPU_VEC4;
      bool is_fallback_white = false;
    };

    struct GLSLClosureCallbackHelper
    {
      std::string function_name;
      std::string sub_function_name;
      Vector<GPUType> input_types;
      Vector<GPUType> output_types;
    };

    struct GLSLTokenRange
    {
      int start = -1;
      int end = -1;
    };

    struct GLSLClosureSamplerDowngradeInfo
    {
      Set<std::string> root_param_names;
      bool uses_texture_bias = false;
      bool uses_texture_lod = false;
      bool uses_texture_grad = false;
      bool uses_texture_size = false;
      bool uses_texel_fetch = false;
      bool uses_texture_gather = false;
    };

    struct GLSLClosureFunctionBindings
    {
      std::string function_name;
      Map<std::string, std::string> bindings;
    };

    static constexpr const char* result_socket_identifier = "Result";
    static constexpr int closure_output_virtual_texture_size = 1024;
    static constexpr const char* glsl_light_access_helper_filename =
      "gpu_shader_material_glsl_light_access.glsl";
    static constexpr const char* glsl_light_probe_color_helper_filename =
      "gpu_shader_material_light_probe_color.glsl";

    static Vector<GLSLToken> tokenize_glsl_source(const StringRef source,
                                                bool include_preprocessor = false);
    static const bNodeSocket* find_node_input_socket_by_identifier(const bNode& node,
      const StringRef identifier);
    static bNodeSocket* find_node_input_socket_by_identifier(bNode& node, const StringRef identifier);
    static const bNodeSocket* find_closure_output_socket_by_name(const bNode& node, const StringRef name);
    static bool closure_output_has_required_sampler_signature(const bNode& closure_output_node,
      GLSLBoundaryType sampler_type,
      std::string& r_error);
    static bool glsl_param_has_input_socket(const GLSLFunctionParam& param);
    static ClosureSignature build_glsl_closure_signature(const GLSLClosureCallback& callback);
    static Vector<std::string> find_top_level_glsl_function_names(const Vector<GLSLToken>& tokens);
    static bool validate_top_level_glsl_declarations(const Vector<GLSLToken>& tokens,
      std::string& r_error);
    static Vector<std::string> find_top_level_glsl_global_names(
      const Vector<GLSLToken>& tokens, const Span<std::string> function_names);
    static bool glsl_source_uses_geometry_access(const Vector<GLSLToken>& tokens);
    static bool glsl_source_uses_lightprobe_access(const Vector<GLSLToken>& tokens);
    static bool glsl_source_uses_eevee_light_access(const Vector<GLSLToken>& tokens);
    static bool glsl_source_uses_matrix_access(const Vector<GLSLToken>& tokens);
    static bool glsl_function_meta_uses_geometry_access(const GLSLFunctionDefinition& function);
    static bool glsl_function_meta_uses_lightprobe_access(const GLSLFunctionDefinition& function);
    static bool glsl_function_meta_uses_eevee_light_access(const GLSLFunctionDefinition& function);
    static bool glsl_function_meta_uses_matrix_access(const GLSLFunctionDefinition& function);
    static bool find_glsl_function_definition(const Vector<GLSLToken>& tokens,
      const StringRef function_name,
      GLSLFunctionDefinition& r_function,
      std::string& r_error);
    static bool is_sampler_sampling_function_name(const StringRef name);
    static GPUType gpu_node_link_output_type(const GPUNodeLink& link);

    static bool is_identifier_start(const char c)
    {
      return std::isalpha(uchar(c)) || c == '_';
    }

    static bool is_identifier_continue(const char c)
    {
      return std::isalnum(uchar(c)) || c == '_';
    }

    static GLSLBoundaryType glsl_boundary_type_from_name(const StringRef type_name)
    {
      if (type_name == "float")
      {
        return GLSLBoundaryType::Float;
      }
      if (type_name == "int")
      {
        return GLSLBoundaryType::Int;
      }
      if (type_name == "uint")
      {
        return GLSLBoundaryType::UInt;
      }
      if (type_name == "bool")
      {
        return GLSLBoundaryType::Bool;
      }
      if (type_name == "vec2")
      {
        return GLSLBoundaryType::Vec2;
      }
      if (type_name == "vec3")
      {
        return GLSLBoundaryType::Vec3;
      }
      if (type_name == "vec4")
      {
        return GLSLBoundaryType::Vec4;
      }
      if (type_name == "ivec2") return GLSLBoundaryType::IVec2;
      if (type_name == "ivec3") return GLSLBoundaryType::IVec3;
      if (type_name == "ivec4") return GLSLBoundaryType::IVec4;
      if (type_name == "uvec2") return GLSLBoundaryType::UVec2;
      if (type_name == "uvec3") return GLSLBoundaryType::UVec3;
      if (type_name == "uvec4") return GLSLBoundaryType::UVec4;
      if (type_name == "bvec2") return GLSLBoundaryType::BVec2;
      if (type_name == "bvec3") return GLSLBoundaryType::BVec3;
      if (type_name == "bvec4") return GLSLBoundaryType::BVec4;
      if (type_name == "mat2")
      {
        return GLSLBoundaryType::Mat2;
      }
      if (type_name == "mat3")
      {
        return GLSLBoundaryType::Mat3;
      }
      if (type_name == "mat4")
      {
        return GLSLBoundaryType::Mat4;
      }
      if (type_name == "sampler2D")
      {
        return GLSLBoundaryType::Sample2D;
      }
      if (type_name == "samplerCube") {
        return GLSLBoundaryType::SampleCube;
      }
      if (type_name == "sampler3D")
      {
        return GLSLBoundaryType::Sample3D;
      }
      if (type_name == "void")
      {
        return GLSLBoundaryType::Void;
      }
      return GLSLBoundaryType::Unsupported;
    }

    static int glsl_boundary_dimensions(const GLSLBoundaryType type)
    {
      switch (type)
      {
      case GLSLBoundaryType::Vec2:
        return 2;
      case GLSLBoundaryType::Vec3:
        return 3;
      case GLSLBoundaryType::Vec4:
        return 4;
      case GLSLBoundaryType::IVec2:
      case GLSLBoundaryType::UVec2:
      case GLSLBoundaryType::BVec2:
        return 2;
      case GLSLBoundaryType::IVec3:
      case GLSLBoundaryType::UVec3:
      case GLSLBoundaryType::BVec3:
        return 3;
      case GLSLBoundaryType::IVec4:
      case GLSLBoundaryType::UVec4:
      case GLSLBoundaryType::BVec4:
        return 4;
      default:
        return 0;
      }
    }

    static bool glsl_boundary_type_is_matrix(const GLSLBoundaryType type)
    {
      return ELEM(type, GLSLBoundaryType::Mat2, GLSLBoundaryType::Mat3, GLSLBoundaryType::Mat4);
    }

    static int glsl_matrix_columns(const GLSLBoundaryType type)
    {
      switch (type)
      {
      case GLSLBoundaryType::Mat2:
        return 2;
      case GLSLBoundaryType::Mat3:
        return 3;
      case GLSLBoundaryType::Mat4:
        return 4;
      default:
        return 0;
      }
    }

    static bool glsl_boundary_type_is_sampler(const GLSLBoundaryType type)
    {
      return ELEM(type,
                  GLSLBoundaryType::Sample2D,
                  GLSLBoundaryType::Sample3D,
                  GLSLBoundaryType::SampleCube);
    }

    static bool glsl_boundary_type_is_integer_vector(const GLSLBoundaryType type)
    {
      return ELEM(type,
                  GLSLBoundaryType::IVec2,
                  GLSLBoundaryType::IVec3,
                  GLSLBoundaryType::IVec4,
                  GLSLBoundaryType::UVec2,
                  GLSLBoundaryType::UVec3,
                  GLSLBoundaryType::UVec4,
                  GLSLBoundaryType::BVec2,
                  GLSLBoundaryType::BVec3,
                  GLSLBoundaryType::BVec4);
    }

    static bool glsl_boundary_type_is_unsigned_integer_vector(const GLSLBoundaryType type)
    {
      return ELEM(type,
                  GLSLBoundaryType::UVec2,
                  GLSLBoundaryType::UVec3,
                  GLSLBoundaryType::UVec4);
    }

    static bool glsl_boundary_type_is_boolean_vector(const GLSLBoundaryType type)
    {
      return ELEM(type,
                  GLSLBoundaryType::BVec2,
                  GLSLBoundaryType::BVec3,
                  GLSLBoundaryType::BVec4);
    }

    /* GLSL boolean vectors use 32-bit integer lanes at the material boundary. */
    static StringRefNull glsl_boolean_vector_transport_type(const GLSLBoundaryType type)
    {
      switch (type) {
        case GLSLBoundaryType::BVec2:
          return "ivec2";
        case GLSLBoundaryType::BVec3:
          return "ivec3";
        case GLSLBoundaryType::BVec4:
          return "ivec4";
        default:
          BLI_assert_unreachable();
          return "";
      }
    }

    static bool glsl_boundary_type_is_sample2d(const GLSLBoundaryType type)
    {
      return type == GLSLBoundaryType::Sample2D;
    }

    static bool glsl_boundary_type_is_sample3d(const GLSLBoundaryType type)
    {
      return type == GLSLBoundaryType::Sample3D;
    }

    static StringRefNull sampler_type_name(const GLSLBoundaryType type)
    {
      if (type == GLSLBoundaryType::SampleCube) {
        return StringRefNull("samplerCube");
      }
      return glsl_boundary_type_is_sample3d(type) ? StringRefNull("sampler3D") :
                                                    StringRefNull("sampler2D");
    }

    static const bNodeLink* find_used_direct_link(const bNodeSocket& socket)
    {
      for (const bNodeLink* link : socket.directly_linked_links())
      {
        if (link->is_used())
        {
          return link;
        }
      }
      return nullptr;
    }

    static const bNodeLink* find_any_direct_link(const bNodeSocket& socket)
    {
      for (const bNodeLink* link : socket.directly_linked_links())
      {
        if (link->fromnode != nullptr)
        {
          return link;
        }
      }
      return nullptr;
    }

    static const bNodeSocket* find_linked_sampler_input_socket(const bNode& node,
      const GLSLFunctionParam& param)
    {
      const bNodeSocket* sample_socket = find_node_input_socket_by_identifier(node, param.identifier);
      if ((sample_socket == nullptr || !sample_socket->is_directly_linked()) && node.runtime->original)
      {
        sample_socket = find_node_input_socket_by_identifier(*node.runtime->original, param.identifier);
      }
      if (sample_socket != nullptr && sample_socket->is_directly_linked())
      {
        return sample_socket;
      }
      return nullptr;
    }

    static const bNodeSocket* find_glsl_function_input_socket(const bNode& node,
      const GLSLFunctionParam& param)
    {
      const bNodeSocket* socket = find_node_input_socket_by_identifier(node, param.identifier);
      if ((socket == nullptr || !socket->is_directly_linked()) && node.runtime->original)
      {
        socket = find_node_input_socket_by_identifier(*node.runtime->original, param.identifier);
      }
      return socket;
    }

    static bool glsl_input_socket_is_directly_linked(const bNode& node, const StringRef identifier)
    {
      const bNodeSocket* socket = find_node_input_socket_by_identifier(node, identifier);
      if ((socket == nullptr || !socket->is_directly_linked()) && node.runtime->original)
      {
        socket = find_node_input_socket_by_identifier(*node.runtime->original, identifier);
      }
      return socket != nullptr && socket->is_directly_linked();
    }

    static std::string matrix_column_identifier(StringRef identifier, int column);

    static bool glsl_function_input_is_directly_linked(const bNode& node,
      const GLSLFunctionParam& param)
    {
      if (param.split_vec4)
      {
        if (glsl_input_socket_is_directly_linked(node, param.identifier))
        {
          return true;
        }
        return glsl_input_socket_is_directly_linked(
          node, make_split_vec4_w_socket_identifier(param.identifier));
      }
      if (glsl_boundary_type_is_matrix(param.type))
      {
        if (uses_matrix_columns(node)) {
          for (const int column : IndexRange(glsl_matrix_columns(param.type))) {
            const std::string name = matrix_column_identifier(param.identifier, column);
            if (glsl_input_socket_is_directly_linked(node, name) ||
                (param.type == GLSLBoundaryType::Mat4 &&
                 glsl_input_socket_is_directly_linked(node, make_split_vec4_w_socket_identifier(name))))
            {
              return true;
            }
          }
          return false;
        }
        return glsl_input_socket_is_directly_linked(node, param.identifier);
      }

      const bNodeSocket* socket = find_glsl_function_input_socket(node, param);
      return socket != nullptr && socket->is_directly_linked();
    }

    static GLSLSamplerSourceKind resolve_sampler_source_kind(const bNode& node,
      const GLSLFunctionParam& param,
      const bNodeLink*& r_link,
      const bNode* fallback_node = nullptr)
    {
      const bNodeSocket *local_socket = find_node_input_socket_by_identifier(node, param.identifier);
      if (node.runtime->original && local_socket && !local_socket->is_directly_linked()) {
        /* Inlining resolves empty group/bundle inputs to unlinked sockets. Do not resurrect
         * those routing wires. Legacy shader compilation also leaves procedural closure zones
         * unlinked locally; their active Closure Output is consumed by the sampler compiler. */
        const bNodeSocket *original_socket = find_node_input_socket_by_identifier(
            *node.runtime->original, param.identifier);
        const bNodeLink *original_link = original_socket ?
                                            find_used_direct_link(*original_socket) : nullptr;
        Set<const bNode *> visited_reroutes;
        while (original_link && original_link->fromnode && original_link->fromnode->is_reroute()) {
          if (!visited_reroutes.add(original_link->fromnode)) {
            original_link = nullptr;
            break;
          }
          original_link = find_used_direct_link(original_link->fromnode->input_socket(0));
        }
        if (!original_link || !original_link->fromnode ||
            !original_link->fromnode->is_type("NodeClosureOutput"_ustr))
        {
          r_link = nullptr;
          return GLSLSamplerSourceKind::FallbackWhite;
        }
      }
      const bNodeSocket* sample_socket = find_linked_sampler_input_socket(node, param);
      if (sample_socket == nullptr && fallback_node != nullptr)
      {
        if (fallback_node != &node && fallback_node != node.runtime->original)
        {
          sample_socket = find_linked_sampler_input_socket(*fallback_node, param);
        }
      }
      if (sample_socket == nullptr)
      {
        r_link = nullptr;
        return GLSLSamplerSourceKind::FallbackWhite;
      }

      r_link = find_used_direct_link(*sample_socket);
      if (r_link == nullptr)
      {
        const bNodeLink* direct_link = find_any_direct_link(*sample_socket);
        if (direct_link != nullptr && direct_link->fromnode != nullptr &&
            node_is_group_input(*direct_link->fromnode))
        {
          r_link = direct_link;
        }
      }
      if (r_link == nullptr || r_link->fromnode == nullptr)
      {
        return GLSLSamplerSourceKind::FallbackWhite;
      }
      const bNode &direct_source = *r_link->fromnode;
      if (direct_source.is_reroute() || direct_source.is_group() || direct_source.is_muted() ||
          direct_source.is_type("NodeSeparateBundle"_ustr) ||
          direct_source.is_type("NodeEvaluateClosure"_ustr) ||
          direct_source.is_type("NodeClosureInput"_ustr))
      {
        const Vector<const bNodeSocket *> sources = find_shader_closure_sources(*sample_socket);
        if (sources.size() != 1) {
          /* The group instance (or selected bundle branch) is only known after inlining.
           * Do not freeze the editable function interface while waiting for that context. */
          return GLSLSamplerSourceKind::Deferred;
        }
        r_link = find_used_direct_link(*sources.first());
        if (r_link == nullptr) {
          r_link = find_any_direct_link(*sources.first());
        }
        if (r_link == nullptr || r_link->fromnode == nullptr) {
          return GLSLSamplerSourceKind::Deferred;
        }
      }
      if (r_link->fromnode->is_type("ShaderNodeImageToClosure"_ustr))
      {
        const bNodeSocket *image = r_link->fromnode->inputs.first();
        if (image && find_used_direct_link(*image)) {
          return GLSLSamplerSourceKind::ImageHandle;
        }
        return GLSLSamplerSourceKind::ImageToClosure;
      }
      if (r_link->fromnode->is_type("NodeClosureOutput"_ustr))
      {
        return GLSLSamplerSourceKind::ClosureOutput;
      }
      if (r_link->fromnode->is_type("ShaderNodeGLSLFunction"_ustr))
      {
        return GLSLSamplerSourceKind::GLSLFunction;
      }
      if (node_is_group_input(*r_link->fromnode))
      {
        return GLSLSamplerSourceKind::GroupInput;
      }
      return GLSLSamplerSourceKind::Unsupported;
    }

    static GLSLSamplerSourceKind resolve_nested_sampler_source_kind(const GLSLFunctionParam& param,
      const bNodeLink& link,
      const bNodeLink*& r_link)
    {
      const bNode* from_node = link.fromnode;
      if (from_node == nullptr || !from_node->is_type("ShaderNodeGLSLFunction"_ustr))
      {
        r_link = nullptr;
        return GLSLSamplerSourceKind::Unsupported;
      }

      const bNode* logical_node = from_node->runtime->original ? from_node->runtime->original : from_node;
      return resolve_sampler_source_kind(*from_node, param, r_link, logical_node);
    }

    static Image* resolve_image_to_closure_image(const bNodeLink& link)
    {
      if (link.fromnode == nullptr || !link.fromnode->is_type("ShaderNodeImageToClosure"_ustr))
      {
        return nullptr;
      }
      return id_cast<Image*>(link.fromnode->id);
    }

    static const NodeShaderImageToClosure* image_to_closure_storage(const bNode& node)
    {
      return static_cast<const NodeShaderImageToClosure*>(node.storage);
    }

    static int image_to_closure_texture_type(const bNode& node)
    {
      const NodeShaderImageToClosure* storage = image_to_closure_storage(node);
      return storage ? storage->texture_type : IMA_IMAGE_TO_CLOSURE_TEXTURE_2D;
    }

    static int image_to_closure_interpolation(const bNode& node)
    {
      const NodeShaderImageToClosure* storage = image_to_closure_storage(node);
      return storage ? storage->interpolation : SHD_INTERP_LINEAR;
    }

    static int image_to_closure_extension(const bNode& node)
    {
      const NodeShaderImageToClosure* storage = image_to_closure_storage(node);
      return storage ? storage->extension : SHD_IMAGE_EXTENSION_REPEAT;
    }

    static GPUSamplerState sampler_state_from_image_to_closure_node(const bNode& node)
    {
      GPUSamplerState sampler_state = GPUSamplerState::default_sampler();
      const bool use_3d_lut_strip =
        image_to_closure_texture_type(node) == IMA_IMAGE_TO_CLOSURE_TEXTURE_3D_LUT_STRIP;

      switch (image_to_closure_extension(node))
      {
      case SHD_IMAGE_EXTENSION_EXTEND:
        sampler_state.extend_x = GPU_SAMPLER_EXTEND_MODE_EXTEND;
        sampler_state.extend_yz = GPU_SAMPLER_EXTEND_MODE_EXTEND;
        break;
      case SHD_IMAGE_EXTENSION_REPEAT:
        sampler_state.extend_x = GPU_SAMPLER_EXTEND_MODE_REPEAT;
        sampler_state.extend_yz = GPU_SAMPLER_EXTEND_MODE_REPEAT;
        break;
      case SHD_IMAGE_EXTENSION_CLIP:
        sampler_state.extend_x = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
        sampler_state.extend_yz = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
        break;
      case SHD_IMAGE_EXTENSION_MIRROR:
        sampler_state.extend_x = GPU_SAMPLER_EXTEND_MODE_MIRRORED_REPEAT;
        sampler_state.extend_yz = GPU_SAMPLER_EXTEND_MODE_MIRRORED_REPEAT;
        break;
      default:
        break;
      }

      if (image_to_closure_interpolation(node) != SHD_INTERP_CLOSEST)
      {
        sampler_state.filtering = use_3d_lut_strip ?
                                    GPU_SAMPLER_FILTERING_LINEAR :
                                    GPU_SAMPLER_FILTERING_ANISOTROPIC_ENABLE |
                                      GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP;
      }
      else if (image_to_closure_texture_type(node) == IMA_IMAGE_TO_CLOSURE_TEXTURE_CUBE_STRIP) {
        /* Explicit textureLod must still select a mip with nearest-neighbor filtering. */
        sampler_state.filtering = GPU_SAMPLER_FILTERING_MIPMAP;
      }

      if (use_3d_lut_strip && image_to_closure_storage(node)->use_mipmap) {
        sampler_state.filtering = sampler_state.filtering | GPU_SAMPLER_FILTERING_MIPMAP;
      }
      return sampler_state;
    }

    static Map<std::string, GLSLSamplerSourceKind> resolve_sampler_source_kinds(
      const bNode& node,
      const GLSLFunctionDefinition& function,
      const bool resolve_group_inputs_as_fallback = false)
    {
      Map<std::string, GLSLSamplerSourceKind> source_kinds;
      const bNode* logical_node = node.runtime->original ? node.runtime->original : &node;
      for (const GLSLFunctionParam& param : function.params)
      {
        if (!glsl_param_has_input_socket(param) || !glsl_boundary_type_is_sampler(param.type))
        {
          continue;
        }
        const bNodeLink* used_link = nullptr;
        GLSLSamplerSourceKind source_kind = resolve_sampler_source_kind(
          node, param, used_link, logical_node);
        if (source_kind == GLSLSamplerSourceKind::GLSLFunction && used_link != nullptr)
        {
          source_kind = resolve_nested_sampler_source_kind(param, *used_link, used_link);
        }
        if (resolve_group_inputs_as_fallback && source_kind == GLSLSamplerSourceKind::GroupInput)
        {
          source_kind = GLSLSamplerSourceKind::FallbackWhite;
        }
        source_kinds.add_new(param.name, source_kind);
      }
      return source_kinds;
    }

    static const GLSLFunctionDefinition* find_glsl_function_definition_by_name(
      const Span<GLSLFunctionDefinition> functions, const StringRef name)
    {
      for (const GLSLFunctionDefinition& function : functions)
      {
        if (function.name == name)
        {
          return &function;
        }
      }
      return nullptr;
    }

    static GLSLClosureFunctionBindings* find_glsl_closure_function_bindings(
      Vector<GLSLClosureFunctionBindings>& bindings_by_function, const StringRef function_name)
    {
      for (GLSLClosureFunctionBindings& bindings : bindings_by_function)
      {
        if (bindings.function_name == function_name)
        {
          return &bindings;
        }
      }
      return nullptr;
    }

    static const GLSLClosureFunctionBindings* find_glsl_closure_function_bindings(
      const Span<GLSLClosureFunctionBindings> bindings_by_function, const StringRef function_name)
    {
      for (const GLSLClosureFunctionBindings& bindings : bindings_by_function)
      {
        if (bindings.function_name == function_name)
        {
          return &bindings;
        }
      }
      return nullptr;
    }

    static bool ensure_closure_binding(Map<std::string, std::string>& r_bindings,
      const StringRef identifier,
      const StringRef root_param_name,
      const StringRef function_name,
      std::string& r_error,
      bool& r_changed)
    {
      const std::string identifier_key = std::string(identifier);
      if (const std::string* existing_root = r_bindings.lookup_ptr(identifier_key))
      {
        if (*existing_root != root_param_name)
        {
          r_error = "Closure Output sampler identifier '" + identifier_key + "' in function '" +
            std::string(function_name) + "' is bound to multiple inputs";
          return false;
        }
        return true;
      }
      r_bindings.add_new(identifier_key, std::string(root_param_name));
      r_changed = true;
      return true;
    }

    static bool token_range_is_wrapped_by_parens(const Vector<GLSLToken>& tokens,
      const int start,
      const int end)
    {
      if (start >= end || tokens[start].kind != GLSLToken::Kind::Punctuation ||
        tokens[start].punctuation != '(' || tokens[end].kind != GLSLToken::Kind::Punctuation ||
        tokens[end].punctuation != ')')
      {
        return false;
      }

      int paren_depth = 0;
      for (int i = start; i <= end; i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind != GLSLToken::Kind::Punctuation)
        {
          continue;
        }
        if (token.punctuation == '(')
        {
          paren_depth++;
        }
        else if (token.punctuation == ')')
        {
          paren_depth--;
          if (paren_depth == 0 && i < end)
          {
            return false;
          }
        }
      }
      return paren_depth == 0;
    }

    static bool parse_single_identifier_token_range(const Vector<GLSLToken>& tokens,
      int start,
      int end,
      std::string& r_identifier,
      int& r_identifier_token_index)
    {
      if (start > end)
      {
        return false;
      }
      while (token_range_is_wrapped_by_parens(tokens, start, end))
      {
        start++;
        end--;
      }
      if (start == end && tokens[start].kind == GLSLToken::Kind::Identifier)
      {
        r_identifier = tokens[start].text;
        r_identifier_token_index = start;
        return true;
      }
      return false;
    }

    static Vector<GLSLTokenRange> collect_function_statement_ranges(const Vector<GLSLToken>& tokens,
      const GLSLFunctionDefinition& function)
    {
      Vector<GLSLTokenRange> ranges;
      int statement_start = function.body_token_start;
      int paren_depth = 0;

      for (int i = function.body_token_start; i <= function.body_token_end; i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind == GLSLToken::Kind::Punctuation)
        {
          if (token.punctuation == '(')
          {
            paren_depth++;
          }
          else if (token.punctuation == ')')
          {
            paren_depth = max_ii(paren_depth - 1, 0);
          }
          if (paren_depth == 0 && ELEM(token.punctuation, ';', '{', '}'))
          {
            if (statement_start <= (i - 1))
            {
              ranges.append({ statement_start, i - 1 });
            }
            statement_start = i + 1;
          }
        }
      }
      if (statement_start <= function.body_token_end)
      {
        ranges.append({ statement_start, function.body_token_end });
      }
      return ranges;
    }

    static bool parse_call_argument_ranges(const Vector<GLSLToken>& tokens,
      const int open_paren_index,
      const int max_token_index,
      Vector<GLSLTokenRange>& r_argument_ranges,
      int& r_closing_paren_index)
    {
      r_argument_ranges.clear();
      r_closing_paren_index = -1;
      if ((open_paren_index + 1) > max_token_index)
      {
        return false;
      }

      int arg_start = open_paren_index + 1;
      int paren_depth = 1;
      for (int i = open_paren_index + 1; i <= max_token_index; i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind != GLSLToken::Kind::Punctuation)
        {
          continue;
        }
        if (token.punctuation == '(')
        {
          paren_depth++;
        }
        else if (token.punctuation == ')')
        {
          paren_depth--;
          if (paren_depth == 0)
          {
            if (arg_start <= (i - 1))
            {
              r_argument_ranges.append({ arg_start, i - 1 });
            }
            r_closing_paren_index = i;
            return true;
          }
        }
        else if (token.punctuation == ',' && paren_depth == 1)
        {
          if (arg_start <= (i - 1))
          {
            r_argument_ranges.append({ arg_start, i - 1 });
          }
          else
          {
            r_argument_ranges.append({});
          }
          arg_start = i + 1;
        }
      }
      return false;
    }

    static bool find_all_top_level_glsl_function_definitions(
      const Vector<GLSLToken>& tokens,
      const Span<std::string> function_names,
      Vector<GLSLFunctionDefinition>& r_functions,
      std::string& r_error)
    {
      r_functions.clear();
      for (const std::string& function_name : function_names)
      {
        GLSLFunctionDefinition function;
        if (!find_glsl_function_definition(tokens, function_name, function, r_error))
        {
          r_error = "In GLSL function '" + function_name + "': " + r_error;
          return false;
        }
        r_functions.append(function);
      }
      return true;
    }

    static bool parse_direct_identifier_assignment_statement(const Vector<GLSLToken>& tokens,
      const GLSLTokenRange& statement_range,
      std::string& r_lhs_identifier,
      int& r_lhs_token_index,
      std::string& r_rhs_identifier,
      int& r_rhs_token_index)
    {
      int equals_index = -1;
      int equals_count = 0;
      for (int i = statement_range.start; i <= statement_range.end; i++)
      {
        if (tokens[i].kind == GLSLToken::Kind::Punctuation && tokens[i].punctuation == '=')
        {
          equals_count++;
          if (equals_index == -1)
          {
            equals_index = i;
          }
        }
      }
      if (equals_count != 1 || equals_index <= statement_range.start || equals_index >= statement_range.end)
      {
        return false;
      }

      r_lhs_token_index = -1;
      for (int i = statement_range.start; i < equals_index; i++)
      {
        if (tokens[i].kind == GLSLToken::Kind::Identifier)
        {
          r_lhs_token_index = i;
        }
      }
      if (r_lhs_token_index == -1)
      {
        return false;
      }

      if (!parse_single_identifier_token_range(
        tokens, equals_index + 1, statement_range.end, r_rhs_identifier, r_rhs_token_index))
      {
        return false;
      }

      r_lhs_identifier = tokens[r_lhs_token_index].text;
      return true;
    }

    static bool build_function_local_closure_bindings(const Vector<GLSLToken>& tokens,
      const GLSLFunctionDefinition& function,
      const Map<std::string, std::string>& seed_bindings,
      Map<std::string, std::string>& r_bindings,
      std::string& r_error)
    {
      r_bindings = seed_bindings;
      const Vector<GLSLTokenRange> statements = collect_function_statement_ranges(tokens, function);

      bool changed = true;
      while (changed)
      {
        changed = false;
        for (const GLSLTokenRange& statement : statements)
        {
          std::string lhs_identifier;
          std::string rhs_identifier;
          int lhs_token_index = -1;
          int rhs_token_index = -1;
          if (!parse_direct_identifier_assignment_statement(
            tokens, statement, lhs_identifier, lhs_token_index, rhs_identifier, rhs_token_index))
          {
            continue;
          }
          const std::string* root_param_name = r_bindings.lookup_ptr(rhs_identifier);
          if (root_param_name == nullptr)
          {
            continue;
          }
          if (!ensure_closure_binding(
            r_bindings, lhs_identifier, *root_param_name, function.name, r_error, changed))
          {
            return false;
          }
        }
      }
      return true;
    }

    static const GLSLFunctionParam* find_glsl_function_param_by_name(
      const GLSLFunctionDefinition& function, const StringRef name)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (param.name == name)
        {
          return &param;
        }
      }
      return nullptr;
    }

    static bool build_closure_sampler_bindings_by_function(
      const Vector<GLSLToken>& tokens,
      const Span<GLSLFunctionDefinition> functions,
      const GLSLFunctionDefinition& entry_function,
      const Map<std::string, GLSLSamplerSourceKind>& entry_source_kinds,
      Vector<GLSLClosureFunctionBindings>& r_bindings_by_function,
      std::string& r_error)
    {
      r_bindings_by_function.clear();
      r_bindings_by_function.append({ entry_function.name, {} });

      bool changed = false;
      GLSLClosureFunctionBindings& entry_bindings = r_bindings_by_function.last();
      for (const GLSLFunctionParam& param : entry_function.params)
      {
        if (!glsl_param_has_input_socket(param) || !glsl_boundary_type_is_sampler(param.type))
        {
          continue;
        }
        const GLSLSamplerSourceKind source_kind = entry_source_kinds.lookup_default(
          param.name, GLSLSamplerSourceKind::None);
        if (!ELEM(source_kind,
                  GLSLSamplerSourceKind::ImageHandle,
                  GLSLSamplerSourceKind::ClosureOutput,
                  GLSLSamplerSourceKind::FallbackWhite))
        {
          continue;
        }
        if (!ensure_closure_binding(
          entry_bindings.bindings, param.name, param.name, entry_function.name, r_error, changed))
        {
          return false;
        }
      }

      changed = true;
      while (changed)
      {
        changed = false;
        for (const GLSLFunctionDefinition& function : functions)
        {
          const GLSLClosureFunctionBindings* seed_bindings = find_glsl_closure_function_bindings(
            r_bindings_by_function, function.name);
          if (seed_bindings == nullptr || seed_bindings->bindings.is_empty())
          {
            continue;
          }

          Map<std::string, std::string> local_bindings;
          if (!build_function_local_closure_bindings(
            tokens, function, seed_bindings->bindings, local_bindings, r_error))
          {
            return false;
          }

          for (int i = function.body_token_start; i <= function.body_token_end; i++)
          {
            const GLSLToken& token = tokens[i];
            if (token.kind != GLSLToken::Kind::Identifier || (i + 1) > function.body_token_end ||
              tokens[i + 1].kind != GLSLToken::Kind::Punctuation || tokens[i + 1].punctuation != '(')
            {
              continue;
            }

            const GLSLFunctionDefinition* callee = find_glsl_function_definition_by_name(functions,
              token.text);
            if (callee == nullptr)
            {
              continue;
            }

            Vector<GLSLTokenRange> argument_ranges;
            int closing_paren_index = -1;
            if (!parse_call_argument_ranges(
              tokens, i + 1, function.body_token_end, argument_ranges, closing_paren_index))
            {
              continue;
            }

            for (int param_index = 0;
              param_index < callee->params.size() && param_index < argument_ranges.size();
              param_index++)
            {
              const GLSLFunctionParam& callee_param = callee->params[param_index];
              if (!glsl_param_has_input_socket(callee_param) ||
                !glsl_boundary_type_is_sampler(callee_param.type))
              {
                continue;
              }

              std::string argument_identifier;
              int argument_identifier_token_index = -1;
              if (!parse_single_identifier_token_range(tokens,
                argument_ranges[param_index].start,
                argument_ranges[param_index].end,
                argument_identifier,
                argument_identifier_token_index))
              {
                continue;
              }
              if (argument_identifier_token_index < 0)
              {
                continue;
              }

              const std::string* root_param_name = local_bindings.lookup_ptr(argument_identifier);
              if (root_param_name == nullptr)
              {
                continue;
              }

              const GLSLFunctionParam* root_param = find_glsl_function_param_by_name(
                entry_function, *root_param_name);
              if (root_param == nullptr || root_param->type != callee_param.type)
              {
                const StringRefNull root_type = root_param ? sampler_type_name(root_param->type) :
                                                            StringRefNull("sampler");
                r_error = "Emulated " + std::string(root_type.c_str()) + " parameter '" +
                  *root_param_name + "' cannot be passed to " +
                  std::string(sampler_type_name(callee_param.type).c_str()) + " parameter '" +
                  callee_param.name + "' in function '" + callee->name + "'";
                return false;
              }

              GLSLClosureFunctionBindings* callee_bindings = find_glsl_closure_function_bindings(
                r_bindings_by_function, callee->name);
              if (callee_bindings == nullptr)
              {
                r_bindings_by_function.append({ callee->name, {} });
                callee_bindings = &r_bindings_by_function.last();
              }
              /* Handles are function arguments, unlike a specialized procedural callback.
               * One helper can therefore sample several different incoming images. */
              if (const auto *existing = callee_bindings->bindings.lookup_ptr(callee_param.name)) {
                if (entry_source_kinds.lookup(*existing) == GLSLSamplerSourceKind::ImageHandle &&
                    entry_source_kinds.lookup(*root_param_name) == GLSLSamplerSourceKind::ImageHandle) {
                  continue;
                }
              }
              if (!ensure_closure_binding(callee_bindings->bindings,
                callee_param.name,
                *root_param_name,
                callee->name,
                r_error,
                changed))
              {
                return false;
              }
            }
          }
        }
      }

      return true;
    }

    static bool validate_closure_sampler_bindings(
      const Vector<GLSLToken>& tokens,
      const Span<GLSLFunctionDefinition> functions,
      const GLSLFunctionDefinition& entry_function,
      const Map<std::string, GLSLSamplerSourceKind>& entry_source_kinds,
      const Span<GLSLClosureFunctionBindings> bindings_by_function,
      std::string& r_error)
    {
      for (const GLSLFunctionDefinition& function : functions)
      {
        const GLSLClosureFunctionBindings* seed_bindings = find_glsl_closure_function_bindings(
          bindings_by_function, function.name);
        if (seed_bindings == nullptr || seed_bindings->bindings.is_empty())
        {
          continue;
        }

        Map<std::string, std::string> local_bindings;
        if (!build_function_local_closure_bindings(
          tokens, function, seed_bindings->bindings, local_bindings, r_error))
        {
          return false;
        }

        Set<int> allowed_identifier_token_indices;
        const Vector<GLSLTokenRange> statements = collect_function_statement_ranges(tokens, function);
        for (const GLSLTokenRange& statement : statements)
        {
          std::string lhs_identifier;
          std::string rhs_identifier;
          int lhs_token_index = -1;
          int rhs_token_index = -1;
          if (!parse_direct_identifier_assignment_statement(
            tokens, statement, lhs_identifier, lhs_token_index, rhs_identifier, rhs_token_index))
          {
            continue;
          }
          if (local_bindings.contains(rhs_identifier))
          {
            allowed_identifier_token_indices.add(rhs_token_index);
          }
          if (local_bindings.contains(lhs_identifier))
          {
            allowed_identifier_token_indices.add(lhs_token_index);
          }
        }

        for (int i = function.body_token_start; i <= function.body_token_end; i++)
        {
          const GLSLToken& token = tokens[i];
          if (token.kind != GLSLToken::Kind::Identifier || (i + 1) > function.body_token_end ||
            tokens[i + 1].kind != GLSLToken::Kind::Punctuation || tokens[i + 1].punctuation != '(')
          {
            continue;
          }

          Vector<GLSLTokenRange> argument_ranges;
          int closing_paren_index = -1;
          if (!parse_call_argument_ranges(
            tokens, i + 1, function.body_token_end, argument_ranges, closing_paren_index))
          {
            continue;
          }

          if (is_sampler_sampling_function_name(token.text))
          {
            if (!argument_ranges.is_empty())
            {
              std::string sampled_identifier;
              int sampled_identifier_token_index = -1;
              if (parse_single_identifier_token_range(tokens,
                argument_ranges[0].start,
                argument_ranges[0].end,
                sampled_identifier,
                sampled_identifier_token_index) &&
                local_bindings.contains(sampled_identifier))
              {
                allowed_identifier_token_indices.add(sampled_identifier_token_index);
                const std::string* root_param_name = local_bindings.lookup_ptr(sampled_identifier);
                const GLSLFunctionParam* root_param = root_param_name ?
                  find_glsl_function_param_by_name(entry_function, *root_param_name) :
                  nullptr;
                const GLSLSamplerSourceKind source_kind = root_param_name ?
                  entry_source_kinds.lookup_default(*root_param_name,
                                                    GLSLSamplerSourceKind::None) :
                  GLSLSamplerSourceKind::None;
                if (root_param != nullptr && glsl_boundary_type_is_sample3d(root_param->type) &&
                    source_kind == GLSLSamplerSourceKind::ClosureOutput &&
                    (token.text != "texture" || argument_ranges.size() != 2))
                {
                  r_error = "Closure Output driven sampler3D parameter '" + *root_param_name +
                    "' only supports texture(sampler3D, vec3); '" + token.text +
                    "' is not supported";
                  return false;
                }
                if (root_param != nullptr && glsl_boundary_type_is_sample3d(root_param->type) &&
                    source_kind == GLSLSamplerSourceKind::FallbackWhite &&
                    token.text == "textureGather")
                {
                  r_error = "Fallback sampler3D parameter '" + *root_param_name +
                    "' does not support textureGather";
                  return false;
                }
              }
            }
            continue;
          }

          const GLSLFunctionDefinition* callee = find_glsl_function_definition_by_name(functions,
            token.text);
          if (callee == nullptr)
          {
            continue;
          }
          for (int param_index = 0;
            param_index < callee->params.size() && param_index < argument_ranges.size();
            param_index++)
          {
            const GLSLFunctionParam& callee_param = callee->params[param_index];
            if (!glsl_param_has_input_socket(callee_param) ||
              !glsl_boundary_type_is_sampler(callee_param.type))
            {
              continue;
            }

            std::string argument_identifier;
            int argument_identifier_token_index = -1;
            if (parse_single_identifier_token_range(tokens,
              argument_ranges[param_index].start,
              argument_ranges[param_index].end,
              argument_identifier,
              argument_identifier_token_index) &&
              local_bindings.contains(argument_identifier))
            {
              allowed_identifier_token_indices.add(argument_identifier_token_index);
            }
          }
        }

        for (int i = function.body_token_start; i <= function.body_token_end; i++)
        {
          const GLSLToken& token = tokens[i];
          if (token.kind != GLSLToken::Kind::Identifier || !local_bindings.contains(token.text) ||
            allowed_identifier_token_indices.contains(i))
          {
            continue;
          }

          r_error = "Emulated sampler identifier '" + token.text + "' in function '" + function.name +
            "' must be used through texture-family sampling, direct function passthrough, or "
            "direct alias assignment";
          return false;
        }
      }

      return true;
    }

    static std::string make_socket_identifier(const StringRef prefix, const StringRef name)
    {
      std::string identifier;
      identifier.reserve(prefix.size() + name.size() + 8);
      identifier.append(prefix);
      identifier.push_back('_');

      if (name.is_empty())
      {
        identifier.append("value");
      }
      else
      {
        for (const char c : name)
        {
          identifier.push_back(is_identifier_continue(c) ? c : '_');
        }
      }

      if (!identifier.empty() && std::isdigit(uchar(identifier.back())))
      {
        identifier.push_back('_');
      }
      return identifier;
    }

    static std::string make_derived_socket_identifier(const StringRef base_identifier,
                                                      const StringRef suffix)
    {
      std::string identifier = std::string(base_identifier);
      if (identifier.size() >= 2 && identifier.back() == '_' &&
          std::isdigit(uchar(identifier[identifier.size() - 2])))
      {
        identifier.pop_back();
      }
      identifier.append(suffix);
      return identifier;
    }

    static std::string matrix_column_identifier(StringRef identifier, int column)
    {
      return make_derived_socket_identifier(identifier, "_c" + std::to_string(column));
    }

    static int make_panel_identifier(const StringRef name)
    {
      const std::string key = "glsl_meta_panel_" + std::string(name);
      return int(BLI_ghashutil_strhash_p(key.c_str()) & 0x7fffffff);
    }

    static int make_defines_panel_identifier(const bool default_closed)
    {
      const char* key = default_closed ? "glsl_defines_panel_closed" : "glsl_defines_panel";
      return int(BLI_ghashutil_strhash_p(key) & 0x7fffffff);
    }

    static int make_closures_panel_identifier()
    {
      return int(BLI_ghashutil_strhash_p("glsl_closures_panel") & 0x7fffffff);
    }

    static int make_code_settings_panel_identifier()
    {
      return int(BLI_ghashutil_strhash_p("glsl_code_settings_panel") & 0x7fffffff);
    }

    static std::string make_wrapper_argument_name(const StringRef prefix, const StringRef name)
    {
      std::string identifier = make_socket_identifier(prefix, name);
      return identifier;
    }

    static bool glsl_param_has_input_socket(const GLSLFunctionParam& param)
    {
      return ELEM(param.qualifier,
        GLSLFunctionParam::Qualifier::In,
        GLSLFunctionParam::Qualifier::InOut);
    }

    static bool is_sampler_sampling_function_name(const StringRef name)
    {
      return name == "texture" || name == "textureLod" || name == "textureGrad" ||
        name == "textureSize" || name == "texelFetch" || name == "textureGather" ||
        name == "textureQueryLevels";
    }

    static std::string make_split_vec4_w_socket_identifier(const StringRef identifier)
    {
      return make_derived_socket_identifier(identifier, "_w");
    }

    static std::string make_split_vec4_w_socket_name(const StringRef name)
    {
      return std::string(name) + " W";
    }

    static std::string make_wrapper_vec4_temp_name(const StringRef name)
    {
      return make_derived_socket_identifier(name, "_vec4_tmp");
    }

    static std::string make_wrapper_temp_name(const StringRef name)
    {
      return make_derived_socket_identifier(name, "_tmp");
    }

    static bool glsl_param_uses_color_socket(const GLSLFunctionParam& param)
    {
      return (param.type == GLSLBoundaryType::Vec3 ||
              (param.type == GLSLBoundaryType::Vec4 && !param.split_vec4)) &&
        param.meta.subtype.has_value() && *param.meta.subtype == PROP_COLOR;
    }

    static bool glsl_param_has_output_socket(const GLSLFunctionParam& param)
    {
      return ELEM(param.qualifier,
        GLSLFunctionParam::Qualifier::Out,
        GLSLFunctionParam::Qualifier::InOut);
    }

    static int glsl_function_output_count(const GLSLFunctionDefinition& function)
    {
      int count = function.return_type == GLSLBoundaryType::Void ? 0 : 1;
      for (const GLSLFunctionParam& param : function.params)
      {
        if (glsl_param_has_output_socket(param))
        {
          count++;
        }
      }
      return count;
    }

    static bool glsl_function_has_sampler_inputs(const GLSLFunctionDefinition& function)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (glsl_param_has_input_socket(param) && glsl_boundary_type_is_sampler(param.type))
        {
          return true;
        }
      }
      return false;
    }

    static const bNodeSocket* find_node_input_socket_by_identifier(const bNode& node,
      const StringRef identifier)
    {
      for (const bNodeSocket* socket : node.input_sockets())
      {
        if (identifier == socket->identifier)
        {
          return socket;
        }
      }
      return nullptr;
    }

    static bNodeSocket* find_node_input_socket_by_identifier(bNode& node, const StringRef identifier)
    {
      for (bNodeSocket* socket : node.input_sockets())
      {
        if (identifier == socket->identifier)
        {
          return socket;
        }
      }
      return nullptr;
    }

    static bool validate_sampler_inputs(const bNode& node,
      const Vector<GLSLToken>& tokens,
      const GLSLFunctionDefinition& function,
      std::string& r_error)
    {
      const Map<std::string, GLSLSamplerSourceKind> source_kinds = resolve_sampler_source_kinds(node,
        function);
      bool has_closure_output_sampler = false;

      for (const GLSLFunctionParam& param : function.params)
      {
        if (!glsl_param_has_input_socket(param) || !glsl_boundary_type_is_sampler(param.type))
        {
          continue;
        }

        const bNodeSocket* socket = find_linked_sampler_input_socket(node, param);
        if (socket == nullptr && node.runtime->original)
        {
          socket = find_linked_sampler_input_socket(*node.runtime->original, param);
        }
        if (socket != nullptr)
        {
          if (const bNodeLink* direct_link = find_any_direct_link(*socket))
          {
            if (direct_link->fromnode != nullptr && node_is_group_input(*direct_link->fromnode))
            {
              continue;
            }
          }

          const bNodeLink* used_link = nullptr;
          const bNode* logical_node = node.runtime->original ? node.runtime->original : &node;
          GLSLSamplerSourceKind source_kind = resolve_sampler_source_kind(
            node, param, used_link, logical_node);
          if (source_kind == GLSLSamplerSourceKind::GLSLFunction && used_link != nullptr)
          {
            source_kind = resolve_nested_sampler_source_kind(param, *used_link, used_link);
          }
          if (ELEM(source_kind,
                   GLSLSamplerSourceKind::GroupInput,
                   GLSLSamplerSourceKind::Deferred,
                   GLSLSamplerSourceKind::FallbackWhite))
          {
            continue;
          }
          if (source_kind == GLSLSamplerSourceKind::ClosureOutput)
          {
            if (param.type == GLSLBoundaryType::SampleCube) {
              r_error = "samplerCube requires an Image to Closure Cube Strip source";
              return false;
            }
            std::string closure_error;
            if (!closure_output_has_required_sampler_signature(
                  *used_link->fromnode, param.type, closure_error))
            {
              r_error = "Closure Output connected to " +
                std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name +
                "' is missing required closure items: " + closure_error;
              return false;
            }
            has_closure_output_sampler = true;
            continue;
          }
          if (source_kind == GLSLSamplerSourceKind::ImageHandle) {
            if (!glsl_boundary_type_is_sample2d(param.type)) {
              r_error = "Linked render images require a sampler2D parameter: " + param.name;
              return false;
            }
            continue;
          }
          if (source_kind != GLSLSamplerSourceKind::ImageToClosure || used_link == nullptr)
          {
            r_error = std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name +
              "' currently only supports Image to Closure or Closure Output links";
            return false;
          }

          if (used_link->fromnode != nullptr)
          {
            const int texture_type = image_to_closure_texture_type(*used_link->fromnode);
            if (param.type == GLSLBoundaryType::SampleCube &&
                texture_type != IMA_IMAGE_TO_CLOSURE_TEXTURE_CUBE_STRIP)
            {
              r_error = "samplerCube parameter '" + param.name + "' requires Cube Strip";
              return false;
            }
            if (glsl_boundary_type_is_sample2d(param.type) &&
                texture_type != IMA_IMAGE_TO_CLOSURE_TEXTURE_2D)
            {
              r_error = "sampler2D parameter '" + param.name +
                "' requires an Image to Closure node set to 2D Image";
              return false;
            }
            if (glsl_boundary_type_is_sample3d(param.type) &&
                texture_type != IMA_IMAGE_TO_CLOSURE_TEXTURE_3D_LUT_STRIP)
            {
              r_error = "sampler3D parameter '" + param.name +
                "' requires an Image to Closure node set to 3D LUT Strip";
              return false;
            }
          }
          else
          {
            r_error = std::string(sampler_type_name(param.type).c_str()) + " parameter '" +
              param.name + "' is missing an Image to Closure source";
            return false;
          }

          Image* image = resolve_image_to_closure_image(*used_link);
          if (image == nullptr)
          {
            r_error = "Choose an image on the Image to Closure node connected to '" + param.name + "'";
            return false;
          }
          /* Image dimensions are checked when building the GPU resource. Do not acquire image
           * buffers here: this runs while reading a new Main, before its relative path is active.
           */
          if (image->source == IMA_SRC_TILED)
          {
            r_error = std::string(sampler_type_name(param.type)) + " parameter '" + param.name +
              "' does not support UDIM tiled images yet";
            return false;
          }
          continue;
        }
      }

      if (!has_closure_output_sampler)
      {
        return true;
      }

      const Vector<std::string> function_names = find_top_level_glsl_function_names(tokens);
      Vector<GLSLFunctionDefinition> all_functions;
      if (!find_all_top_level_glsl_function_definitions(tokens, function_names, all_functions, r_error))
      {
        return false;
      }

      Vector<GLSLClosureFunctionBindings> bindings_by_function;
      if (!build_closure_sampler_bindings_by_function(
        tokens, all_functions, function, source_kinds, bindings_by_function, r_error))
      {
        return false;
      }
      if (!validate_closure_sampler_bindings(
            tokens, all_functions, function, source_kinds, bindings_by_function, r_error))
      {
        return false;
      }

      return true;
    }

    static std::string trim_copy(const StringRef text)
    {
      int64_t start = 0;
      int64_t end = text.size();
      while (start < end && std::isspace(uchar(text[start])))
      {
        start++;
      }
      while (end > start && std::isspace(uchar(text[end - 1])))
      {
        end--;
      }
      return text.substr(start, end - start);
    }

    static std::string strip_glsl_comments(StringRef source)
    {
      std::string stripped;
      stripped.reserve(source.size());

      for (int64_t i = 0; i < source.size();)
      {
        if (ELEM(source[i], '\"', '\''))
        {
          const char quote = source[i];
          stripped.push_back(source[i++]);
          while (i < source.size())
          {
            const char c = source[i];
            stripped.push_back(c);
            i++;
            if (c == '\\' && i < source.size())
            {
              stripped.push_back(source[i++]);
              continue;
            }
            if (c == quote)
            {
              break;
            }
          }
          continue;
        }
        if ((i + 1) < source.size() && source[i] == '/' && source[i + 1] == '/')
        {
          stripped.append("  ");
          i += 2;
          while (i < source.size() && source[i] != '\n')
          {
            stripped.push_back(source[i] == '\r' ? '\r' : ' ');
            i++;
          }
          continue;
        }
        if ((i + 1) < source.size() && source[i] == '/' && source[i + 1] == '*')
        {
          stripped.append("  ");
          i += 2;
          while ((i + 1) < source.size() && !(source[i] == '*' && source[i + 1] == '/'))
          {
            stripped.push_back(ELEM(source[i], '\r', '\n') ? source[i] : ' ');
            i++;
          }
          if ((i + 1) < source.size())
          {
            stripped.append("  ");
            i += 2;
          }
          else if (i < source.size())
          {
            stripped.push_back(source[i++]);
          }
          continue;
        }
        stripped.push_back(source[i]);
        i++;
      }

      return stripped;
    }

    static std::string make_glsl_meta_key(const StringRef function_name, const StringRef param_name)
    {
      std::string key;
      key.reserve(function_name.size() + param_name.size() + 1);
      key.append(function_name);
      key.push_back('\x1f');
      key.append(param_name);
      return key;
    }

    static void split_glsl_meta_key(const StringRef key,
      StringRef& r_function_name,
      StringRef& r_param_name)
    {
      const int64_t separator = key.find('\x1f');
      if (separator == StringRef::not_found)
      {
        r_function_name = "";
        r_param_name = key;
        return;
      }
      r_function_name = key.substr(0, separator);
      r_param_name = key.substr(separator + 1);
    }

    static std::string lowercase_copy(StringRef text)
    {
      std::string result(text);
      for (char& c : result)
      {
        c = std::tolower(uchar(c));
      }
      return result;
    }

    static bool parse_glsl_meta_bool_literal(const StringRef text, bool& r_value, std::string& r_error)
    {
      const std::string normalized = lowercase_copy(trim_copy(text));
      if (normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on")
      {
        r_value = true;
        return true;
      }
      if (normalized == "0" || normalized == "false" || normalized == "no" || normalized == "off")
      {
        r_value = false;
        return true;
      }
      r_error = "Expected a GLSL meta boolean literal";
      return false;
    }

    static bool parse_glsl_meta_int_literal(const StringRef text,
      int& r_value,
      std::string& r_error,
      bool* r_out_of_range = nullptr)
    {
      if (r_out_of_range != nullptr)
      {
        *r_out_of_range = false;
      }
      const std::string trimmed = trim_copy(text);
      if (trimmed.empty())
      {
        r_error = "GLSL meta integer value cannot be empty";
        return false;
      }

      char* end = nullptr;
      errno = 0;
      const long long value = std::strtoll(trimmed.c_str(), &end, 10);
      if (end == trimmed.c_str() || *end != '\0')
      {
        r_error = "Could not parse GLSL meta integer value '" + trimmed + "'";
        return false;
      }
      if (errno == ERANGE || value < INT_MIN || value > INT_MAX)
      {
        if (r_out_of_range != nullptr)
        {
          *r_out_of_range = true;
        }
        r_error = "GLSL meta integer value '" + trimmed + "' is outside the int32 range";
        return false;
      }
      r_value = int(value);
      return true;
    }

    static bool glsl_int_choice_contains_value(
      const Span<GLSLFunctionParam::IntChoiceItem> choices,
      const int value)
    {
      for (const GLSLFunctionParam::IntChoiceItem& item : choices)
      {
        if (item.value == value)
        {
          return true;
        }
      }
      return false;
    }

    static bool parse_glsl_int_choice_items(const StringRef text,
      Vector<GLSLFunctionParam::IntChoiceItem>& r_items,
      std::string& r_error)
    {
      const std::string trimmed = trim_copy(text);
      if (trimmed.empty())
      {
        r_error = "GLSL int items list cannot be empty";
        return false;
      }

      r_items.clear();
      Set<int> values;
      int64_t item_start = 0;
      while (item_start <= trimmed.size())
      {
        const int64_t separator = StringRef(trimmed).find(';', item_start);
        const int64_t item_end = separator == StringRef::not_found ? trimmed.size() : separator;
        const std::string item_text = trim_copy(StringRef(trimmed).substr(item_start,
          item_end - item_start));
        if (item_text.empty())
        {
          r_error = "GLSL int items list contains an empty item";
          return false;
        }

        const int64_t label_separator = StringRef(item_text).find(':');
        if (label_separator == StringRef::not_found)
        {
          r_error = "GLSL int items must use 'value:Label' entries";
          return false;
        }

        int value = 0;
        if (!parse_glsl_meta_int_literal(StringRef(item_text).substr(0, label_separator),
              value,
              r_error))
        {
          return false;
        }

        std::string label = trim_copy(StringRef(item_text).substr(label_separator + 1));
        if (label.empty())
        {
          r_error = "GLSL int item label cannot be empty";
          return false;
        }
        if (!values.add(value))
        {
          r_error = "GLSL int items list contains duplicate value '" + std::to_string(value) + "'";
          return false;
        }

        r_items.append({ value, std::move(label) });
        if (separator == StringRef::not_found)
        {
          break;
        }
        item_start = separator + 1;
      }

      if (r_items.is_empty())
      {
        r_error = "GLSL int items list cannot be empty";
        return false;
      }
      return true;
    }

    static bool parse_glsl_meta_quoted_string(const StringRef text,
      int64_t& r_index,
      std::string& r_value,
      std::string& r_error)
    {
      BLI_assert(r_index < text.size() && text[r_index] == '"');
      r_index++;
      while (r_index < text.size())
      {
        const char c = text[r_index];
        r_index++;
        if (c == '"')
        {
          return true;
        }
        if (c == '\\')
        {
          if (r_index >= text.size())
          {
            r_error = "Unterminated escape sequence in GLSL meta quoted string";
            return false;
          }
          const char escaped = text[r_index];
          r_index++;
          if (ELEM(escaped, '"', '\\'))
          {
            r_value.push_back(escaped);
            continue;
          }
          r_error = "Unsupported escape sequence in GLSL meta quoted string";
          return false;
        }
        r_value.push_back(c);
      }

      r_error = "Unterminated GLSL meta quoted string";
      return false;
    }

    static bool parse_glsl_meta_assignment_list(const StringRef text,
      Map<std::string, std::string>& r_assignments,
      std::string& r_error)
    {
      for (int64_t i = 0; i < text.size();)
      {
        while (i < text.size() && std::isspace(uchar(text[i])))
        {
          i++;
        }
        if (i >= text.size())
        {
          break;
        }
        if (!is_identifier_start(text[i]))
        {
          r_error = "Malformed GLSL meta attribute list";
          return false;
        }

        const int64_t key_start = i;
        i++;
        while (i < text.size() && is_identifier_continue(text[i]))
        {
          i++;
        }
        const std::string key = std::string(text.substr(key_start, i - key_start));

        while (i < text.size() && std::isspace(uchar(text[i])))
        {
          i++;
        }
        if (i >= text.size() || text[i] != '=')
        {
          r_error = "GLSL meta attributes must use key=value syntax";
          return false;
        }
        i++;

        while (i < text.size() && std::isspace(uchar(text[i])))
        {
          i++;
        }
        if (i >= text.size())
        {
          r_error = "GLSL meta attribute is missing a value";
          return false;
        }

        std::string value;
        if (text[i] == '"')
        {
          if (!parse_glsl_meta_quoted_string(text, i, value, r_error))
          {
            return false;
          }
          if (i < text.size() && !std::isspace(uchar(text[i])))
          {
            r_error = "GLSL meta quoted attribute values must be followed by whitespace";
            return false;
          }
        }
        else
        {
          const int64_t value_start = i;
          int paren_depth = 0;
          while (i < text.size())
          {
            const char c = text[i];
            if (c == '(')
            {
              paren_depth++;
            }
            else if (c == ')')
            {
              paren_depth = std::max(paren_depth - 1, 0);
            }
            else if (paren_depth == 0 && std::isspace(uchar(c)))
            {
              break;
            }
            i++;
          }
          value = std::string(text.substr(value_start, i - value_start));
        }

        value = trim_copy(value);
        if (value.empty())
        {
          r_error = "GLSL meta attribute is missing a value";
          return false;
        }
        if (r_assignments.contains(key))
        {
          r_error = "Duplicate GLSL meta attribute '" + key + "'";
          return false;
        }
        r_assignments.add(key, value);
      }

      return true;
    }

    static bool parse_glsl_meta_panel_directive(const StringRef text,
      GLSLPanelMeta& r_panel,
      std::string& r_error)
    {
      int64_t i = 0;
      while (i < text.size() && std::isspace(uchar(text[i])))
      {
        i++;
      }
      if (i >= text.size())
      {
        r_error = "GLSL meta panel name cannot be empty";
        return false;
      }

      if (text[i] == '"')
      {
        i++;
        std::string name;
        bool found_end_quote = false;
        while (i < text.size())
        {
          const char c = text[i];
          if (c == '"')
          {
            found_end_quote = true;
            i++;
            break;
          }
          name.push_back(c);
          i++;
        }
        if (!found_end_quote)
        {
          r_error = "Unterminated GLSL meta panel name";
          return false;
        }
        r_panel.name = trim_copy(name);
      }
      else
      {
        const int64_t name_start = i;
        while (i < text.size() && !std::isspace(uchar(text[i])))
        {
          i++;
        }
        r_panel.name = trim_copy(text.substr(name_start, i - name_start));
      }

      if (r_panel.name.empty())
      {
        r_error = "GLSL meta panel name cannot be empty";
        return false;
      }

      const std::string attributes_text = trim_copy(text.substr(i));
      if (attributes_text.empty())
      {
        r_panel.default_closed = true;
        return true;
      }

      Map<std::string, std::string> assignments;
      if (!parse_glsl_meta_assignment_list(attributes_text, assignments, r_error))
      {
        return false;
      }

      for (const auto& item : assignments.items())
      {
        const StringRef key = item.key;
        const StringRef value = item.value;
        if (key != "closed")
        {
          r_error = "Unsupported GLSL meta panel attribute '" + std::string(key) + "'";
          return false;
        }
        if (!parse_glsl_meta_bool_literal(value, r_panel.default_closed, r_error))
        {
          return false;
        }
      }

      return true;
    }

    static bool assign_glsl_raw_meta_panel(GLSLRawParamMeta& r_meta,
      const StringRef panel_name,
      const StringRef param_name,
      std::string& r_error)
    {
      if (r_meta.panel_name.has_value())
      {
        if (*r_meta.panel_name != panel_name)
        {
          r_error = "GLSL meta parameter '" + std::string(param_name) +
            "' cannot belong to multiple panels";
          return false;
        }
        return true;
      }
      r_meta.panel_name = std::string(panel_name);
      return true;
    }

    static bool merge_glsl_raw_param_meta(GLSLRawParamMeta& r_meta,
      const Map<std::string, std::string>& assignments,
      std::string& r_error)
    {
      auto assign_once = [&](std::optional<std::string>& slot,
        const StringRef key,
        const StringRef value) -> bool
        {
          if (slot.has_value())
          {
            r_error = "Duplicate GLSL meta attribute '" + std::string(key) + "'";
            return false;
          }
          slot = std::string(value);
          return true;
        };

      for (const auto& item : assignments.items())
      {
        const StringRef key = item.key;
        const StringRef value = item.value;
        if (key == "default")
        {
          if (!assign_once(r_meta.default_value, key, value))
          {
            return false;
          }
        }
        else if (key == "min")
        {
          if (!assign_once(r_meta.min_value, key, value))
          {
            return false;
          }
        }
        else if (key == "max")
        {
          if (!assign_once(r_meta.max_value, key, value))
          {
            return false;
          }
        }
        else if (key == "hide_value")
        {
          if (!assign_once(r_meta.hide_value, key, value))
          {
            return false;
          }
        }
        else if (key == "subtype")
        {
          if (!assign_once(r_meta.subtype, key, value))
          {
            return false;
          }
        }
        else if (key == "items")
        {
          if (!assign_once(r_meta.items, key, value))
          {
            return false;
          }
        }
        else if (key == "show_label")
        {
          if (!assign_once(r_meta.show_label, key, value))
          {
            return false;
          }
        }
        else if (key == "description")
        {
          if (!assign_once(r_meta.description, key, value))
          {
            return false;
          }
        }
        else if (key == "label")
        {
          if (!assign_once(r_meta.label, key, value))
          {
            return false;
          }
        }
        else
        {
          r_error = "Unsupported GLSL meta attribute '" + std::string(key) + "'";
          return false;
        }
      }

      return true;
    }

    static bool parse_glsl_meta_block(const StringRef comment,
      Map<std::string, GLSLRawParamMeta>& r_param_meta_by_name,
      Vector<GLSLPanelMeta>& r_panels,
      bool& r_is_meta_block,
      std::string& r_error)
    {
      r_is_meta_block = false;
      std::stringstream stream{ std::string(comment) };
      std::string line;
      bool header_seen = false;
      int meta_version = 1;
      std::optional<std::string> active_panel_name;
      Set<std::string> panel_names;

      while (std::getline(stream, line))
      {
        std::string normalized = trim_copy(line);
        if (!normalized.empty() && normalized[0] == '*')
        {
          normalized = trim_copy(StringRef(normalized).drop_prefix(1));
        }
        if (normalized.empty())
        {
          continue;
        }

        if (!header_seen)
        {
          if (!StringRef(normalized).startswith("@glsl_meta"))
          {
            return true;
          }
          if (normalized == "@glsl_meta v2") {
            meta_version = 2;
          }
          else if (normalized != "@glsl_meta" && normalized != "@glsl_meta v1") {
            r_error = "Supported GLSL Meta versions are v1 and v2";
            return false;
          }
          header_seen = true;
          r_is_meta_block = true;
          continue;
        }

        if (StringRef(normalized).startswith("@panel") &&
            (normalized.size() == 6 || std::isspace(uchar(normalized[6]))))
        {
          if (active_panel_name.has_value())
          {
            r_error = "Nested GLSL meta panels are not supported";
            return false;
          }

          GLSLPanelMeta panel;
          if (!parse_glsl_meta_panel_directive(StringRef(normalized).drop_prefix(6), panel, r_error))
          {
            return false;
          }
          if (!panel_names.add(panel.name))
          {
            r_error = "Duplicate GLSL meta panel '" + panel.name + "'";
            return false;
          }
          active_panel_name = panel.name;
          r_panels.append(panel);
          continue;
        }

        if (StringRef(normalized).startswith("@end_panel"))
        {
          if (normalized != "@end_panel")
          {
            r_error = "GLSL meta @end_panel does not support attributes";
            return false;
          }
          if (!active_panel_name.has_value())
          {
            r_error = "GLSL meta @end_panel has no matching @panel";
            return false;
          }
          active_panel_name.reset();
          continue;
        }

        if (StringRef(normalized).startswith("@"))
        {
          r_error = "Unsupported GLSL meta directive '" + normalized + "'";
          return false;
        }

        if (StringRef(normalized).startswith("function "))
        {
          r_error =
            "GLSL meta blocks now belong to the function directly below them; remove the "
            "'function ...' line";
          return false;
        }

        const int64_t separator = StringRef(normalized).find(':');
        if (separator == StringRef::not_found)
        {
          r_error = "GLSL meta lines must use 'name: key=value' syntax";
          return false;
        }

        std::string target = trim_copy(StringRef(normalized).substr(0, separator));
        const std::string attributes_text = trim_copy(StringRef(normalized).substr(separator + 1));
        if (target.empty() || (attributes_text.empty() && !active_panel_name.has_value()))
        {
          r_error = "GLSL meta lines must define a target and at least one attribute";
          return false;
        }

        const int64_t dot_index = StringRef(target).find('.');
        if (dot_index != StringRef::not_found && meta_version < 2) {
          r_error =
            "GLSL meta blocks now belong to the function directly below them; use plain parameter "
            "names inside the block";
          return false;
        }
        const std::string param_name = target;
        if (param_name.empty())
        {
          r_error = "GLSL meta parameter target cannot be empty";
          return false;
        }

        Map<std::string, std::string> assignments;
        if (!parse_glsl_meta_assignment_list(attributes_text, assignments, r_error))
        {
          return false;
        }

        GLSLRawParamMeta meta;
        meta.version = meta_version;
        if (const GLSLRawParamMeta* existing = r_param_meta_by_name.lookup_ptr(param_name))
        {
          meta = *existing;
        }

        if (active_panel_name.has_value())
        {
          if (!assign_glsl_raw_meta_panel(meta, *active_panel_name, param_name, r_error))
          {
            return false;
          }
        }

        if (!merge_glsl_raw_param_meta(meta, assignments, r_error))
        {
          return false;
        }

        r_param_meta_by_name.add_overwrite(param_name, meta);
      }

      if (active_panel_name.has_value())
      {
        r_error = "GLSL meta panel '" + *active_panel_name + "' must be closed with @end_panel";
        return false;
      }

      return true;
    }

    static bool find_glsl_meta_target_function_name(const StringRef source_after_comment,
      std::string& r_function_name,
      std::string& r_error)
    {
      const std::string stripped_source = strip_glsl_comments(source_after_comment);
      const Vector<GLSLToken> tokens = tokenize_glsl_source(stripped_source);
      if (tokens.is_empty())
      {
        r_error = "GLSL meta block must be placed directly above a function definition";
        return false;
      }

      int brace_depth = 0;
      for (int i = 0; i < tokens.size(); i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind != GLSLToken::Kind::Punctuation)
        {
          continue;
        }

        if (token.punctuation == '{')
        {
          if (brace_depth == 0)
          {
            r_error = "GLSL meta block must be placed directly above a function definition";
            return false;
          }
          brace_depth++;
          continue;
        }
        if (token.punctuation == '}')
        {
          brace_depth = max_ii(0, brace_depth - 1);
          continue;
        }
        if (brace_depth != 0)
        {
          continue;
        }
        if (token.punctuation == ';')
        {
          r_error = "GLSL meta block must be placed directly above a function definition";
          return false;
        }
        if (token.punctuation != '(' || i < 2 || tokens[i - 1].kind != GLSLToken::Kind::Identifier ||
          tokens[i - 2].kind != GLSLToken::Kind::Identifier)
        {
          continue;
        }

        int paren_depth = 1;
        int closing_paren_index = -1;
        for (int j = i + 1; j < tokens.size(); j++)
        {
          if (tokens[j].kind != GLSLToken::Kind::Punctuation)
          {
            continue;
          }
          if (tokens[j].punctuation == '(')
          {
            paren_depth++;
          }
          else if (tokens[j].punctuation == ')')
          {
            paren_depth--;
            if (paren_depth == 0)
            {
              closing_paren_index = j;
              break;
            }
          }
        }

        if (closing_paren_index != -1 && (closing_paren_index + 1) < tokens.size() &&
          tokens[closing_paren_index + 1].kind == GLSLToken::Kind::Punctuation &&
          tokens[closing_paren_index + 1].punctuation == '{')
        {
          r_function_name = tokens[i - 1].text;
          return true;
        }

        r_error = "GLSL meta block must be placed directly above a function definition";
        return false;
      }

      r_error = "GLSL meta block must be placed directly above a function definition";
      return false;
    }

    static bool extract_glsl_meta(const StringRef source,
                                  Map<std::string, GLSLRawParamMeta> &r_meta_by_key,
                                  Map<std::string, Vector<GLSLPanelMeta>> &r_panels_by_function,
                                  Set<std::string> &r_functions_with_meta,
                                  std::string &r_error)
    {
      for (int64_t i = 0; (i + 1) < source.size();)
      {
        if (source[i] == '/' && source[i + 1] == '*')
        {
          const int64_t body_start = i + 2;
          int64_t body_end = source.size();
          bool found_end = false;
          for (int64_t j = body_start; (j + 1) < source.size(); j++)
          {
            if (source[j] == '*' && source[j + 1] == '/')
            {
              body_end = j;
              i = j + 2;
              found_end = true;
              break;
            }
          }
          if (!found_end)
          {
            r_error = "Unterminated GLSL block comment";
            return false;
          }

          Map<std::string, GLSLRawParamMeta> param_meta_by_name;
          Vector<GLSLPanelMeta> panels;
          bool is_meta_block = false;
          if (!parse_glsl_meta_block(source.substr(body_start, body_end - body_start),
            param_meta_by_name,
            panels,
            is_meta_block,
            r_error))
          {
            return false;
          }
          if (!is_meta_block)
          {
            continue;
          }

          std::string function_name;
          if (!find_glsl_meta_target_function_name(source.substr(i), function_name, r_error))
          {
            return false;
          }
          if (r_functions_with_meta.contains(function_name)) {
            r_error = "Only one GLSL meta block is supported per function";
            return false;
          }
          r_functions_with_meta.add(function_name);

          for (const auto& item : param_meta_by_name.items())
          {
            r_meta_by_key.add(make_glsl_meta_key(function_name, item.key), item.value);
          }
          if (!panels.is_empty())
          {
            r_panels_by_function.add(function_name, panels);
          }
          continue;
        }
        i++;
      }

      return true;
    }

    static bool parse_glsl_closure_block(const StringRef comment,
      GLSLRawClosureMeta& r_closure,
      bool& r_is_closure_block,
      std::string& r_error)
    {
      r_is_closure_block = false;
      std::stringstream stream{std::string(comment)};
      std::string line;
      bool header_seen = false;

      while (std::getline(stream, line))
      {
        std::string normalized = trim_copy(line);
        if (!normalized.empty() && normalized[0] == '*')
        {
          normalized = trim_copy(StringRef(normalized).drop_prefix(1));
        }
        if (normalized.empty())
        {
          continue;
        }

        if (!header_seen)
        {
          if (!StringRef(normalized).startswith("@glsl_closure"))
          {
            return true;
          }
          const StringRef suffix = StringRef(normalized).drop_prefix(13);
          const std::string options = trim_copy(suffix);
          if (options.size() < 2 || !StringRef(options).startswith("v1") ||
              (options.size() > 2 && !std::isspace(uchar(options[2]))))
          {
            r_error = "GLSL closure header must start with '@glsl_closure v1'";
            return false;
          }

          Map<std::string, std::string> assignments;
          if (!parse_glsl_meta_assignment_list(StringRef(options).drop_prefix(2), assignments, r_error))
          {
            return false;
          }
          for (const auto& item : assignments.items())
          {
            if (item.key == "label")
            {
              r_closure.label = item.value;
            }
            else if (item.key == "description")
            {
              r_closure.description = item.value;
            }
            else
            {
              r_error = "Unsupported GLSL closure header attribute '" + item.key + "'";
              return false;
            }
          }
          header_seen = true;
          r_is_closure_block = true;
          continue;
        }

        if (StringRef(normalized).startswith("@"))
        {
          r_error = "GLSL closure blocks do not support nested directives";
          return false;
        }

        const int64_t separator = StringRef(normalized).find(':');
        if (separator == StringRef::not_found)
        {
          r_error = "GLSL closure lines must use 'name: key=value' syntax";
          return false;
        }
        const std::string target = trim_copy(StringRef(normalized).substr(0, separator));
        const std::string attributes_text = trim_copy(StringRef(normalized).substr(separator + 1));
        if (target.empty() || attributes_text.empty())
        {
          r_error = "GLSL closure lines must define a target and at least one attribute";
          return false;
        }
        if (StringRef(target).find('.') != StringRef::not_found)
        {
          r_error = "GLSL closure item targets must use plain parameter names";
          return false;
        }

        Map<std::string, std::string> assignments;
        if (!parse_glsl_meta_assignment_list(attributes_text, assignments, r_error))
        {
          return false;
        }
        GLSLRawParamMeta meta;
        if (const GLSLRawParamMeta* existing = r_closure.items.lookup_ptr(target))
        {
          meta = *existing;
        }
        if (!merge_glsl_raw_param_meta(meta, assignments, r_error))
        {
          return false;
        }
        r_closure.items.add_overwrite(target, std::move(meta));
      }

      return true;
    }

    static bool extract_glsl_closures(const StringRef source,
      Map<std::string, GLSLRawClosureMeta>& r_closures_by_function,
      std::string& r_error)
    {
      Set<std::string> annotated_functions;
      for (int64_t i = 0; (i + 1) < source.size();)
      {
        if (source[i] == '/' && source[i + 1] == '/')
        {
          i += 2;
          while (i < source.size() && source[i] != '\n')
          {
            i++;
          }
          continue;
        }
        if (source[i] != '/' || source[i + 1] != '*')
        {
          i++;
          continue;
        }

        const int64_t body_start = i + 2;
        int64_t body_end = source.size();
        bool found_end = false;
        for (int64_t j = body_start; (j + 1) < source.size(); j++)
        {
          if (source[j] == '*' && source[j + 1] == '/')
          {
            body_end = j;
            i = j + 2;
            found_end = true;
            break;
          }
        }
        if (!found_end)
        {
          r_error = "Unterminated GLSL block comment";
          return false;
        }

        GLSLRawClosureMeta closure;
        bool is_closure_block = false;
        if (!parse_glsl_closure_block(source.substr(body_start, body_end - body_start),
                                      closure,
                                      is_closure_block,
                                      r_error))
        {
          return false;
        }
        if (!is_closure_block)
        {
          continue;
        }

        std::string function_name;
        if (!find_glsl_meta_target_function_name(source.substr(i), function_name, r_error))
        {
          r_error = "GLSL closure block must be placed directly above a function definition";
          return false;
        }
        if (!annotated_functions.add(function_name))
        {
          r_error = "Only one GLSL closure block is supported per function";
          return false;
        }
        r_closures_by_function.add(function_name, std::move(closure));
      }
      return true;
    }

    static bool parse_glsl_define_directive(const StringRef text,
      GLSLDefineMeta& r_define,
      std::string& r_error)
    {
      int64_t i = 0;
      while (i < text.size() && std::isspace(uchar(text[i])))
      {
        i++;
      }
      if (i >= text.size() || !is_identifier_start(text[i]))
      {
        r_error = "GLSL define name must be a valid identifier";
        return false;
      }
      const int64_t name_start = i;
      i++;
      while (i < text.size() && is_identifier_continue(text[i]))
      {
        i++;
      }
      r_define.name = std::string(text.substr(name_start, i - name_start));
      if (r_define.name.size() >= sizeof(NodeShaderGLSLDefineValue::name))
      {
        r_error = "GLSL define name '" + r_define.name + "' exceeds the " +
          std::to_string(sizeof(NodeShaderGLSLDefineValue::name) - 1) + " character limit";
        return false;
      }
      if (StringRef(r_define.name).startswith("gl_"))
      {
        r_error = "GLSL define name '" + r_define.name + "' uses the reserved 'gl_' prefix";
        return false;
      }

      while (i < text.size() && std::isspace(uchar(text[i])))
      {
        i++;
      }
      if (i >= text.size() || !is_identifier_start(text[i]))
      {
        r_error = "GLSL define '" + r_define.name + "' is missing its type";
        return false;
      }
      const int64_t type_start = i;
      i++;
      while (i < text.size() && is_identifier_continue(text[i]))
      {
        i++;
      }
      const std::string type_name = std::string(text.substr(type_start, i - type_start));
      if (type_name == "bool")
      {
        r_define.type = SHD_GLSL_FUNCTION_DEFINE_BOOL;
      }
      else if (type_name == "int")
      {
        r_define.type = SHD_GLSL_FUNCTION_DEFINE_INT;
      }
      else
      {
        r_error = "Unsupported GLSL define type '" + type_name + "'";
        return false;
      }

      const std::string attributes_text = trim_copy(text.substr(i));
      if (attributes_text.empty())
      {
        r_error = "GLSL define '" + r_define.name + "' must specify default=...";
        return false;
      }

      Map<std::string, std::string> assignments;
      if (!parse_glsl_meta_assignment_list(attributes_text, assignments, r_error))
      {
        return false;
      }

      bool has_default = false;
      bool has_show_label = false;
      for (const auto& item : assignments.items())
      {
        const StringRef key = item.key;
        const StringRef value = item.value;
        if (key == "default")
        {
          has_default = true;
          if (r_define.type == SHD_GLSL_FUNCTION_DEFINE_BOOL)
          {
            bool bool_value = false;
            if (!parse_glsl_meta_bool_literal(value, bool_value, r_error))
            {
              return false;
            }
            r_define.default_value = bool_value ? 1 : 0;
          }
          else
          {
            if (!parse_glsl_meta_int_literal(value, r_define.default_value, r_error))
            {
              return false;
            }
          }
        }
        else if (key == "min")
        {
          if (r_define.type != SHD_GLSL_FUNCTION_DEFINE_INT)
          {
            r_error = "GLSL bool define '" + r_define.name + "' does not support min";
            return false;
          }
          int value_int = 0;
          if (!parse_glsl_meta_int_literal(value, value_int, r_error))
          {
            return false;
          }
          r_define.min_value = value_int;
        }
        else if (key == "max")
        {
          if (r_define.type != SHD_GLSL_FUNCTION_DEFINE_INT)
          {
            r_error = "GLSL bool define '" + r_define.name + "' does not support max";
            return false;
          }
          int value_int = 0;
          if (!parse_glsl_meta_int_literal(value, value_int, r_error))
          {
            return false;
          }
          r_define.max_value = value_int;
        }
        else if (key == "items")
        {
          if (r_define.type != SHD_GLSL_FUNCTION_DEFINE_INT)
          {
            r_error = "GLSL bool define '" + r_define.name + "' does not support items";
            return false;
          }
          if (!parse_glsl_int_choice_items(value, r_define.int_choices, r_error))
          {
            return false;
          }
        }
        else if (key == "show_label")
        {
          has_show_label = true;
          if (r_define.type != SHD_GLSL_FUNCTION_DEFINE_INT)
          {
            r_error = "GLSL bool define '" + r_define.name + "' does not support show_label";
            return false;
          }
          if (!parse_glsl_meta_bool_literal(value, r_define.int_choices_show_label, r_error))
          {
            return false;
          }
        }
        else if (key == "label")
        {
          r_define.label = std::string(value);
        }
        else if (key == "description")
        {
          r_define.description = std::string(value);
        }
        else
        {
          r_error = "Unsupported GLSL define attribute '" + std::string(key) + "'";
          return false;
        }
      }

      if (!has_default)
      {
        r_error = "GLSL define '" + r_define.name + "' must specify default=...";
        return false;
      }
      if (r_define.type == SHD_GLSL_FUNCTION_DEFINE_BOOL)
      {
        r_define.default_value = r_define.default_value != 0 ? 1 : 0;
      }
      else
      {
        if (has_show_label && r_define.int_choices.is_empty())
        {
          r_error = "GLSL int define '" + r_define.name + "' show_label requires items";
          return false;
        }
        if (!r_define.int_choices.is_empty())
        {
          if (r_define.min_value.has_value() || r_define.max_value.has_value())
          {
            r_error = "GLSL int define '" + r_define.name +
              "' cannot combine items with min or max";
            return false;
          }
          if (!glsl_int_choice_contains_value(r_define.int_choices, r_define.default_value))
          {
            r_error = "GLSL int define '" + r_define.name +
              "' default must be one of its items";
            return false;
          }
        }
        else if (r_define.min_value.has_value() && r_define.max_value.has_value() &&
          *r_define.min_value > *r_define.max_value)
        {
          r_error = "GLSL define '" + r_define.name + "' has min greater than max";
          return false;
        }
        if (r_define.int_choices.is_empty() && r_define.min_value.has_value())
        {
          r_define.default_value = std::max(r_define.default_value, *r_define.min_value);
        }
        if (r_define.int_choices.is_empty() && r_define.max_value.has_value())
        {
          r_define.default_value = std::min(r_define.default_value, *r_define.max_value);
        }
      }
      return true;
    }

    static bool parse_glsl_defines_header_options(const StringRef text,
      bool& r_panel_default_closed,
      bool& r_has_panel_default_closed,
      std::string& r_error)
    {
      const std::string header_text = trim_copy(text);
      if (header_text.empty())
      {
        return true;
      }

      std::string options_text = header_text;
      int64_t first_token_end = 0;
      while (first_token_end < options_text.size() &&
             !std::isspace(uchar(options_text[first_token_end])))
      {
        first_token_end++;
      }

      const StringRef first_token = StringRef(options_text).substr(0, first_token_end);
      if (first_token.startswith("v"))
      {
        const std::string version_text = std::string(first_token);
        if (version_text != "v1")
        {
          r_error = "Unsupported GLSL defines metadata version '" + version_text + "'";
          return false;
        }
        options_text = trim_copy(StringRef(options_text).substr(first_token_end));
      }

      if (options_text.empty())
      {
        return true;
      }

      Map<std::string, std::string> assignments;
      if (!parse_glsl_meta_assignment_list(options_text, assignments, r_error))
      {
        return false;
      }

      for (const auto& item : assignments.items())
      {
        const StringRef key = item.key;
        const StringRef value = item.value;
        if (key != "closed")
        {
          r_error = "Unsupported GLSL defines attribute '" + std::string(key) + "'";
          return false;
        }
        if (!parse_glsl_meta_bool_literal(value, r_panel_default_closed, r_error))
        {
          return false;
        }
        r_has_panel_default_closed = true;
      }

      return true;
    }

    static bool parse_glsl_defines_block(const StringRef comment,
      Vector<GLSLDefineMeta>& r_defines,
      bool& r_is_defines_block,
      bool& r_panel_default_closed,
      bool& r_has_panel_default_closed,
      std::string& r_error)
    {
      r_is_defines_block = false;
      r_panel_default_closed = false;
      r_has_panel_default_closed = false;
      std::stringstream stream{ std::string(comment) };
      std::string line;
      bool header_seen = false;

      while (std::getline(stream, line))
      {
        std::string normalized = trim_copy(line);
        if (!normalized.empty() && normalized[0] == '*')
        {
          normalized = trim_copy(StringRef(normalized).drop_prefix(1));
        }
        if (normalized.empty())
        {
          continue;
        }

        if (!header_seen)
        {
          if (!StringRef(normalized).startswith("@glsl_defines") ||
              (normalized.size() > 13 && !std::isspace(uchar(normalized[13]))))
          {
            return true;
          }
          if (!parse_glsl_defines_header_options(StringRef(normalized).drop_prefix(13),
                r_panel_default_closed,
                r_has_panel_default_closed,
                r_error))
          {
            return false;
          }
          header_seen = true;
          r_is_defines_block = true;
          continue;
        }

        if (StringRef(normalized).startswith("@define") &&
          (normalized.size() == 7 || std::isspace(uchar(normalized[7]))))
        {
          GLSLDefineMeta define;
          if (!parse_glsl_define_directive(StringRef(normalized).drop_prefix(7), define, r_error))
          {
            return false;
          }
          r_defines.append(define);
          continue;
        }

        if (StringRef(normalized).startswith("@"))
        {
          r_error = "Unsupported GLSL defines directive '" + normalized + "'";
          return false;
        }

        r_error = "GLSL defines lines must use '@define NAME bool|int key=value' syntax";
        return false;
      }

      return true;
    }

    static bool extract_glsl_defines(const StringRef source,
      Vector<GLSLDefineMeta>& r_defines,
      bool& r_panel_default_closed,
      std::string& r_error)
    {
      Set<std::string> define_names;
      r_panel_default_closed = false;
      std::optional<bool> explicit_panel_default_closed;
      for (int64_t i = 0; (i + 1) < source.size();)
      {
        if (source[i] == '/' && source[i + 1] == '*')
        {
          const int64_t body_start = i + 2;
          int64_t body_end = source.size();
          bool found_end = false;
          for (int64_t j = body_start; (j + 1) < source.size(); j++)
          {
            if (source[j] == '*' && source[j + 1] == '/')
            {
              body_end = j;
              i = j + 2;
              found_end = true;
              break;
            }
          }
          if (!found_end)
          {
            r_error = "Unterminated GLSL block comment";
            return false;
          }

          Vector<GLSLDefineMeta> block_defines;
          bool is_defines_block = false;
          bool block_panel_default_closed = false;
          bool block_has_panel_default_closed = false;
          if (!parse_glsl_defines_block(
                source.substr(body_start, body_end - body_start),
                block_defines,
                is_defines_block,
                block_panel_default_closed,
                block_has_panel_default_closed,
                r_error))
          {
            return false;
          }
          if (!is_defines_block)
          {
            continue;
          }
          if (block_has_panel_default_closed)
          {
            if (explicit_panel_default_closed.has_value() &&
                *explicit_panel_default_closed != block_panel_default_closed)
            {
              r_error = "Conflicting GLSL defines panel 'closed' values";
              return false;
            }
            explicit_panel_default_closed = block_panel_default_closed;
            r_panel_default_closed = block_panel_default_closed;
          }
          for (const GLSLDefineMeta& define : block_defines)
          {
            if (!define_names.add(define.name))
            {
              r_error = "Duplicate GLSL define '" + define.name + "'";
              return false;
            }
            r_defines.append(define);
          }
          continue;
        }
        i++;
      }
      return true;
    }

    static int clamp_glsl_define_value(const GLSLDefineMeta& define, const int value)
    {
      if (define.type == SHD_GLSL_FUNCTION_DEFINE_BOOL)
      {
        return value != 0 ? 1 : 0;
      }
      if (!define.int_choices.is_empty())
      {
        return glsl_int_choice_contains_value(define.int_choices, value) ? value :
                                                                           define.default_value;
      }
      int result = value;
      if (define.min_value.has_value())
      {
        result = std::max(result, *define.min_value);
      }
      if (define.max_value.has_value())
      {
        result = std::min(result, *define.max_value);
      }
      return result;
    }

    static const NodeShaderGLSLDefineValue* find_glsl_define_value(
      const NodeShaderGLSLFunction& storage,
      const GLSLDefineMeta& define)
    {
      for (const int i : IndexRange(storage.define_values_num))
      {
        const NodeShaderGLSLDefineValue& value = storage.define_values[i];
        if (value.type == define.type && define.name == value.name)
        {
          return &value;
        }
      }
      return nullptr;
    }

    static int glsl_define_value_or_default(const bNode& node, const GLSLDefineMeta& define)
    {
      const NodeShaderGLSLFunction& storage = node_storage(node);
      if (storage.define_values != nullptr)
      {
        if (const NodeShaderGLSLDefineValue* value = find_glsl_define_value(storage, define))
        {
          return clamp_glsl_define_value(define, value->value);
        }
      }
      return clamp_glsl_define_value(define, define.default_value);
    }

    static bool glsl_define_values_equal(const NodeShaderGLSLFunction& storage,
      const Span<GLSLDefineValueState> new_values)
    {
      if (storage.define_values_num != new_values.size())
      {
        return false;
      }
      if (storage.define_values_num > 0 && storage.define_values == nullptr)
      {
        return false;
      }
      for (const int i : new_values.index_range())
      {
        const NodeShaderGLSLDefineValue& current = storage.define_values[i];
        const GLSLDefineValueState& expected = new_values[i];
        if (!STREQ(current.name, expected.name) || current.type != expected.type ||
          current.value != expected.value)
        {
          return false;
        }
      }
      return true;
    }

    static void register_glsl_define_int_choices(
      NodeShaderGLSLDefineValue& value,
      const Span<GLSLFunctionParam::IntChoiceItem> choices)
    {
      if (choices.is_empty())
      {
        RNA_shader_node_glsl_define_value_choices_unregister(&value, 1);
        return;
      }

      Vector<int> values;
      Vector<const char*> labels;
      values.reserve(choices.size());
      labels.reserve(choices.size());
      for (const GLSLFunctionParam::IntChoiceItem& choice : choices)
      {
        values.append(choice.value);
        labels.append(choice.label.c_str());
      }
      RNA_shader_node_glsl_define_value_choices_register(
        &value, values.data(), labels.data(), int(choices.size()));
    }

    static void sync_glsl_define_choice_items(NodeShaderGLSLFunction& storage,
                                              const GLSLParseResult& parse_result)
    {
      if (storage.define_values == nullptr)
      {
        return;
      }
      for (const GLSLDefineMeta& define : parse_result.analysis->defines)
      {
        NodeShaderGLSLDefineValue* value = nullptr;
        for (const int i : IndexRange(storage.define_values_num))
        {
          NodeShaderGLSLDefineValue& candidate = storage.define_values[i];
          if (candidate.type == define.type && define.name == candidate.name)
          {
            value = &candidate;
            break;
          }
        }
        if (value == nullptr)
        {
          continue;
        }
        if (define.type == SHD_GLSL_FUNCTION_DEFINE_INT)
        {
          register_glsl_define_int_choices(*value, define.int_choices);
        }
        else
        {
          RNA_shader_node_glsl_define_value_choices_unregister(value, 1);
        }
      }
    }

    static void sync_glsl_define_values(bNode& node, const GLSLParseResult& parse_result)
    {
      NodeShaderGLSLFunction& storage = node_storage(node);
      if (!parse_result.analysis->defines_parsed)
      {
        RNA_shader_node_glsl_define_value_choices_unregister(storage.define_values,
                                                             storage.define_values_num);
        return;
      }

      Vector<GLSLDefineValueState> new_values;
      new_values.reserve(parse_result.analysis->defines.size());
      for (const GLSLDefineMeta& define : parse_result.analysis->defines)
      {
        GLSLDefineValueState value;
        STRNCPY(value.name, define.name.c_str());
        value.type = define.type;
        value.value = define.default_value;
        if (storage.define_values != nullptr)
        {
          if (const NodeShaderGLSLDefineValue* existing = find_glsl_define_value(storage, define))
          {
            value.value = existing->value;
          }
        }
        value.value = clamp_glsl_define_value(define, value.value);
        new_values.append(value);
      }

      if (glsl_define_values_equal(storage, new_values))
      {
        sync_glsl_define_choice_items(storage, parse_result);
        return;
      }

      RNA_shader_node_glsl_define_value_choices_unregister(storage.define_values,
                                                           storage.define_values_num);
      MEM_SAFE_DELETE(storage.define_values);
      storage.define_values_num = new_values.size();
      if (!new_values.is_empty())
      {
        storage.define_values = MEM_new_array<NodeShaderGLSLDefineValue>(
          storage.define_values_num, __func__);
        for (const int i : new_values.index_range())
        {
          NodeShaderGLSLDefineValue& dst = storage.define_values[i];
          const GLSLDefineValueState& src = new_values[i];
          STRNCPY(dst.name, src.name);
          dst.type = src.type;
          dst.value = src.value;
        }
      }
      else
      {
        storage.define_values = nullptr;
      }
      sync_glsl_define_choice_items(storage, parse_result);
    }

    static bool reset_glsl_define_values_to_defaults(bNode& node,
                                                     const GLSLParseResult& parse_result)
    {
      NodeShaderGLSLFunction& storage = node_storage(node);
      if (!parse_result.analysis->defines_parsed || parse_result.analysis->defines.is_empty())
      {
        return false;
      }

      sync_glsl_define_values(node, parse_result);

      bool changed = false;
      for (const GLSLDefineMeta& define : parse_result.analysis->defines)
      {
        NodeShaderGLSLDefineValue* value = nullptr;
        for (const int i : IndexRange(storage.define_values_num))
        {
          NodeShaderGLSLDefineValue& candidate = storage.define_values[i];
          if (candidate.type == define.type && define.name == candidate.name)
          {
            value = &candidate;
            break;
          }
        }
        if (value == nullptr)
        {
          continue;
        }

        const int default_value = clamp_glsl_define_value(define, define.default_value);
        if (value->value != default_value)
        {
          value->value = default_value;
          changed = true;
        }
        if (define.type == SHD_GLSL_FUNCTION_DEFINE_INT)
        {
          register_glsl_define_int_choices(*value, define.int_choices);
        }
        else
        {
          RNA_shader_node_glsl_define_value_choices_unregister(value, 1);
        }
      }
      return changed;
    }

    static bool set_glsl_int_socket_default_from_meta(bNodeSocket& socket,
      const int default_value)
    {
      if (socket.type != SOCK_INT || socket.default_value == nullptr)
      {
        return false;
      }
      bNodeSocketValueInt& value = *static_cast<bNodeSocketValueInt*>(socket.default_value);
      if (value.value == default_value)
      {
        return false;
      }
      value.value = default_value;
      return true;
    }

    static bool set_glsl_socket_default_from_meta(bNodeSocket& socket, const float4 default_value)
    {
      if (socket.default_value == nullptr)
      {
        return false;
      }

      switch (socket.type)
      {
        case SOCK_FLOAT: {
          bNodeSocketValueFloat& value = *static_cast<bNodeSocketValueFloat*>(
            socket.default_value);
          if (value.value == default_value.x)
          {
            return false;
          }
          value.value = default_value.x;
          return true;
        }
        case SOCK_BOOLEAN: {
          bNodeSocketValueBoolean& value = *static_cast<bNodeSocketValueBoolean*>(
            socket.default_value);
          const char default_bool = default_value.x != 0.0f;
          if (value.value == default_bool)
          {
            return false;
          }
          value.value = default_bool;
          return true;
        }
        case SOCK_VECTOR: {
          bNodeSocketValueVector& value = *static_cast<bNodeSocketValueVector*>(
            socket.default_value);
          const int dimensions = std::min(value.dimensions, 4);
          bool changed = false;
          for (const int i : IndexRange(dimensions))
          {
            if (value.value[i] != default_value[i])
            {
              value.value[i] = default_value[i];
              changed = true;
            }
          }
          return changed;
        }
        case SOCK_RGBA: {
          bNodeSocketValueRGBA& value = *static_cast<bNodeSocketValueRGBA*>(
            socket.default_value);
          const float4 color_default = default_value;
          bool changed = false;
          for (const int i : IndexRange(4))
          {
            if (value.value[i] != color_default[i])
            {
              value.value[i] = color_default[i];
              changed = true;
            }
          }
          return changed;
        }
        default:
          break;
      }

      return false;
    }

    static bool reset_glsl_input_defaults_to_meta(bNode& node, const GLSLParseResult& parse_result)
    {
      bool changed = false;
      for (const GLSLFunctionParam& param : parse_result.analysis->function.params)
      {
        if (!glsl_param_has_input_socket(param) || !param.meta.has_default_value ||
            glsl_boundary_type_is_sampler(param.type) || glsl_boundary_type_is_matrix(param.type))
        {
          continue;
        }

        if (bNodeSocket* socket = find_node_input_socket_by_identifier(node, param.identifier))
        {
          if (ELEM(param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt))
          {
            BLI_assert(param.meta.int_default_value.has_value());
            changed |= set_glsl_int_socket_default_from_meta(
              *socket, param.meta.int_default_value.value_or(0));
          }
          else
          {
            if (glsl_boundary_type_is_integer_vector(param.type)) {
              auto &data = *socket->default_value_typed<bNodeSocketValueIntVector>();
              for (const int i : IndexRange(param.dimensions)) {
                changed |= data.value[i] != param.meta.int_vector_default[i];
                data.value[i] = param.meta.int_vector_default[i];
              }
            }
            else {
              float4 value = param.meta.default_value;
              if (socket->type == SOCK_RGBA && param.dimensions == 3) {
                value.w = 1.0f;
              }
              changed |= set_glsl_socket_default_from_meta(*socket, value);
            }
          }
        }

        if (param.split_vec4)
        {
          if (bNodeSocket* w_socket = find_node_input_socket_by_identifier(
                node, make_split_vec4_w_socket_identifier(param.identifier)))
          {
            changed |= set_glsl_socket_default_from_meta(
              *w_socket, float4(param.meta.default_value.w));
          }
        }
      }
      return changed;
    }

    static std::string build_glsl_define_signature_key(const bNode& node,
      const Span<GLSLDefineMeta> defines)
    {
      std::stringstream ss;
      for (const GLSLDefineMeta& define : defines)
      {
        ss << define.name << ':' << define.type << '=' << glsl_define_value_or_default(node, define)
          << ';';
      }
      return ss.str();
    }

    static std::string build_glsl_define_meta_signature_key(
      const Span<GLSLDefineMeta> defines,
      const bool defines_panel_default_closed)
    {
      std::stringstream ss;
      if (!defines.is_empty())
      {
        ss << "defines_panel_closed=" << int(defines_panel_default_closed) << ';';
      }
      for (const GLSLDefineMeta& define : defines)
      {
        ss << define.name << '{';
        ss << "type=" << define.type << ';';
        ss << "default=" << define.default_value << ';';
        if (define.min_value.has_value())
        {
          ss << "min=" << *define.min_value << ';';
        }
        if (define.max_value.has_value())
        {
          ss << "max=" << *define.max_value << ';';
        }
        if (define.label.has_value())
        {
          ss << "label=" << *define.label << ';';
        }
        if (define.description.has_value())
        {
          ss << "description=" << *define.description << ';';
        }
        if (!define.int_choices.is_empty())
        {
          ss << "items=";
          for (const GLSLFunctionParam::IntChoiceItem& item : define.int_choices)
          {
            ss << item.value << ':' << item.label << '|';
          }
          ss << ';';
          ss << "show_label=" << int(define.int_choices_show_label) << ';';
        }
        ss << '}';
      }
      return ss.str();
    }

    static std::string build_glsl_define_block(const bNode& node,
      const Span<GLSLDefineMeta> defines)
    {
      std::stringstream ss;
      for (const GLSLDefineMeta& define : defines)
      {
        const int value = glsl_define_value_or_default(node, define);
        if (define.type == SHD_GLSL_FUNCTION_DEFINE_BOOL)
        {
          if (value != 0)
          {
            ss << "#define " << define.name << " 1\n";
          }
        }
        else
        {
          ss << "#define " << define.name << ' ' << value << "\n";
        }
      }
      return ss.str();
    }

    /* Resolve only conditions whose values are owned by this node/source. Unknown backend
     * macros remain intact for the GPU preprocessor. Keep byte offsets and line numbers stable. */
    static std::string specialize_glsl_static_branches(const bNode &node,
                                                       const StringRef source,
                                                       const Span<GLSLDefineMeta> defines)
    {
      Map<std::string, int64_t> values;
      Set<std::string> defined;
      for (const GLSLDefineMeta &item : defines) {
        const int value = glsl_define_value_or_default(node, item);
        values.add_overwrite(item.name, value);
        if (item.type != SHD_GLSL_FUNCTION_DEFINE_BOOL || value != 0) {
          defined.add(item.name);
        }
      }
      std::function<std::optional<int64_t>(std::string)> evaluate;
      evaluate = [&](std::string text) -> std::optional<int64_t> {
        text = trim_copy(text);
        if (text.empty()) {
          return std::nullopt;
        }
        if (text.front() == '(' && text.back() == ')') {
          int depth = 0;
          bool encloses = true;
          for (size_t i = 0; i + 1 < text.size(); i++) {
            depth += text[i] == '(' ? 1 : text[i] == ')' ? -1 : 0;
            if (depth == 0) {
              encloses = false;
              break;
            }
          }
          if (encloses) {
            return evaluate(text.substr(1, text.size() - 2));
          }
        }
        for (const StringRef op : {StringRef("||"),
                                   StringRef("&&"),
                                   StringRef("=="),
                                   StringRef("!="),
                                   StringRef(">="),
                                   StringRef("<="),
                                   StringRef(">"),
                                   StringRef("<")})
        {
          if (op == "==") {
            /* Leave chained comparisons and shifts to the backend preprocessor. */
            int depth = 0, comparisons = 0;
            for (size_t i = 0; i < text.size(); i++) {
              depth += text[i] == '(' ? 1 : text[i] == ')' ? -1 : 0;
              if (depth != 0) {
                continue;
              }
              if (text[i] == '<' || text[i] == '>' || text[i] == '=' ||
                  (text[i] == '!' && i + 1 < text.size() && text[i + 1] == '='))
              {
                comparisons++;
                if (i + 1 < text.size() && text[i + 1] == '=') {
                  i++;
                }
              }
            }
            if (comparisons > 1) {
              return std::nullopt;
            }
          }
          int depth = 0;
          for (size_t i = 0; i + op.size() <= text.size(); i++) {
            depth += text[i] == '(' ? 1 : text[i] == ')' ? -1 : 0;
            if (depth != 0 || StringRef(text).substr(i, op.size()) != op) {
              continue;
            }
            const auto a = evaluate(text.substr(0, i));
            const auto b = evaluate(text.substr(i + op.size()));
            if (!a || !b) {
              return std::nullopt;
            }
            if (op == "||") {
              return *a || *b;
            }
            if (op == "&&") {
              return *a && *b;
            }
            if (op == "==") {
              return *a == *b;
            }
            if (op == "!=") {
              return *a != *b;
            }
            if (op == ">=") {
              return *a >= *b;
            }
            if (op == "<=") {
              return *a <= *b;
            }
            if (op == ">") {
              return *a > *b;
            }
            return *a < *b;
          }
        }
        if (text.front() == '!') {
          const auto value = evaluate(text.substr(1));
          return value ? std::optional<int64_t>(!*value) : std::nullopt;
        }
        if (StringRef(text).startswith("defined(") || StringRef(text).startswith("defined ") ||
            StringRef(text).startswith("defined\t"))
        {
          std::string name = trim_copy(StringRef(text).substr(7));
          if (!name.empty() && name.front() == '(' && name.back() == ')') {
            name = trim_copy(StringRef(name).substr(1, name.size() - 2));
          }
          if (defined.contains(name)) {
            return 1;
          }
          return values.contains(name) ? std::optional<int64_t>(0) : std::nullopt;
        }
        if (const int64_t *value = values.lookup_ptr(text)) {
          return *value;
        }
        char *end = nullptr;
        errno = 0;
        const int64_t value = std::strtoll(text.c_str(), &end, 0);
        /* GLSL preprocessors do not all evaluate wide/unsigned literals like host int64_t.
         * Leave those expressions intact rather than choosing a potentially different branch. */
        if (errno != ERANGE && end != text.c_str() && *end == '\0' && value >= INT_MIN &&
            value <= INT_MAX)
        {
          return value;
        }
        return std::nullopt;
      };
      struct Line {
        size_t start, end;
        std::string directive, argument;
      };
      Vector<Line> lines;
      std::string result(source);
      for (size_t pos = 0; pos < result.size();) {
        const size_t newline = result.find('\n', pos);
        const size_t end = newline == std::string::npos ? result.size() : newline + 1;
        std::string text = trim_copy(StringRef(result).substr(pos, end - pos));
        Line line{pos, end, {}, {}};
        if (!text.empty() && text[0] == '#') {
          text = trim_copy(StringRef(text).substr(1));
          size_t split = text.find_first_of(" \t(");
          line.directive = text.substr(0, split);
          if (split != std::string::npos) {
            line.argument = trim_copy(StringRef(text).substr(split));
          }
        }
        lines.append(std::move(line));
        pos = end;
      }
      auto blank = [&](int begin, int end) {
        for (int i = begin; i < end; i++) {
          for (size_t c = lines[i].start; c < lines[i].end; c++) {
            if (result[c] != '\n' && result[c] != '\r') {
              result[c] = ' ';
            }
          }
        }
      };
      std::function<void(int, int)> process;
      process = [&](int begin, int end) {
        for (int i = begin; i < end; i++) {
          const Line &line = lines[i];
          if (line.directive == "define") {
            const size_t split = line.argument.find_first_of(" \t(");
            const std::string name = line.argument.substr(0, split);
            defined.add(name);
            values.remove(name);
            if (split != std::string::npos && line.argument[split] != '(') {
              /* Macro replacements are expanded at use time. Never cache an alias/expression
               * here: a referenced macro can be redefined after this directive. */
              const std::string replacement = trim_copy(StringRef(line.argument).substr(split));
              char *end = nullptr;
              errno = 0;
              const int64_t value = std::strtoll(replacement.c_str(), &end, 0);
              if (errno != ERANGE && end != replacement.c_str() && *end == '\0' &&
                  value >= INT_MIN && value <= INT_MAX)
              {
                values.add_overwrite(name, value);
              }
            }
            continue;
          }
          if (line.directive == "undef") {
            defined.remove(line.argument);
            values.add_overwrite(line.argument, 0);
            continue;
          }
          if (line.directive != "if" && line.directive != "ifdef" && line.directive != "ifndef") {
            continue;
          }
          Vector<int> branches = {i};
          int depth = 1, finish = i + 1;
          for (; finish < end; finish++) {
            const std::string &directive = lines[finish].directive;
            if (directive == "if" || directive == "ifdef" || directive == "ifndef") {
              depth++;
            }
            else if (directive == "endif") {
              if (--depth == 0) {
                break;
              }
            }
            else if (depth == 1 && (directive == "else" || directive == "elif")) {
              branches.append(finish);
            }
          }
          if (finish == end) {
            return;
          }
          int chosen = -1;
          bool known = true;
          for (int branch : branches) {
            const Line &head = lines[branch];
            std::optional<int64_t> condition;
            if (head.directive == "else") {
              condition = 1;
            }
            else if (head.directive == "ifdef" || head.directive == "ifndef") {
              condition = evaluate("defined(" + head.argument + ")");
              if (condition && head.directive == "ifndef") {
                condition = !*condition;
              }
            }
            else {
              condition = evaluate(head.argument);
            }
            if (!condition) {
              known = false;
              break;
            }
            if (*condition) {
              chosen = branch;
              break;
            }
          }
          if (known) {
            branches.append(finish);
            for (int b = 0; b + 1 < branches.size(); b++) {
              const int head = branches[b], next = branches[b + 1];
              blank(head, head + 1);
              if (head == chosen) {
                process(head + 1, next);
              }
              else {
                blank(head + 1, next);
              }
            }
            blank(finish, finish + 1);
          }
          else {
            /* A conditional definition may change later conditions; do not guess its value. */
            for (int j = i + 1; j < finish; j++) {
              if (lines[j].directive == "define" || lines[j].directive == "undef") {
                const std::string name = lines[j].argument.substr(
                    0, lines[j].argument.find_first_of(" \t("));
                values.remove(name);
                defined.remove(name);
              }
            }
          }
          i = finish;
        }
      };
      process(0, lines.size());
      return result;
    }

    static bool validate_glsl_define_name_collisions(const Span<GLSLDefineMeta> defines,
      const Span<std::string> function_names,
      const Span<std::string> global_names,
      std::string& r_error)
    {
      Set<std::string> top_level_names;
      for (const std::string& name : function_names)
      {
        top_level_names.add(name);
      }
      for (const std::string& name : global_names)
      {
        top_level_names.add(name);
      }
      for (const GLSLDefineMeta& define : defines)
      {
        if (define.name == "sample2D")
        {
          r_error = "GLSL define name 'sample2D' is reserved by GLSL Function";
          return false;
        }
        if (top_level_names.contains(define.name))
        {
          r_error = "GLSL define '" + define.name +
            "' conflicts with a top-level function or global name";
          return false;
        }
      }
      return true;
    }

    static bool parse_glsl_meta_float_literal(const StringRef text,
      float& r_value,
      std::string& r_error)
    {
      const std::string trimmed = trim_copy(text);
      if (trimmed.empty())
      {
        r_error = "GLSL meta float value cannot be empty";
        return false;
      }

      char* end = nullptr;
      errno = 0;
      const float value = std::strtof(trimmed.c_str(), &end);
      if (end == trimmed.c_str() || trim_copy(end).size() != 0)
      {
        r_error = "Could not parse GLSL meta float value '" + trimmed + "'";
        return false;
      }
      if (errno == ERANGE || !std::isfinite(value))
      {
        r_error = "GLSL meta float value '" + trimmed + "' is outside the finite float range";
        return false;
      }
      r_value = value;
      return true;
    }

    static bool parse_glsl_meta_uint_literal(const StringRef text, int &value, std::string &error)
    {
      std::string literal = trim_copy(text);
      if (!literal.empty() && ELEM(literal.back(), 'u', 'U')) {
        literal.pop_back();
      }
      /* Larger uint literals stay GLSL expressions, beyond the RNA integer range. */
      return parse_glsl_meta_int_literal(literal, value, error) && value >= 0;
    }

    template<typename T>
    static bool parse_glsl_meta_vector_default(const StringRef text,
      const int dimensions,
      T& r_value,
      std::string& r_error,
      const GLSLBoundaryType type = GLSLBoundaryType::Vec3)
    {
      const std::string trimmed = trim_copy(text);
      std::string prefix = "vec" + std::to_string(dimensions);
      if constexpr (std::is_same_v<T, int4>) {
        prefix = (glsl_boundary_type_is_unsigned_integer_vector(type) ? "u" :
                  glsl_boundary_type_is_boolean_vector(type) ? "b" : "i") + prefix;
      }
      if (!StringRef(trimmed).startswith(prefix) || !StringRef(trimmed).endswith(")"))
      {
        r_error = "GLSL meta vector defaults must use " + prefix + "(...)";
        return false;
      }

      const StringRef args_text = StringRef(trimmed).substr(prefix.size());
      if (args_text.size() < 2 || args_text[0] != '(' || args_text[args_text.size() - 1] != ')')
      {
        r_error = "Malformed GLSL meta vector constructor";
        return false;
      }

      Vector<std::string> args;
      int paren_depth = 0;
      int64_t arg_start = 1;
      for (int64_t i = 1; i < args_text.size() - 1; i++)
      {
        const char c = args_text[i];
        if (c == '(')
        {
          paren_depth++;
        }
        else if (c == ')')
        {
          paren_depth = std::max(paren_depth - 1, 0);
        }
        else if (c == ',' && paren_depth == 0)
        {
          args.append(trim_copy(args_text.substr(arg_start, i - arg_start)));
          arg_start = i + 1;
        }
      }
      args.append(trim_copy(args_text.substr(arg_start, args_text.size() - 1 - arg_start)));

      if (!(args.size() == 1 || args.size() == dimensions))
      {
        r_error = "GLSL meta vector defaults must provide either one scalar or " +
          std::to_string(dimensions) + " scalars";
        return false;
      }

      for (const int i : IndexRange(dimensions)) {
        const std::string &arg = args[args.size() == 1 ? 0 : i];
        if constexpr (std::is_same_v<T, float4>) {
          if (!parse_glsl_meta_float_literal(arg, r_value[i], r_error)) {
            return false;
          }
        }
        else if (glsl_boundary_type_is_boolean_vector(type)) {
          bool value;
          if (!parse_glsl_meta_bool_literal(arg, value, r_error)) {
            return false;
          }
          r_value[i] = int(value);
        }
        else if (glsl_boundary_type_is_unsigned_integer_vector(type)) {
          if (!parse_glsl_meta_uint_literal(arg, r_value[i], r_error)) {
            return false;
          }
        }
        else if (!parse_glsl_meta_int_literal(arg, r_value[i], r_error)) {
          return false;
        }
      }
      return true;
    }

    static bool parse_glsl_meta_subtype(const StringRef text,
      const GLSLBoundaryType type,
      PropertySubType& r_subtype,
      std::string& r_error)
    {
      std::string name = lowercase_copy(trim_copy(text));
      if (StringRef(name).startswith("prop_"))
      {
        name = name.substr(5);
      }

      if (type == GLSLBoundaryType::Float)
      {
        if (name == "none")
        {
          r_subtype = PROP_NONE;
        }
        else if (name == "unsigned")
        {
          r_subtype = PROP_UNSIGNED;
        }
        else if (name == "percentage")
        {
          r_subtype = PROP_PERCENTAGE;
        }
        else if (name == "factor")
        {
          r_subtype = PROP_FACTOR;
        }
        else if (name == "mass")
        {
          r_subtype = PROP_MASS;
        }
        else if (name == "angle")
        {
          r_subtype = PROP_ANGLE;
        }
        else if (name == "time")
        {
          r_subtype = PROP_TIME;
        }
        else if (name == "time_absolute")
        {
          r_subtype = PROP_TIME_ABSOLUTE;
        }
        else if (name == "distance")
        {
          r_subtype = PROP_DISTANCE;
        }
        else if (name == "wavelength")
        {
          r_subtype = PROP_WAVELENGTH;
        }
        else
        {
          r_error = "Unsupported GLSL meta float subtype '" + std::string(text) + "'";
          return false;
        }
        return true;
      }

      if (!ELEM(type, GLSLBoundaryType::Vec2, GLSLBoundaryType::Vec3, GLSLBoundaryType::Vec4))
      {
        r_error = "GLSL meta subtype is only supported for float and vec* inputs";
        return false;
      }

      if (name == "none")
      {
        r_subtype = PROP_NONE;
      }
      else if (name == "factor")
      {
        r_subtype = PROP_FACTOR;
      }
      else if (name == "percentage")
      {
        r_subtype = PROP_PERCENTAGE;
      }
      else if (name == "translation")
      {
        r_subtype = PROP_TRANSLATION;
      }
      else if (name == "direction")
      {
        r_subtype = PROP_DIRECTION;
      }
      else if (name == "velocity")
      {
        r_subtype = PROP_VELOCITY;
      }
      else if (name == "acceleration")
      {
        r_subtype = PROP_ACCELERATION;
      }
      else if (name == "euler")
      {
        r_subtype = PROP_EULER;
      }
      else if (name == "xyz")
      {
        r_subtype = PROP_XYZ;
      }
      else if (name == "color")
      {
        if (!ELEM(type, GLSLBoundaryType::Vec3, GLSLBoundaryType::Vec4))
        {
          r_error = "GLSL meta vector subtype 'color' requires vec3 or vec4";
          return false;
        }
        r_subtype = PROP_COLOR;
      }
      else
      {
        r_error = "Unsupported GLSL meta vector subtype '" + std::string(text) + "'";
        return false;
      }
      return true;
    }

    static bool apply_glsl_meta_to_param(const GLSLRawParamMeta& raw_meta,
      GLSLFunctionParam& r_param,
      std::string& r_error)
    {
      if (!raw_meta.has_any())
      {
        return true;
      }
      if (!glsl_param_has_input_socket(r_param))
      {
        if (glsl_param_has_output_socket(r_param) && raw_meta.has_only_output_supported_meta(r_param.type))
        {
          r_param.meta.label = raw_meta.label;
          if (raw_meta.subtype) {
            r_param.meta.subtype = PROP_COLOR;
          }
          return true;
        }
        r_error = "GLSL meta outputs only support label and vec4 subtype=color";
        return false;
      }
      if (glsl_boundary_type_is_sampler(r_param.type))
      {
        if (raw_meta.has_sampler_unsupported_meta())
        {
          r_error =
            "GLSL meta default, min, max, hide_value, and subtype are not supported for "
            "sampler parameters";
          return false;
        }
        if (raw_meta.description.has_value())
        {
          r_param.meta.description = *raw_meta.description;
        }
        if (raw_meta.label.has_value())
        {
          r_param.meta.label = *raw_meta.label;
        }
        if (raw_meta.panel_name.has_value())
        {
          r_param.meta.panel_name = *raw_meta.panel_name;
        }
        return true;
      }

      if (raw_meta.items.has_value())
      {
        if (r_param.type != GLSLBoundaryType::Int)
        {
          r_error = "GLSL meta items is only supported for int inputs";
          return false;
        }
        if (raw_meta.min_value.has_value() || raw_meta.max_value.has_value())
        {
          r_error = "GLSL meta int items cannot be combined with min or max";
          return false;
        }
        if (!parse_glsl_int_choice_items(*raw_meta.items, r_param.meta.int_choices, r_error))
        {
          return false;
        }
      }

      if (raw_meta.show_label.has_value())
      {
        if (!raw_meta.items.has_value())
        {
          r_error = "GLSL meta show_label requires int items";
          return false;
        }
        if (r_param.type != GLSLBoundaryType::Int)
        {
          r_error = "GLSL meta show_label is only supported for int items";
          return false;
        }
        if (!parse_glsl_meta_bool_literal(
              *raw_meta.show_label, r_param.meta.int_choices_show_label, r_error))
        {
          return false;
        }
      }

      if (raw_meta.default_value.has_value())
      {
        bool parsed_literal_default = false;
        if (r_param.type == GLSLBoundaryType::Float)
        {
          float literal_default = 0.0f;
          if (parse_glsl_meta_float_literal(*raw_meta.default_value, literal_default, r_error))
          {
            r_param.meta.default_value.x = literal_default;
            r_param.meta.has_default_value = true;
            parsed_literal_default = true;
          }
        }
        else if (r_param.type == GLSLBoundaryType::UInt) {
          int value;
          if (parse_glsl_meta_uint_literal(*raw_meta.default_value, value, r_error)) {
            r_param.meta.int_default_value = value;
            r_param.meta.has_default_value = true;
            parsed_literal_default = true;
          }
        }
        else if (glsl_boundary_type_is_integer_vector(r_param.type)) {
          if (parse_glsl_meta_vector_default(*raw_meta.default_value,
                                             r_param.dimensions,
                                             r_param.meta.int_vector_default,
                                             r_error,
                                             r_param.type))
          {
            r_param.meta.has_default_value = true;
            parsed_literal_default = true;
          }
        }
        else if (r_param.type == GLSLBoundaryType::Int)
        {
          int literal_default = 0;
          bool out_of_range = false;
          if (parse_glsl_meta_int_literal(
                *raw_meta.default_value, literal_default, r_error, &out_of_range))
          {
            r_param.meta.int_default_value = literal_default;
            r_param.meta.has_default_value = true;
            parsed_literal_default = true;
          }
          else if (out_of_range)
          {
            return false;
          }
        }
        else if (r_param.type == GLSLBoundaryType::Bool)
        {
          bool literal_default = false;
          if (parse_glsl_meta_bool_literal(*raw_meta.default_value, literal_default, r_error))
          {
            r_param.meta.default_value.x = literal_default ? 1.0f : 0.0f;
            r_param.meta.has_default_value = true;
            parsed_literal_default = true;
          }
        }
        else
        {
          float4 literal_default = float4(0.0f);
          if (parse_glsl_meta_vector_default(
            *raw_meta.default_value, r_param.dimensions, literal_default, r_error))
          {
            r_param.meta.default_value = literal_default;
            r_param.meta.has_default_value = true;
            parsed_literal_default = true;
          }
        }
        if (!parsed_literal_default)
        {
          if (raw_meta.items.has_value())
          {
            r_error = "GLSL meta int items require an integer literal default";
            return false;
          }
          r_param.meta.default_expression = trim_copy(*raw_meta.default_value);
          if (r_param.meta.default_expression->empty())
          {
            r_error = "GLSL meta default expression cannot be empty";
            return false;
          }
          /* Expression defaults are runtime values, so the inline socket value must stay hidden
           * and the wrapper injects the expression only when the input socket is not linked. */
          r_param.meta.hide_value = true;
          r_error.clear();
        }
      }

      if (raw_meta.items.has_value())
      {
        if (!r_param.meta.has_default_value || !r_param.meta.int_default_value.has_value())
        {
          r_error = "GLSL meta int items require default=...";
          return false;
        }
        if (!glsl_int_choice_contains_value(r_param.meta.int_choices,
              *r_param.meta.int_default_value))
        {
          r_error = "GLSL meta int default must be one of its items";
          return false;
        }
      }

      if (raw_meta.min_value.has_value())
      {
        if (ELEM(r_param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt))
        {
          int min_value = 0;
          if (!parse_glsl_meta_int_literal(*raw_meta.min_value, min_value, r_error))
          {
            return false;
          }
          r_param.meta.int_min_value = min_value;
        }
        else if (r_param.type == GLSLBoundaryType::Bool)
        {
          r_error = "GLSL meta min is not supported for bool inputs";
          return false;
        }
        else if (!parse_glsl_meta_float_literal(*raw_meta.min_value, r_param.meta.min_value, r_error))
        {
          return false;
        }
        r_param.meta.has_min = true;
      }

      if (raw_meta.max_value.has_value())
      {
        if (ELEM(r_param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt))
        {
          int max_value = 0;
          if (!parse_glsl_meta_int_literal(*raw_meta.max_value, max_value, r_error))
          {
            return false;
          }
          r_param.meta.int_max_value = max_value;
        }
        else if (r_param.type == GLSLBoundaryType::Bool)
        {
          r_error = "GLSL meta max is not supported for bool inputs";
          return false;
        }
        else if (!parse_glsl_meta_float_literal(*raw_meta.max_value, r_param.meta.max_value, r_error))
        {
          return false;
        }
        r_param.meta.has_max = true;
      }

      if (raw_meta.hide_value.has_value())
      {
        if (!parse_glsl_meta_bool_literal(*raw_meta.hide_value, r_param.meta.hide_value, r_error))
        {
          return false;
        }
      }

      if (r_param.meta.has_min && r_param.meta.has_max)
      {
        const bool invalid_range = ELEM(r_param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt) ?
          r_param.meta.int_min_value.value_or(0) > r_param.meta.int_max_value.value_or(0) :
          r_param.meta.min_value > r_param.meta.max_value;
        if (invalid_range)
        {
          r_error = "GLSL meta min cannot be greater than max";
          return false;
        }
      }

      if (raw_meta.subtype.has_value())
      {
        PropertySubType subtype = PROP_NONE;
        if (!parse_glsl_meta_subtype(*raw_meta.subtype, r_param.type, subtype, r_error))
        {
          return false;
        }
        r_param.meta.subtype = subtype;
      }

      if (raw_meta.description.has_value())
      {
        r_param.meta.description = *raw_meta.description;
      }

      if (raw_meta.label.has_value())
      {
        r_param.meta.label = *raw_meta.label;
      }

      if (raw_meta.panel_name.has_value())
      {
        r_param.meta.panel_name = *raw_meta.panel_name;
      }

      return true;
    }

    static std::string build_glsl_meta_signature_key(const GLSLFunctionDefinition& function)
    {
      std::stringstream ss;
      for (const GLSLPanelMeta& panel : function.panels)
      {
        ss << "panel{" << panel.name << ";closed=" << int(panel.default_closed) << '}';
      }
      for (const GLSLFunctionParam& param : function.params)
      {
        if (!param.meta.has_any())
        {
          continue;
        }
        ss << param.name << '{';
        if (param.meta.has_default_value)
        {
          ss << "default=";
          if (ELEM(param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt))
          {
            BLI_assert(param.meta.int_default_value.has_value());
            ss << param.meta.int_default_value.value_or(0);
          }
          else
          {
            for (const int i : IndexRange(std::max(param.dimensions, 1)))
            {
              if (i != 0)
              {
                ss << ',';
              }
              if (glsl_boundary_type_is_integer_vector(param.type)) {
                ss << param.meta.int_vector_default[i];
              }
              else {
                ss << param.meta.default_value[i];
              }
            }
          }
          ss << ';';
        }
        if (param.meta.default_expression.has_value())
        {
          ss << "default_expr=" << *param.meta.default_expression << ';';
        }
        if (param.meta.panel_name.has_value())
        {
          ss << "panel=" << *param.meta.panel_name << ';';
        }
        if (param.meta.description.has_value())
        {
          ss << "description=" << *param.meta.description << ';';
        }
        if (param.meta.label.has_value())
        {
          ss << "label=" << *param.meta.label << ';';
        }
        if (param.meta.has_min)
        {
          ss << "min=";
          if (ELEM(param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt))
          {
            BLI_assert(param.meta.int_min_value.has_value());
            ss << param.meta.int_min_value.value_or(0);
          }
          else
          {
            ss << param.meta.min_value;
          }
          ss << ';';
        }
        if (param.meta.has_max)
        {
          ss << "max=";
          if (ELEM(param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt))
          {
            BLI_assert(param.meta.int_max_value.has_value());
            ss << param.meta.int_max_value.value_or(0);
          }
          else
          {
            ss << param.meta.max_value;
          }
          ss << ';';
        }
        if (param.meta.hide_value)
        {
          ss << "hide_value=1;";
        }
        if (param.meta.subtype.has_value())
        {
          ss << "subtype=" << int(*param.meta.subtype) << ';';
        }
        if (!param.meta.int_choices.is_empty())
        {
          ss << "items=";
          for (const GLSLFunctionParam::IntChoiceItem& item : param.meta.int_choices)
          {
            ss << item.value << ':' << item.label << '|';
          }
          ss << ';';
          ss << "show_label=" << int(param.meta.int_choices_show_label) << ';';
        }
        ss << '}';
      }
      return ss.str();
    }

    static GLSLBundleField *find_bundle_field(GLSLBundleField &root, StringRef path)
    {
      GLSLBundleField *field = &root;
      while (!path.is_empty()) {
        const int64_t dot = path.find('.');
        const StringRef key = dot == StringRef::not_found ? path : path.substr(0, dot);
        GLSLBundleField *child = nullptr;
        for (GLSLBundleField &member : field->members) {
          if (member.name == key) {
            child = &member;
            break;
          }
        }
        if (!child || field->matrix) {
          return nullptr;
        }
        field = child;
        if (dot == StringRef::not_found) {
          break;
        }
        path = path.substr(dot + 1);
        if (path.is_empty()) {
          return nullptr;
        }
      }
      return field;
    }

    static void parse_bundle_matrix_literal(GLSLBundleField &field)
    {
      if (!field.default_expression) {
        return;
      }
      const std::string expression = trim_copy(*field.default_expression);
      const std::string prefix = field.type_name + "(";
      if (!StringRef(expression).startswith(prefix) || expression.back() != ')') {
        return;
      }
      const std::string body = expression.substr(prefix.size(),
                                                 expression.size() - prefix.size() - 1);
      Vector<std::string> arguments;
      int depth = 0;
      size_t start = 0;
      for (size_t i = 0; i < body.size(); i++) {
        depth += body[i] == '(';
        depth -= body[i] == ')';
        if (body[i] == ',' && depth == 0) {
          arguments.append(trim_copy(StringRef(body).substr(start, i - start)));
          start = i + 1;
        }
      }
      arguments.append(trim_copy(StringRef(body).substr(start)));
      const int n = field.members.size();
      Vector<float4> columns(n, float4(0.0f));
      std::string unused_error;
      if (arguments.size() == 1) {
        float diagonal;
        if (!parse_glsl_meta_float_literal(arguments[0], diagonal, unused_error)) {
          return;
        }
        for (int c = 0; c < n; c++) {
          columns[c][c] = diagonal;
        }
      }
      else if (arguments.size() == n) {
        for (int c = 0; c < n; c++) {
          if (!parse_glsl_meta_vector_default(arguments[c], n, columns[c], unused_error)) {
            return;
          }
        }
      }
      else if (arguments.size() == n * n) {
        for (int c = 0; c < n; c++) {
          for (int r = 0; r < n; r++) {
            if (!parse_glsl_meta_float_literal(arguments[c * n + r], columns[c][r], unused_error))
            {
              return;
            }
          }
        }
      }
      else {
        return;
      }
      field.literal_default = true;
      for (int c = 0; c < n; c++) {
        field.members[c].literal_default = true;
        field.members[c].default_value = columns[c];
      }
    }

    static bool apply_bundle_field_meta(const GLSLRawParamMeta &raw,
                                        GLSLBundleField &field,
                                        const bool output,
                                        std::string &error)
    {
      if (raw.items || raw.show_label || raw.hide_value) {
        error =
            "Bundle members support label, description, subtype, min/max and default; "
            "choice lists and hidden controls belong to source nodes or ordinary parameters";
        return false;
      }
      if (field.socket_type == SOCK_BOOLEAN && (raw.min_value || raw.max_value || raw.subtype)) {
        error = "Boolean bundle members support label, description and default only";
        return false;
      }
      if (raw.label) {
        field.label = *raw.label;
      }
      if (raw.description) {
        field.description = *raw.description;
      }
      const bool aggregate = field.socket_type == SOCK_BUNDLE && !field.matrix;
      if (aggregate) {
        if (raw.default_value || raw.min_value || raw.max_value || raw.subtype || raw.items ||
            raw.hide_value || raw.show_label)
        {
          error =
              "Struct metadata accepts label/description/panel; define defaults on individual "
              "members";
          return false;
        }
        return true;
      }
      if (output && (raw.default_value || raw.min_value || raw.max_value || raw.items ||
                     raw.hide_value || raw.show_label))
      {
        error = "Output bundle members accept label, description and subtype only";
        return false;
      }
      if (field.matrix) {
        if (raw.min_value || raw.max_value || raw.subtype || raw.items || raw.hide_value ||
            raw.show_label)
        {
          error = "Matrix bundle members accept label, description and default only";
          return false;
        }
        if (raw.default_value) {
          field.default_expression = trim_copy(*raw.default_value);
          parse_bundle_matrix_literal(field);
        }
        return true;
      }
      GLSLRawParamMeta scalar_raw = raw;
      const bool color = raw.subtype && *raw.subtype == "color" &&
                         ELEM(field.type_name, "vec3", "vec4");
      if (color) {
        scalar_raw.subtype.reset();
        field.socket_type = SOCK_RGBA;
      }
      GLSLFunctionParam scalar;
      scalar.name = field.name;
      scalar.type_name = field.type_name;
      scalar.type = glsl_boundary_type_from_name(field.type_name);
      scalar.dimensions = field.dimensions;
      if (!apply_glsl_meta_to_param(scalar_raw, scalar, error)) {
        return false;
      }
      if (raw.default_value) {
        field.default_expression = trim_copy(*raw.default_value);
      }
      field.literal_default = scalar.meta.has_default_value;
      field.default_value = scalar.meta.default_value;
      field.int_default = scalar.meta.int_default_value.value_or(0);
      field.int_min_value = scalar.meta.int_min_value;
      field.int_max_value = scalar.meta.int_max_value;
      if (scalar.meta.has_min) {
        field.min_value = scalar.meta.min_value;
      }
      if (scalar.meta.has_max) {
        field.max_value = scalar.meta.max_value;
      }
      field.subtype = scalar.meta.subtype.value_or(field.subtype);
      return true;
    }

    static bool apply_glsl_meta_to_function(const Map<std::string, GLSLRawParamMeta>& meta_by_key,
      const Map<std::string, Vector<GLSLPanelMeta>>& panels_by_function,
      GLSLFunctionDefinition& r_function,
      int& r_meta_hash,
      std::string& r_error)
    {
      if (const Vector<GLSLPanelMeta>* panels = panels_by_function.lookup_ptr(r_function.name))
      {
        r_function.panels = *panels;
      }

      Set<std::string> param_names;
      for (const GLSLFunctionParam& param : r_function.params)
      {
        param_names.add(param.name);
      }

      for (const auto& item : meta_by_key.items())
      {
        StringRef target_function;
        StringRef target_param;
        split_glsl_meta_key(item.key, target_function, target_param);
        if (!target_function.is_empty() && target_function != r_function.name)
        {
          continue;
        }
        const int64_t dot = target_param.find('.');
        const StringRef root_name = dot == StringRef::not_found ? target_param :
                                                                  target_param.substr(0, dot);
        GLSLBundleField *bundle = nullptr;
        bool bundle_output = false;
        if (item.value.version >= 2 && root_name == "return") {
          if (dot == StringRef::not_found && r_function.return_type == GLSLBoundaryType::Vec4) {
            GLSLFunctionParam result;
            result.type = r_function.return_type;
            result.qualifier = GLSLFunctionParam::Qualifier::Out;
            if (!apply_glsl_meta_to_param(item.value, result, r_error)) {
              return false;
            }
            r_function.return_meta = std::move(result.meta);
            continue;
          }
          bundle = r_function.return_bundle.get();
          bundle_output = true;
        }
        for (GLSLFunctionParam &param : r_function.params) {
          if (param.name == root_name && param.bundle) {
            bundle = param.bundle.get();
            bundle_output = glsl_param_has_output_socket(param);
          }
        }
        if (bundle) {
          if (item.value.panel_name && (bundle_output || dot != StringRef::not_found)) {
            r_error =
                "GLSL Meta panels apply to whole input parameters, not bundle members or outputs";
            return false;
          }
          if (dot != StringRef::not_found && item.value.version < 2) {
            r_error = "Bundle member metadata requires @glsl_meta v2";
            return false;
          }
          GLSLBundleField *field = dot == StringRef::not_found ?
                                       bundle :
                                       find_bundle_field(*bundle, target_param.substr(dot + 1));
          if (!field) {
            r_error = "Unknown bundle field '" + std::string(target_param) + "'";
            return false;
          }
          if (!apply_bundle_field_meta(item.value, *field, bundle_output, r_error)) {
            r_error = "For bundle field '" + std::string(target_param) + "': " + r_error;
            return false;
          }
          if (field->default_expression) {
            const Vector<GLSLToken> default_tokens = tokenize_glsl_source(
                *field->default_expression);
            for (int i = 0; i < default_tokens.size(); i++) {
              const GLSLToken &token = default_tokens[i];
              if (token.kind == GLSLToken::Kind::Identifier && param_names.contains(token.text) &&
                  (i == 0 || default_tokens[i - 1].punctuation != '.'))
              {
                r_error = "Default of bundle field '" + std::string(target_param) +
                          "' cannot reference function parameter '" + token.text + "'";
                return false;
              }
            }
          }
          continue;
        }
        if (!param_names.contains(std::string(target_param)))
        {
          r_error = "GLSL meta parameter '" + std::string(target_param) +
            "' was not found in function '" + r_function.name + "'";
          return false;
        }
      }

      for (GLSLFunctionParam& param : r_function.params)
      {
        if (param.bundle) {
          if (!param.bundle->label.empty()) {
            param.meta.label = param.bundle->label;
          }
          if (!param.bundle->description.empty()) {
            param.meta.description = param.bundle->description;
          }
          if (const GLSLRawParamMeta *raw = meta_by_key.lookup_ptr(
                  make_glsl_meta_key(r_function.name, param.name)))
          {
            param.meta.panel_name = raw->panel_name;
          }
          continue;
        }
        if (const GLSLRawParamMeta* function_meta = meta_by_key.lookup_ptr(
          make_glsl_meta_key(r_function.name, param.name)))
        {
          if (!apply_glsl_meta_to_param(*function_meta, param, r_error))
          {
            if (!r_error.empty())
            {
              r_error = "For parameter '" + param.name + "': " + r_error;
            }
            return false;
          }
        }
      }

      const std::string meta_signature = build_glsl_meta_signature_key(r_function);
      r_meta_hash = meta_signature.empty() ? 0 : int(BLI_ghashutil_strhash_p(meta_signature.c_str()));
      return true;
    }

    static bool validate_glsl_closure_socket_text(const StringRef value,
      const StringRef field,
      const StringRef helper_name,
      std::string& r_error)
    {
      constexpr int max_socket_text_bytes = sizeof(((bNodeSocket*)nullptr)->identifier) - 1;
      if (value.size() <= max_socket_text_bytes)
      {
        return true;
      }
      r_error = "GLSL closure " + std::string(field) + " for helper '" +
        std::string(helper_name) + "' exceeds the " + std::to_string(max_socket_text_bytes) +
        " byte socket limit";
      return false;
    }

    static bool glsl_closure_boundary_type_supported(const GLSLBoundaryType type)
    {
      return ELEM(type, GLSLBoundaryType::Float, GLSLBoundaryType::Int,
                  GLSLBoundaryType::UInt, GLSLBoundaryType::Bool) ||
             glsl_boundary_dimensions(type) != 0 || glsl_boundary_type_is_matrix(type);
    }

    static bool apply_glsl_closure_item_meta(const GLSLRawParamMeta& raw_meta,
      GLSLFunctionParam& r_param,
      const bool is_output,
      std::string& r_error)
    {
      if (raw_meta.items.has_value() || raw_meta.show_label.has_value() ||
          raw_meta.panel_name.has_value())
      {
        r_error = "GLSL closure items, show_label, and nested panels are not supported";
        return false;
      }

      if (!is_output)
      {
        if (raw_meta.default_value.has_value() || raw_meta.min_value.has_value() ||
            raw_meta.max_value.has_value() || raw_meta.hide_value.has_value())
        {
          r_error = "GLSL closure inputs only support label, description, and subtype=color";
          return false;
        }
      }
      else
      {
        if (raw_meta.default_value.has_value() || raw_meta.min_value.has_value() ||
            raw_meta.max_value.has_value() || raw_meta.hide_value.has_value())
        {
          r_error = "GLSL closure outputs only support label, description, and subtype";
          return false;
        }
      }

      if (raw_meta.subtype.has_value())
      {
        PropertySubType subtype = PROP_NONE;
        if (!parse_glsl_meta_subtype(*raw_meta.subtype, r_param.type, subtype, r_error))
        {
          return false;
        }
        if (!is_output && subtype != PROP_COLOR)
        {
          r_error = "GLSL closure inputs only support subtype=color";
          return false;
        }
        r_param.meta.subtype = subtype;
      }
      r_param.meta.label = raw_meta.label;
      r_param.meta.description = raw_meta.description;

      if (r_param.split_vec4 && r_param.meta.subtype.has_value())
      {
        r_error = "GLSL closure vec4 items do not support subtype in v1";
        return false;
      }
      return true;
    }

    static bool apply_glsl_closure_meta_to_function(const GLSLRawClosureMeta& raw_closure,
      GLSLFunctionDefinition& r_function,
      std::string& r_error)
    {
      if (!validate_glsl_closure_socket_text(
            "closure." + r_function.name, "identifier", r_function.name, r_error) ||
          (raw_closure.label.has_value() &&
           !validate_glsl_closure_socket_text(
             *raw_closure.label, "label", r_function.name, r_error)) ||
          (raw_closure.description.has_value() &&
           !validate_glsl_closure_socket_text(
             *raw_closure.description, "description", r_function.name, r_error)))
      {
        return false;
      }

      Set<std::string> item_names;
      if (r_function.return_type != GLSLBoundaryType::Void)
      {
        item_names.add("Result");
      }
      for (const GLSLFunctionParam& param : r_function.params)
      {
        if (!item_names.add(param.name))
        {
          r_error = "GLSL closure helper '" + r_function.name +
            "' has duplicate parameter name '" + param.name + "'";
          return false;
        }
        if (param.name == "Result")
        {
          r_error = "GLSL closure helper '" + r_function.name +
            "' uses reserved parameter name 'Result'";
          return false;
        }
        if (StringRef(param.name).startswith("npr_closure_callback_out_"))
        {
          r_error = "GLSL closure helper '" + r_function.name + "' parameter '" + param.name +
            "' uses the reserved callback wrapper prefix";
          return false;
        }
      }

      for (const auto& item : raw_closure.items.items())
      {
        if (!item_names.contains(item.key))
        {
          r_error = "GLSL closure item '" + item.key + "' was not found in helper '" +
            r_function.name + "'";
          return false;
        }
      }

      if (r_function.return_type != GLSLBoundaryType::Void)
      {
        if (!glsl_closure_boundary_type_supported(r_function.return_type))
        {
          r_error = "GLSL closure helper '" + r_function.name + "' has unsupported return type '" +
            r_function.return_type_name + "'";
          return false;
        }
        GLSLFunctionParam result_param;
        result_param.name = "Result";
        result_param.type = r_function.return_type;
        result_param.split_vec4 = r_function.split_return();
        result_param.type_name = r_function.return_type_name;
        result_param.dimensions = glsl_boundary_dimensions(r_function.return_type);
        result_param.qualifier = GLSLFunctionParam::Qualifier::Out;
        if (const GLSLRawParamMeta* result_meta = raw_closure.items.lookup_ptr("Result"))
        {
          if (!apply_glsl_closure_item_meta(*result_meta, result_param, true, r_error))
          {
            r_error = "For GLSL closure helper '" + r_function.name + "' Result: " + r_error;
            return false;
          }
        }
        r_function.return_meta = std::move(result_param.meta);
        if ((r_function.split_return() &&
             !validate_glsl_closure_socket_text(
               "Result.__w", "item key", r_function.name, r_error)) ||
            (r_function.return_meta.label.has_value() &&
             !validate_glsl_closure_socket_text(
               *r_function.return_meta.label, "item label", r_function.name, r_error)) ||
            (r_function.split_return() &&
             r_function.return_meta.label.has_value() &&
             !validate_glsl_closure_socket_text(
               make_split_vec4_w_socket_name(*r_function.return_meta.label),
               "generated item label",
               r_function.name,
               r_error)) ||
            (r_function.return_meta.description.has_value() &&
             !validate_glsl_closure_socket_text(
               *r_function.return_meta.description, "item description", r_function.name, r_error)))
        {
          return false;
        }
      }

      int output_count = r_function.return_type == GLSLBoundaryType::Void ? 0 : 1;
      for (GLSLFunctionParam& param : r_function.params)
      {
        if (param.is_array)
        {
          r_error = "GLSL closure helper '" + r_function.name + "' parameter '" + param.name +
            "' uses an unsupported array type";
          return false;
        }
        if (param.qualifier == GLSLFunctionParam::Qualifier::InOut)
        {
          r_error = "GLSL closure helper '" + r_function.name + "' parameter '" + param.name +
            "' uses the unsupported 'inout' qualifier";
          return false;
        }
        if (!glsl_closure_boundary_type_supported(param.type))
        {
          r_error = "GLSL closure helper '" + r_function.name + "' parameter '" + param.name +
            "' has unsupported type '" + param.type_name + "'";
          return false;
        }
        const bool is_output = param.qualifier == GLSLFunctionParam::Qualifier::Out;
        output_count += is_output ? 1 : 0;
        if (const GLSLRawParamMeta* item_meta = raw_closure.items.lookup_ptr(param.name))
        {
          if (!apply_glsl_closure_item_meta(*item_meta, param, is_output, r_error))
          {
            r_error = "For GLSL closure helper '" + r_function.name + "' item '" + param.name +
              "': " + r_error;
            return false;
          }
        }

        const std::string key_w = param.name + ".__w";
        if (!validate_glsl_closure_socket_text(param.name, "item key", r_function.name, r_error) ||
            (param.split_vec4 &&
             !validate_glsl_closure_socket_text(key_w, "item key", r_function.name, r_error)) ||
            (param.meta.label.has_value() &&
             !validate_glsl_closure_socket_text(
               *param.meta.label, "item label", r_function.name, r_error)) ||
            (param.split_vec4 && param.meta.label.has_value() &&
             !validate_glsl_closure_socket_text(make_split_vec4_w_socket_name(*param.meta.label),
                                                "generated item label",
                                                r_function.name,
                                                r_error)) ||
            (param.meta.description.has_value() &&
             !validate_glsl_closure_socket_text(
               *param.meta.description, "item description", r_function.name, r_error)))
        {
          return false;
        }
      }
      if (output_count == 0)
      {
        r_error = "GLSL closure helper '" + r_function.name + "' must have a return value or out parameter";
        return false;
      }
      return true;
    }

    static Vector<GLSLToken> tokenize_glsl_source(const StringRef source,
                                                const bool include_preprocessor)
    {
      Vector<GLSLToken> tokens;
      bool beginning_of_line = true;

      for (int64_t i = 0; i < source.size();)
      {
        const char c = source[i];

        if (c == '\n')
        {
          beginning_of_line = true;
          i++;
          continue;
        }
        if (std::isspace(uchar(c)))
        {
          i++;
          continue;
        }
        if (beginning_of_line && c == '#' && !include_preprocessor)
        {
          while (i < source.size() && source[i] != '\n')
          {
            i++;
          }
          continue;
        }

        beginning_of_line = false;

        if (ELEM(c, '\"', '\''))
        {
          const char quote = c;
          i++;
          while (i < source.size())
          {
            if (source[i] == '\\' && (i + 1) < source.size())
            {
              i += 2;
              continue;
            }
            if (source[i++] == quote)
            {
              break;
            }
          }
          continue;
        }

        if (is_identifier_start(c))
        {
          const int64_t start = i;
          i++;
          while (i < source.size() && is_identifier_continue(source[i]))
          {
            i++;
          }
          tokens.append(
            { GLSLToken::Kind::Identifier, std::string(source.substr(start, i - start)), '\0', start, i });
          continue;
        }

        if (strchr("(){}[],;=", c) != nullptr)
        {
          tokens.append({ GLSLToken::Kind::Punctuation, std::string(1, c), c, i, i + 1 });
        }
        i++;
      }

      return tokens;
    }

    static bool validate_glsl_closure_function_like_macros(
      const StringRef source,
      const Map<std::string, GLSLRawClosureMeta>& raw_closures,
      std::string& r_error)
    {
      if (raw_closures.is_empty())
      {
        return true;
      }

      struct MacroDefinition
      {
        std::string name;
        Set<std::string> parameter_names;
        Vector<std::string> replacement_identifiers;
      };
      Vector<MacroDefinition> macro_definitions;

      const auto parse_logical_line = [&](const StringRef line) {
        int64_t i = 0;
        while (i < line.size() && std::isspace(uchar(line[i])))
        {
          i++;
        }
        if (i >= line.size() || line[i] != '#')
        {
          return true;
        }
        i++;
        while (i < line.size() && std::isspace(uchar(line[i])))
        {
          i++;
        }
        const int64_t directive_start = i;
        while (i < line.size() && is_identifier_continue(line[i]))
        {
          i++;
        }
        if (line.substr(directive_start, i - directive_start) != "define")
        {
          return true;
        }
        while (i < line.size() && std::isspace(uchar(line[i])))
        {
          i++;
        }
        if (i >= line.size() || !is_identifier_start(line[i]))
        {
          return true;
        }
        const int64_t macro_name_start = i;
        i++;
        while (i < line.size() && is_identifier_continue(line[i]))
        {
          i++;
        }
        const std::string macro_name(line.substr(macro_name_start, i - macro_name_start));
        Set<std::string> parameter_names;
        if (i < line.size() && line[i] == '(')
        {
          const int64_t parameters_start = i + 1;
          int paren_depth = 1;
          i++;
          while (i < line.size() && paren_depth > 0)
          {
            if (line[i] == '(')
            {
              paren_depth++;
            }
            else if (line[i] == ')')
            {
              paren_depth--;
            }
            i++;
          }
          if (paren_depth != 0)
          {
            return true;
          }
          for (const GLSLToken& token :
               tokenize_glsl_source(line.substr(parameters_start, i - parameters_start - 1)))
          {
            if (token.kind == GLSLToken::Kind::Identifier)
            {
              parameter_names.add(token.text);
            }
          }
        }

        const StringRef replacement = line.substr(i);
        if (replacement.find("##") != StringRef::not_found)
        {
          r_error = "GLSL macro '" + macro_name +
            "' uses token pasting, which is not supported with GLSL closure callbacks";
          return false;
        }

        MacroDefinition definition;
        definition.name = macro_name;
        definition.parameter_names = std::move(parameter_names);
        for (const GLSLToken& token : tokenize_glsl_source(line.substr(i)))
        {
          if (token.kind == GLSLToken::Kind::Identifier &&
              !definition.parameter_names.contains(token.text))
          {
            definition.replacement_identifiers.append(token.text);
          }
        }
        macro_definitions.append(std::move(definition));
        return true;
      };

      std::stringstream stream{std::string(source)};
      std::string physical_line;
      std::string logical_line;
      while (std::getline(stream, physical_line))
      {
        int64_t content_end = physical_line.size();
        if (content_end > 0 && physical_line[content_end - 1] == '\r')
        {
          content_end--;
        }
        const bool continues = content_end > 0 && physical_line[content_end - 1] == '\\';
        const int64_t append_end = continues ? content_end - 1 : physical_line.size();
        logical_line.append(physical_line, 0, append_end);
        if (continues)
        {
          continue;
        }
        if (!parse_logical_line(logical_line))
        {
          return false;
        }
        logical_line.clear();
      }
      if (!logical_line.empty() && !parse_logical_line(logical_line))
      {
        return false;
      }

      const auto find_referenced_helper = [&](const MacroDefinition& root,
                                              std::string& r_helper_name) {
        Set<std::string> visited_macros;
        Vector<const MacroDefinition*> to_visit;
        to_visit.append(&root);
        while (!to_visit.is_empty())
        {
          const MacroDefinition& definition = *to_visit.pop_last();
          if (!visited_macros.add(definition.name))
          {
            continue;
          }
          for (const std::string& identifier : definition.replacement_identifiers)
          {
            if (raw_closures.contains(identifier))
            {
              r_helper_name = identifier;
              return true;
            }
            for (const MacroDefinition& candidate : macro_definitions)
            {
              if (candidate.name == identifier)
              {
                to_visit.append(&candidate);
              }
            }
          }
        }
        return false;
      };

      for (const MacroDefinition& definition : macro_definitions)
      {
        std::string helper_name;
        if (find_referenced_helper(definition, helper_name))
        {
          r_error = "GLSL macro '" + definition.name + "' references GLSL closure helper '" +
            helper_name + "', which is not supported";
          return false;
        }
      }
      return true;
    }

    static bool parse_glsl_preprocessor_directive_name(const StringRef line,
      std::string& r_directive)
    {
      int64_t i = 0;
      while (i < line.size() && std::isspace(uchar(line[i])))
      {
        i++;
      }
      if (i >= line.size() || line[i] != '#')
      {
        return false;
      }
      i++;
      while (i < line.size() && std::isspace(uchar(line[i])))
      {
        i++;
      }
      const int64_t directive_start = i;
      while (i < line.size() && is_identifier_continue(line[i]))
      {
        i++;
      }
      if (i == directive_start)
      {
        return false;
      }
      r_directive = std::string(line.substr(directive_start, i - directive_start));
      return true;
    }

    static bool glsl_preprocessor_directive_starts_conditional(const StringRef directive)
    {
      return directive == "if" || directive == "ifdef" || directive == "ifndef";
    }

    static Vector<GLSLSourceRange> find_top_level_conditional_preprocessor_ranges(
      const StringRef source)
    {
      Vector<GLSLSourceRange> ranges;
      Vector<int64_t> conditional_starts;
      int brace_depth = 0;

      for (int64_t line_start = 0; line_start < source.size();)
      {
        int64_t line_end = line_start;
        while (line_end < source.size() && source[line_end] != '\n')
        {
          line_end++;
        }

        const StringRef line = source.substr(line_start, line_end - line_start);
        std::string directive;
        const bool is_preprocessor_line = parse_glsl_preprocessor_directive_name(line, directive);
        if (is_preprocessor_line)
        {
          if (glsl_preprocessor_directive_starts_conditional(directive))
          {
            if (brace_depth == 0)
            {
              conditional_starts.append(line_start);
            }
          }
          else if (directive == "endif")
          {
            if (brace_depth == 0 && !conditional_starts.is_empty())
            {
              ranges.append({ conditional_starts.pop_last(), line_end });
            }
          }
        }
        else
        {
          for (int64_t i = line_start; i < line_end; i++)
          {
            if (source[i] == '{')
            {
              brace_depth++;
            }
            else if (source[i] == '}')
            {
              brace_depth = max_ii(0, brace_depth - 1);
            }
          }
        }

        line_start = line_end < source.size() ? line_end + 1 : line_end;
      }

      for (const int64_t start : conditional_starts)
      {
        ranges.append({ start, source.size() });
      }
      return ranges;
    }

    static bool glsl_source_position_is_in_ranges(const int64_t position,
      const Span<GLSLSourceRange> ranges)
    {
      for (const GLSLSourceRange& range : ranges)
      {
        if (position >= range.start && position < range.end)
        {
          return true;
        }
      }
      return false;
    }

    static bool validate_no_top_level_conditional_glsl_code(const StringRef source,
      const Vector<GLSLToken>& tokens,
      std::string& r_error)
    {
      const Vector<GLSLSourceRange> conditional_ranges =
        find_top_level_conditional_preprocessor_ranges(source);
      if (conditional_ranges.is_empty())
      {
        return true;
      }

      int brace_depth = 0;
      for (const GLSLToken& token : tokens)
      {
        if (brace_depth == 0 && glsl_source_position_is_in_ranges(token.source_start, conditional_ranges))
        {
          r_error =
            "Top-level GLSL declarations cannot be wrapped in #if/#ifdef blocks; move the macro "
            "branch inside a function body";
          return false;
        }
        if (token.kind != GLSLToken::Kind::Punctuation)
        {
          continue;
        }
        if (token.punctuation == '{')
        {
          brace_depth++;
        }
        else if (token.punctuation == '}')
        {
          brace_depth = max_ii(0, brace_depth - 1);
        }
      }

      return true;
    }

    static bool parse_glsl_parameter_tokens(const Span<GLSLToken> tokens,
      GLSLFunctionParam& r_param,
      std::string& r_error)
    {
      if (tokens.is_empty())
      {
        r_error = "Empty parameter declaration";
        return false;
      }

      Vector<const GLSLToken*> identifiers;
      bool has_out_qualifier = false;
      bool has_inout_qualifier = false;
      bool has_array_declarator = false;
      int array_bracket_depth = 0;

      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Punctuation && token.punctuation == '[')
        {
          has_array_declarator = true;
          array_bracket_depth++;
        }
        else if (token.kind == GLSLToken::Kind::Punctuation && token.punctuation == ']')
        {
          if (--array_bracket_depth < 0)
          {
            r_error = "Unmatched bracket in GLSL parameter declaration";
            return false;
          }
        }
        else if (array_bracket_depth == 0)
        {
          if (token.kind != GLSLToken::Kind::Identifier)
          {
            r_error = "Unsupported GLSL parameter syntax";
            return false;
          }
          identifiers.append(&token);
          has_out_qualifier |= token.text == "out";
          has_inout_qualifier |= token.text == "inout";
        }
      }

      if (array_bracket_depth != 0)
      {
        r_error = "Unmatched bracket in GLSL parameter declaration";
        return false;
      }
      if (has_out_qualifier && has_inout_qualifier)
      {
        r_error = "A parameter cannot be both 'out' and 'inout'";
        return false;
      }
      if (identifiers.size() == 1 && identifiers[0]->text == "void" && !has_array_declarator)
      {
        r_param = {};
        return true;
      }
      if (identifiers.size() < 2)
      {
        r_error = "Each parameter needs a type and a name";
        return false;
      }

      const GLSLToken& type_token = *identifiers[identifiers.size() - 2];
      const StringRef type_name = type_token.text;
      const StringRef param_name = identifiers.last()->text;
      GLSLBoundaryType boundary_type = glsl_boundary_type_from_name(type_name);
      if (boundary_type == GLSLBoundaryType::Unsupported) {
        boundary_type = GLSLBoundaryType::Struct;
      }

      r_param.type = boundary_type;
      if (has_inout_qualifier)
      {
        r_param.qualifier = GLSLFunctionParam::Qualifier::InOut;
      }
      else if (has_out_qualifier)
      {
        r_param.qualifier = GLSLFunctionParam::Qualifier::Out;
      }
      r_param.type_name = type_name;
      r_param.name = std::string(param_name);
      r_param.dimensions = glsl_boundary_dimensions(boundary_type);
      r_param.is_array = has_array_declarator;
      r_param.type_source_start = type_token.source_start;
      r_param.type_source_end = type_token.source_end;
      return true;
    }

    static bool parse_glsl_function_definition(const Vector<GLSLToken>& tokens,
      const int paren_index,
      const int closing_paren_index,
      GLSLFunctionDefinition& r_function,
      std::string& r_error)
    {
      if (paren_index < 2 || tokens[paren_index].punctuation != '(' ||
        tokens[closing_paren_index].punctuation != ')')
      {
        r_error = "Malformed GLSL function declaration";
        return false;
      }

      const GLSLToken& name_token = tokens[paren_index - 1];
      const GLSLToken& type_token = tokens[paren_index - 2];
      if (name_token.kind != GLSLToken::Kind::Identifier ||
        type_token.kind != GLSLToken::Kind::Identifier)
      {
        r_error = "Could not resolve function name and return type";
        return false;
      }

      r_function.name = name_token.text;
      r_function.return_type_name = type_token.text;
      r_function.return_type = glsl_boundary_type_from_name(type_token.text);
      if (r_function.return_type == GLSLBoundaryType::Unsupported) {
        r_function.return_type = GLSLBoundaryType::Struct;
      }
      Vector<GLSLToken> parameter_tokens;
      int parameter_depth = 0;
      for (int i = paren_index + 1; i < closing_paren_index; i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind == GLSLToken::Kind::Punctuation && token.punctuation == ',' &&
          parameter_depth == 0)
        {
          GLSLFunctionParam parameter;
          if (!parse_glsl_parameter_tokens(parameter_tokens, parameter, r_error))
          {
            return false;
          }
          if (parameter.type != GLSLBoundaryType::Unsupported)
          {
            r_function.params.append(parameter);
          }
          parameter_tokens.clear();
          continue;
        }
        if (token.kind == GLSLToken::Kind::Punctuation)
        {
          if (ELEM(token.punctuation, '(', '['))
          {
            parameter_depth++;
          }
          else if (ELEM(token.punctuation, ')', ']'))
          {
            parameter_depth--;
          }
        }
        parameter_tokens.append(token);
      }

      if (!parameter_tokens.is_empty())
      {
        GLSLFunctionParam parameter;
        if (!parse_glsl_parameter_tokens(parameter_tokens, parameter, r_error))
        {
          return false;
        }
        if (parameter.type != GLSLBoundaryType::Unsupported)
        {
          r_function.params.append(parameter);
        }
      }

      const int opening_brace_index = closing_paren_index + 1;
      if (opening_brace_index >= tokens.size() || tokens[opening_brace_index].kind != GLSLToken::Kind::Punctuation ||
        tokens[opening_brace_index].punctuation != '{')
      {
        r_error = "Could not resolve the GLSL function body";
        return false;
      }

      int brace_depth = 1;
      int closing_brace_index = -1;
      for (int i = opening_brace_index + 1; i < tokens.size(); i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind != GLSLToken::Kind::Punctuation)
        {
          continue;
        }
        if (token.punctuation == '{')
        {
          brace_depth++;
        }
        else if (token.punctuation == '}')
        {
          brace_depth--;
          if (brace_depth == 0)
          {
            closing_brace_index = i;
            break;
          }
        }
      }
      if (closing_brace_index == -1)
      {
        r_error = "Could not resolve the GLSL function body";
        return false;
      }
      r_function.body_token_start = opening_brace_index + 1;
      r_function.body_token_end = closing_brace_index - 1;
      r_function.body_source_start = tokens[opening_brace_index].source_end;
      r_function.body_source_end = tokens[closing_brace_index].source_start;

      return true;
    }

    static bool prepare_glsl_entry_interface(GLSLFunctionDefinition &function, std::string &r_error)
    {
      if (glsl_boundary_type_is_sampler(function.return_type)) {
        r_error = "The selected function cannot return a sampler";
        return false;
      }
      for (GLSLFunctionParam &param : function.params) {
        if (param.is_array) {
          r_error = "Array parameter '" + param.name + "' is not supported on the node interface";
          return false;
        }
        if (param.qualifier == GLSLFunctionParam::Qualifier::InOut) {
          r_error = "The 'inout' qualifier is not supported on the node interface for '" +
                    param.name + "'";
          return false;
        }
        if (param.type == GLSLBoundaryType::Void) {
          r_error = "Parameter '" + param.name + "' cannot have type void";
          return false;
        }
        const bool is_output = glsl_param_has_output_socket(param);
        if (is_output && glsl_boundary_type_is_sampler(param.type)) {
          r_error = "sampler parameters only support input qualifiers";
          return false;
        }
        param.identifier = make_socket_identifier(is_output ? "Out" : "In", param.name);
      }
      if (glsl_function_output_count(function) == 0) {
        r_error = "The selected function does not expose any node outputs";
        return false;
      }
      return true;
    }

    static Vector<std::string> find_top_level_glsl_function_names(const Vector<GLSLToken>& tokens)
    {
      Vector<std::string> names;
      int brace_depth = 0;

      brace_depth = 0;
      for (int i = 0; i < tokens.size(); i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind == GLSLToken::Kind::Punctuation)
        {
          if (token.punctuation == '{')
          {
            brace_depth++;
          }
          else if (token.punctuation == '}')
          {
            brace_depth = max_ii(0, brace_depth - 1);
          }
          else if (token.punctuation == '(' && brace_depth == 0 && i >= 2 &&
            tokens[i - 1].kind == GLSLToken::Kind::Identifier &&
            tokens[i - 2].kind == GLSLToken::Kind::Identifier)
          {
            int paren_depth = 1;
            int closing_paren_index = -1;
            for (int j = i + 1; j < tokens.size(); j++)
            {
              if (tokens[j].kind == GLSLToken::Kind::Punctuation)
              {
                if (tokens[j].punctuation == '(')
                {
                  paren_depth++;
                }
                else if (tokens[j].punctuation == ')')
                {
                  paren_depth--;
                  if (paren_depth == 0)
                  {
                    closing_paren_index = j;
                    break;
                  }
                }
              }
            }
            if (closing_paren_index == -1)
            {
              continue;
            }
            const int next_index = closing_paren_index + 1;
            if (next_index < tokens.size() && tokens[next_index].kind == GLSLToken::Kind::Punctuation &&
              tokens[next_index].punctuation == '{')
            {
              names.append(tokens[i - 1].text);
            }
          }
        }
      }
      return names;
    }

    static bool validate_top_level_glsl_declarations(const Vector<GLSLToken>& tokens,
      std::string& r_error)
    {
      int brace_depth = 0;
      Vector<std::string> statement_identifiers;

      auto reset_statement = [&]() { statement_identifiers.clear(); };
      auto validate_statement = [&]() -> bool
        {
          if (statement_identifiers.is_empty())
          {
            return true;
          }

          const StringRef first_identifier = statement_identifiers.first();
          if (first_identifier == "precision")
          {
            r_error = "Top-level precision declarations are not supported";
            return false;
          }
          if (first_identifier == "uniform")
          {
            r_error = "Top-level uniform declarations are not supported; expose them as function parameters";
            return false;
          }
          if (first_identifier == "layout")
          {
            r_error = "Top-level layout-qualified declarations are not supported";
            return false;
          }
          if (ELEM(first_identifier, "in", "out", "attribute", "varying", "buffer"))
          {
            r_error = "Top-level shader interface declarations are not supported";
            return false;
          }
          if (ELEM(first_identifier, "flat", "smooth", "noperspective", "centroid", "sample") &&
            (statement_identifiers.contains("in") || statement_identifiers.contains("out")))
          {
            r_error = "Top-level shader interface declarations are not supported";
            return false;
          }
          return true;
        };

      auto flush_statement = [&]() -> bool
        {
          if (!validate_statement())
          {
            return false;
          }
          reset_statement();
          return true;
        };

      for (int i = 0; i < tokens.size(); i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind == GLSLToken::Kind::Punctuation)
        {
          if (token.punctuation == '{')
          {
            brace_depth++;
            reset_statement();
          }
          else if (token.punctuation == '}')
          {
            brace_depth = max_ii(0, brace_depth - 1);
          }
          else if (token.punctuation == ';' && brace_depth == 0)
          {
            if (!flush_statement())
            {
              return false;
            }
          }
          continue;
        }

        if (brace_depth == 0 && token.kind == GLSLToken::Kind::Identifier)
        {
          if (i >= 2 && tokens[i - 1].kind == GLSLToken::Kind::Identifier &&
            tokens[i].kind == GLSLToken::Kind::Identifier && (i + 1) < tokens.size() &&
            tokens[i + 1].kind == GLSLToken::Kind::Punctuation && tokens[i + 1].punctuation == '(' &&
            !statement_identifiers.is_empty())
          {
            if (!flush_statement())
            {
              return false;
            }
          }
          statement_identifiers.append(token.text);
        }
      }

      if (brace_depth == 0 && !validate_statement())
      {
        return false;
      }

      return true;
    }

    static Vector<std::string> find_top_level_glsl_global_names(
      const Vector<GLSLToken>& tokens, const Span<std::string> function_names)
    {
      Set<std::string> function_name_set;
      for (const std::string& function_name : function_names)
      {
        function_name_set.add(function_name);
      }

      Set<std::string> global_name_set;
      Vector<std::string> global_names;
      int brace_depth = 0;
      int paren_depth = 0;
      int bracket_depth = 0;
      std::string last_identifier;
      bool last_identifier_is_function_name = false;

      auto flush_identifier = [&]()
        {
          if (last_identifier.empty())
          {
            return;
          }
          if (!last_identifier_is_function_name && !function_name_set.contains(last_identifier) &&
            global_name_set.add(last_identifier))
          {
            global_names.append(last_identifier);
          }
          last_identifier.clear();
          last_identifier_is_function_name = false;
        };

      for (int i = 0; i < tokens.size(); i++)
      {
        const GLSLToken& token = tokens[i];
        if (token.kind == GLSLToken::Kind::Punctuation)
        {
          switch (token.punctuation)
          {
          case '{':
            brace_depth++;
            flush_identifier();
            break;
          case '}':
            brace_depth = max_ii(0, brace_depth - 1);
            flush_identifier();
            break;
          case '(':
            if (brace_depth == 0 && paren_depth == 0 && bracket_depth == 0 && !last_identifier.empty())
            {
              last_identifier_is_function_name = true;
            }
            paren_depth++;
            break;
          case ')':
            paren_depth = max_ii(0, paren_depth - 1);
            break;
          case '[':
            bracket_depth++;
            break;
          case ']':
            bracket_depth = max_ii(0, bracket_depth - 1);
            break;
          case ',':
          case '=':
          case ';':
            if (brace_depth == 0 && paren_depth == 0 && bracket_depth == 0)
            {
              flush_identifier();
            }
            break;
          default:
            break;
          }
          continue;
        }

        if (brace_depth == 0 && paren_depth == 0 && bracket_depth == 0 &&
          token.kind == GLSLToken::Kind::Identifier)
        {
          last_identifier = token.text;
          last_identifier_is_function_name = false;
        }
      }

      return global_names;
    }

    static bool is_glsl_geometry_access_identifier(const StringRef identifier)
    {
      return ELEM(identifier,
        "glsl_position",
        "glsl_normal",
        "glsl_true_normal",
        "glsl_incoming");
    }

    static bool is_glsl_matrix_access_identifier(const StringRef identifier)
    {
      return ELEM(identifier,
                  "glsl_view_matrix",
                  "glsl_view_matrix_inverse",
                  "glsl_projection_matrix",
                  "glsl_projection_matrix_inverse",
                  "glsl_stencil_uv",
                  "glsl_view_projection_matrix",
                  "glsl_view_projection_matrix_inverse",
                  "glsl_model_matrix",
                  "glsl_model_matrix_inverse",
                  "glsl_model_view_matrix",
                  "glsl_model_view_projection_matrix",
                  "glsl_normal_matrix");
    }

    static bool glsl_expression_uses_identifier(const StringRef expression,
      bool (*predicate)(const StringRef identifier))
    {
      const Vector<GLSLToken> tokens = tokenize_glsl_source(expression);
      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Identifier && predicate(StringRef(token.text)))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_source_uses_geometry_access(const Vector<GLSLToken>& tokens)
    {
      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Identifier &&
            is_glsl_geometry_access_identifier(token.text))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_source_uses_matrix_access(const Vector<GLSLToken>& tokens)
    {
      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Identifier &&
            is_glsl_matrix_access_identifier(token.text))
        {
          return true;
        }
      }
      return false;
    }

    static bool is_glsl_lightprobe_access_identifier(const StringRef identifier)
    {
      return identifier == "glsl_ambient_lighting";
    }

    static bool glsl_source_uses_lightprobe_access(const Vector<GLSLToken>& tokens)
    {
      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Identifier &&
            is_glsl_lightprobe_access_identifier(token.text))
        {
          return true;
        }
      }
      return false;
    }

    static bool is_glsl_light_access_identifier(const StringRef identifier)
    {
      return identifier == "GLSLLight" || identifier == "glsl_light_count" ||
        identifier == "glsl_light_get" || identifier == "glsl_light_shadow" ||
        identifier.startswith("glsl_light_parameter_");
    }

    static bool is_glsl_light_access_deprecated_identifier(const StringRef identifier)
    {
      return identifier == "GLSL_LIGHT_FOREACH_BEGIN" || identifier == "GLSL_LIGHT_FOREACH_END" ||
        identifier == "glsl_light_color" || identifier == "glsl_light_vector" ||
        identifier == "glsl_light_distance" || identifier == "glsl_light_diffuse_power" ||
        identifier == "glsl_light_specular_power" || identifier == "glsl_light_surface_attenuation" ||
        identifier == "glsl_light_shadow_visibility" ||
        identifier == "glsl_light_diffuse_attenuation" ||
        identifier == "glsl_light_specular_attenuation";
    }

    /* Prove the common closed arithmetic / texture-sampling subset. Other valid GLSL
     * continues to use the full Forward receiver path. Check all local function bodies,
     * including free variable reads, rather than guessing from the entry-point name. */
    static bool glsl_shadow_independent(const GLSLSourceAnalysis &analysis)
    {
      const std::string &source = analysis.source;
      if (!analysis.all_functions_valid || !analysis.closure_callbacks.is_empty() ||
          !analysis.defines.is_empty() || source.find('#') != std::string::npos ||
          analysis.uses_eevee_light_access || analysis.uses_lightprobe_access ||
          analysis.uses_geometry_access || analysis.uses_matrix_access ||
          analysis.function.return_bundle)
      {
        return false;
      }
      for (const GLSLFunctionParam &param : analysis.function.params) {
        if (param.bundle || param.meta.default_expression) {
          return false;
        }
      }
      static const Set<std::string> types = {
          "void", "bool", "int", "uint", "float", "vec2", "vec3", "vec4", "ivec2", "ivec3",
          "ivec4", "uvec2", "uvec3", "uvec4", "bvec2", "bvec3", "bvec4", "mat2", "mat3",
          "mat4", "sampler2D", "sampler3D", "samplerCube"};
      static const Set<std::string> intrinsics = {
          "abs", "acos", "asin", "atan", "ceil", "clamp", "cos", "cross", "distance", "dot",
          "exp", "exp2", "floor", "fma", "fract", "inversesqrt", "length", "log", "log2",
          "max", "min", "mix", "mod", "normalize", "pow", "reflect", "round", "sign", "sin",
          "smoothstep", "sqrt", "step", "tan", "texture", "textureGrad", "textureLod",
          "textureSize", "texelFetch", "floatBitsToInt", "floatBitsToUint", "intBitsToFloat",
          "uintBitsToFloat", "dFdx", "dFdy", "fwidth"};
      static const Set<std::string> keywords = {
          "const", "in", "out", "inout", "return", "if", "else", "true", "false"};
      Vector<Set<StringRef>> scopes;
      scopes.append_as(); /* File constants. Function arguments and blocks have separate scopes. */
      const Span<GLSLToken> tokens = analysis.tokens;
      for (const int i : tokens.index_range()) {
        const GLSLToken &t = tokens[i];
        if (t.punctuation == '{') {
          scopes.append_as();
        }
        else if (t.punctuation == '}') {
          if (scopes.size() < 3) {
            return false;
          }
          scopes.remove_last();
          if (scopes.size() == 2) {
            scopes.remove_last(); /* End of function, discard its parameters. */
          }
        }
        if (t.kind != GLSLToken::Kind::Identifier || types.contains(t.text) ||
            keywords.contains(t.text))
        {
          continue;
        }
        /* The signature tokenizer omits arithmetic operators (e.g. x * (y + z)). */
        const size_t next = source.find_first_not_of(" \t\n\r\f\v", t.source_end);
        const bool call = next != std::string::npos && source[next] == '(';
        const bool declared = i > 0 && types.contains(tokens[i - 1].text) &&
                              source.find_first_not_of(" \t\n\r\f\v", tokens[i - 1].source_end) ==
                                  size_t(t.source_start);
        if (call) {
          if (std::ranges::find(analysis.function_names, t.text) != analysis.function_names.end()) {
            if (declared && scopes.size() == 1) {
              scopes.append_as();
            }
            continue;
          }
          if (intrinsics.contains(t.text)) {
            continue;
          }
          return false;
        }
        if (declared) {
          /* A declaration used as an unbraced control statement has a narrower scope. */
          int start = i - 1;
          while (start > 0 &&
                 STR_ELEM(tokens[start - 1].text.c_str(), "const", "in", "out", "inout")) {
            start--;
          }
          if (start > 0 &&
              (tokens[start - 1].punctuation == ')' || tokens[start - 1].text == "else")) {
            return false;
          }
          scopes.last().add(t.text);
          continue;
        }
        const char prev = t.source_start > 0 ? source[t.source_start - 1] : '\0';
        if (std::isdigit(uchar(prev)) ||
            (prev == '.' && t.text.size() <= 4 &&
             t.text.find_first_not_of("xyzwrgbastpq") == std::string::npos))
        {
          continue; /* Numeric suffix/exponent or a vector swizzle. */
        }
        if (std::ranges::none_of(scopes, [&](const auto &scope) { return scope.contains(t.text); })) {
          return false;
        }
      }
      return scopes.size() == 1;
    }

    static bool glsl_source_uses_eevee_light_access(const Vector<GLSLToken>& tokens)
    {
      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Identifier &&
          is_glsl_light_access_identifier(token.text))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_function_meta_uses_geometry_access(const GLSLFunctionDefinition& function)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (param.meta.default_expression.has_value() &&
          glsl_expression_uses_identifier(*param.meta.default_expression,
            is_glsl_geometry_access_identifier))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_function_meta_uses_matrix_access(const GLSLFunctionDefinition& function)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (param.meta.default_expression.has_value() &&
          glsl_expression_uses_identifier(*param.meta.default_expression,
            is_glsl_matrix_access_identifier))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_function_meta_uses_lightprobe_access(const GLSLFunctionDefinition& function)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (param.meta.default_expression.has_value() &&
          glsl_expression_uses_identifier(*param.meta.default_expression,
            is_glsl_lightprobe_access_identifier))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_function_meta_uses_eevee_light_access(const GLSLFunctionDefinition& function)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (param.meta.default_expression.has_value() &&
          glsl_expression_uses_identifier(*param.meta.default_expression,
            is_glsl_light_access_identifier))
        {
          return true;
        }
      }
      return false;
    }

    static bool glsl_source_uses_deprecated_eevee_light_access(const Vector<GLSLToken>& tokens,
      std::string& r_identifier)
    {
      for (const GLSLToken& token : tokens)
      {
        if (token.kind == GLSLToken::Kind::Identifier &&
          is_glsl_light_access_deprecated_identifier(token.text))
        {
          r_identifier = token.text;
          return true;
        }
      }
      return false;
    }

    static bool glsl_function_meta_uses_deprecated_eevee_light_access(
      const GLSLFunctionDefinition& function, std::string& r_identifier)
    {
      for (const GLSLFunctionParam& param : function.params)
      {
        if (!param.meta.default_expression.has_value())
        {
          continue;
        }
        const Vector<GLSLToken> tokens = tokenize_glsl_source(*param.meta.default_expression);
        for (const GLSLToken& token : tokens)
        {
          if (token.kind == GLSLToken::Kind::Identifier &&
            is_glsl_light_access_deprecated_identifier(token.text))
          {
            r_identifier = token.text;
            return true;
          }
        }
      }
      return false;
    }

    static bool find_glsl_function_definition(const Vector<GLSLToken>& tokens,
      const StringRef function_name,
      GLSLFunctionDefinition& r_function,
      std::string& r_error)
    {
      int brace_depth = 0;
      bool found_first_function = false;

      for (int i = 0; i < tokens.size(); i++)
      {
        const GLSLToken& token = tokens[i];

        if (token.kind == GLSLToken::Kind::Punctuation && token.punctuation == '{')
        {
          brace_depth++;
          continue;
        }
        if (token.kind == GLSLToken::Kind::Punctuation && token.punctuation == '}')
        {
          brace_depth = max_ii(0, brace_depth - 1);
          continue;
        }

        if (brace_depth != 0 || token.kind != GLSLToken::Kind::Punctuation || token.punctuation != '(' ||
          i < 2 || tokens[i - 1].kind != GLSLToken::Kind::Identifier ||
          tokens[i - 2].kind != GLSLToken::Kind::Identifier)
        {
          continue;
        }

        int paren_depth = 1;
        int closing_paren_index = -1;
        for (int j = i + 1; j < tokens.size(); j++)
        {
          if (tokens[j].kind == GLSLToken::Kind::Punctuation)
          {
            if (tokens[j].punctuation == '(')
            {
              paren_depth++;
            }
            else if (tokens[j].punctuation == ')')
            {
              paren_depth--;
              if (paren_depth == 0)
              {
                closing_paren_index = j;
                break;
              }
            }
          }
        }

        if (closing_paren_index == -1 || (closing_paren_index + 1) >= tokens.size() ||
          tokens[closing_paren_index + 1].kind != GLSLToken::Kind::Punctuation ||
          tokens[closing_paren_index + 1].punctuation != '{')
        {
          continue;
        }

        const StringRef candidate_name = tokens[i - 1].text;
        if (!function_name.is_empty() && candidate_name != function_name)
        {
          found_first_function = true;
          continue;
        }

        if (!parse_glsl_function_definition(tokens, i, closing_paren_index, r_function, r_error))
        {
          return false;
        }
        return true;
      }

      if (function_name.is_empty())
      {
        r_error = found_first_function ? "Could not parse the first GLSL function definition" :
          "No GLSL function definition was found";
      }
      else
      {
        r_error = "The selected function was not found in the source";
      }
      return false;
    }

    static bool collect_reachable_glsl_functions(const Vector<GLSLToken>& tokens,
      const Span<GLSLFunctionDefinition> functions,
      const GLSLFunctionDefinition& function,
      Set<std::string>& r_reachable,
      Set<std::string>& r_visiting,
      std::string& r_error)
    {
      if (r_visiting.contains(function.name))
      {
        r_error = "Recursive GLSL closure call graph detected at helper '" + function.name + "'";
        return false;
      }
      if (!r_reachable.add(function.name))
      {
        return true;
      }

      r_visiting.add(function.name);
      BLI_SCOPED_DEFER([&]() { r_visiting.remove(function.name); });
      for (int i = function.body_token_start; i <= function.body_token_end; i++)
      {
        if (tokens[i].kind != GLSLToken::Kind::Identifier || (i + 1) > function.body_token_end ||
            tokens[i + 1].kind != GLSLToken::Kind::Punctuation ||
            tokens[i + 1].punctuation != '(')
        {
          continue;
        }
        const GLSLFunctionDefinition* callee = find_glsl_function_definition_by_name(
          functions, tokens[i].text);
        if (callee == nullptr)
        {
          continue;
        }
        if (r_visiting.contains(callee->name))
        {
          r_error = "Recursive GLSL closure call graph detected between helper '" + function.name +
            "' and '" + callee->name + "'";
          return false;
        }
        if (!collect_reachable_glsl_functions(
              tokens, functions, *callee, r_reachable, r_visiting, r_error))
        {
          return false;
        }
      }
      return true;
    }

    static bool build_glsl_closure_callbacks(const Vector<GLSLToken>& tokens,
      const Span<std::string> function_names,
      const Map<std::string, GLSLRawClosureMeta>& raw_closures,
      const GLSLFunctionDefinition& entry_function,
      Vector<GLSLClosureCallback>& r_callbacks,
      std::string& r_error)
    {
      r_callbacks.clear();
      if (raw_closures.is_empty())
      {
        return true;
      }

      Map<std::string, int> definition_counts;
      for (const std::string& function_name : function_names)
      {
        definition_counts.add_or_modify(
          function_name, [](int* count) { *count = 1; }, [](int* count) { (*count)++; });
      }
      for (const std::string& function_name : function_names)
      {
        if (definition_counts.lookup(function_name) > 1)
        {
          r_error = "GLSL function '" + function_name +
            "' is overloaded or defined more than once";
          return false;
        }
      }
      for (const auto& item : raw_closures.items())
      {
        const int definition_count = definition_counts.lookup_default(item.key, 0);
        if (definition_count == 0)
        {
          r_error = "GLSL closure helper '" + item.key + "' was not found";
          return false;
        }
      }
      if (raw_closures.contains(entry_function.name))
      {
        r_error = "The exported GLSL function '" + entry_function.name +
          "' cannot be annotated as a closure helper";
        return false;
      }

      Vector<GLSLFunctionDefinition> functions;
      if (!find_all_top_level_glsl_function_definitions(
            tokens, function_names, functions, r_error))
      {
        return false;
      }

      Set<std::string> reachable;
      Set<std::string> visiting;
      const GLSLFunctionDefinition* parsed_entry = find_glsl_function_definition_by_name(
        functions, entry_function.name);
      if (parsed_entry == nullptr ||
          !collect_reachable_glsl_functions(
            tokens, functions, *parsed_entry, reachable, visiting, r_error))
      {
        if (r_error.empty())
        {
          r_error = "Could not build the GLSL closure call graph";
        }
        return false;
      }

      for (GLSLFunctionDefinition function : functions)
      {
        const GLSLRawClosureMeta* raw_closure = raw_closures.lookup_ptr(function.name);
        if (raw_closure == nullptr || !reachable.contains(function.name))
        {
          continue;
        }
        function.set_interface(entry_function.native_vectors);
        if (!apply_glsl_closure_meta_to_function(*raw_closure, function, r_error))
        {
          return false;
        }
        r_callbacks.append(
          {std::move(function), raw_closure->label, raw_closure->description});
      }
      return true;
    }

    static bool resolve_glsl_bundle_types(const Vector<GLSLToken> &tokens,
                                          GLSLFunctionDefinition &function,
                                          std::string &error)
    {
      if (function.return_type != GLSLBoundaryType::Struct &&
          std::none_of(function.params.begin(), function.params.end(), [](const auto &param) {
            return param.type == GLSLBoundaryType::Struct;
          }))
      {
        return true;
      }
      /* Bound expansion while constructing schemas, before a repeated nested type can grow
       * exponentially. The final per-side limit also includes ordinary parameters. */
      int expanded_values = 0;
      Map<std::string, Vector<int2>> definitions;
      int depth = 0;
      for (int i = 0; i < tokens.size(); i++) {
        if (depth == 0 && tokens[i].text == "struct" && i + 2 < tokens.size() &&
            tokens[i + 1].kind == GLSLToken::Kind::Identifier && tokens[i + 2].punctuation == '{')
        {
          int end = i + 3, braces = 1;
          for (; end < tokens.size(); end++) {
            braces += tokens[end].punctuation == '{';
            braces -= tokens[end].punctuation == '}';
            if (braces == 0) {
              break;
            }
          }
          definitions.lookup_or_add_default(tokens[i + 1].text).append(int2(i + 3, end));
        }
        depth += tokens[i].punctuation == '{';
        depth -= tokens[i].punctuation == '}';
      }
      Set<std::string> active_types;
      std::function<bool(StringRef, StringRef, int, GLSLBundleField &)> resolve;
      resolve = [&](StringRef type, StringRef path, int nesting, GLSLBundleField &field) {
        field.type_name = type;
        const GLSLBoundaryType builtin = glsl_boundary_type_from_name(type);
        if (builtin != GLSLBoundaryType::Unsupported) {
          expanded_values += glsl_boundary_type_is_matrix(builtin) ? glsl_matrix_columns(builtin) :
                                                                     1;
          if (expanded_values > MAX_SOCKET * 2) {
            error = "Bundle field '" + std::string(path) +
                    "' exceeds the bounded interface expansion limit";
            return false;
          }
        }
        field.dimensions = glsl_boundary_dimensions(builtin);
        switch (builtin) {
          case GLSLBoundaryType::Float:
            field.socket_type = SOCK_FLOAT;
            return true;
          case GLSLBoundaryType::Int:
            field.socket_type = SOCK_INT;
            return true;
          case GLSLBoundaryType::UInt:
            field.socket_type = SOCK_INT;
            field.subtype = PROP_UNSIGNED;
            return true;
          case GLSLBoundaryType::Bool:
            field.socket_type = SOCK_BOOLEAN;
            return true;
          case GLSLBoundaryType::Vec2:
          case GLSLBoundaryType::Vec3:
          case GLSLBoundaryType::Vec4:
            field.socket_type = SOCK_VECTOR;
            return true;
          case GLSLBoundaryType::IVec2:
          case GLSLBoundaryType::IVec3:
          case GLSLBoundaryType::IVec4:
            field.socket_type = SOCK_INT_VECTOR;
            return true;
          case GLSLBoundaryType::UVec2:
          case GLSLBoundaryType::UVec3:
          case GLSLBoundaryType::UVec4:
            field.socket_type = SOCK_INT_VECTOR;
            field.subtype = PROP_UNSIGNED;
            return true;
          case GLSLBoundaryType::BVec2:
          case GLSLBoundaryType::BVec3:
          case GLSLBoundaryType::BVec4:
            field.socket_type = SOCK_INT_VECTOR;
            field.subtype = PROP_BOOL_VECTOR;
            return true;
          case GLSLBoundaryType::Mat2:
          case GLSLBoundaryType::Mat3:
          case GLSLBoundaryType::Mat4: {
            field.socket_type = SOCK_BUNDLE;
            field.matrix = true;
            const int columns = glsl_matrix_columns(builtin);
            for (int c = 0; c < columns; c++) {
              GLSLBundleField column;
              column.name = "c" + std::to_string(c);
              column.type_name = "vec" + std::to_string(columns);
              column.socket_type = SOCK_VECTOR;
              column.dimensions = columns;
              field.members.append(std::move(column));
            }
            return true;
          }
          case GLSLBoundaryType::Unsupported:
            break;
          default:
            error = "Bundle field '" + std::string(path) + "' has unsupported type '" +
                    std::string(type) + "' (only pure data members are supported)";
            return false;
        }
        if (nesting >= 32) {
          error = "Bundle field '" + std::string(path) + "' exceeds the 32-level struct limit";
          return false;
        }
        const Vector<int2> *ranges = definitions.lookup_ptr(std::string(type));
        if (!ranges || ranges->size() != 1) {
          error = "Bundle field '" + std::string(path) + "' has " +
                  (!ranges ? "unknown type '" : "ambiguous struct type '") + std::string(type) +
                  "'";
          return false;
        }
        if (!active_types.add(std::string(type))) {
          error = "Recursive struct at bundle field '" + std::string(path) + "'";
          return false;
        }
        field.socket_type = SOCK_BUNDLE;
        const int2 range = ranges->first();
        Set<std::string> member_names;
        for (int i = range.x; i < range.y;) {
          if (tokens[i].kind != GLSLToken::Kind::Identifier) {
            error = "Invalid struct member declaration in '" + std::string(type) + "'";
            return false;
          }
          const std::string member_type = tokens[i++].text;
          while (true) {
            if (i >= range.y || tokens[i].kind != GLSLToken::Kind::Identifier) {
              error = "Expected a member name in struct '" + std::string(type) + "'";
              return false;
            }
            GLSLBundleField member;
            member.name = tokens[i++].text;
            const std::string child_path = std::string(path) + "." + member.name;
            if (!member_names.add(member.name)) {
              error = "Duplicate bundle field '" + child_path + "'";
              return false;
            }
            if (i >= range.y || !ELEM(tokens[i].punctuation, ',', ';')) {
              error = "Bundle field '" + child_path +
                      "' uses an unsupported array or member declaration";
              return false;
            }
            if (!resolve(member_type, child_path, nesting + 1, member)) {
              return false;
            }
            field.members.append(std::move(member));
            const char separator = tokens[i++].punctuation;
            if (separator == ';') {
              break;
            }
          }
        }
        active_types.remove(std::string(type));
        if (field.members.is_empty()) {
          error = "Empty struct at bundle field '" + std::string(path) + "'";
          return false;
        }
        return true;
      };
      for (GLSLFunctionParam &param : function.params) {
        if (param.type != GLSLBoundaryType::Struct) {
          continue;
        }
        param.bundle = std::make_shared<GLSLBundleField>();
        param.bundle->name = param.name;
        if (!resolve(param.type_name, param.name, 0, *param.bundle)) {
          return false;
        }
      }
      if (function.return_type == GLSLBoundaryType::Struct) {
        function.return_bundle = std::make_shared<GLSLBundleField>();
        function.return_bundle->name = "return";
        if (!resolve(function.return_type_name, "return", 0, *function.return_bundle)) {
          return false;
        }
      }
      return true;
    }

    static void append_bundle_signature(std::stringstream &ss, const GLSLBundleField &field)
    {
      ss << '{' << field.name << ':' << field.type_name << ':' << int(field.socket_type) << ':'
         << field.dimensions;
      if (field.default_expression) {
        ss << '=' << *field.default_expression;
      }
      for (const GLSLBundleField &member : field.members) {
        append_bundle_signature(ss, member);
      }
      ss << '}';
    }

    static std::string build_function_signature_key(const GLSLFunctionDefinition& function)
    {
      std::stringstream ss;
      ss << function.return_type_name << ' ' << function.name << '(';
      for (const int index : function.params.index_range())
      {
        const GLSLFunctionParam& param = function.params[index];
        if (index != 0)
        {
          ss << ", ";
        }
        switch (param.qualifier)
        {
        case GLSLFunctionParam::Qualifier::In:
          ss << "in ";
          break;
        case GLSLFunctionParam::Qualifier::Out:
          ss << "out ";
          break;
        case GLSLFunctionParam::Qualifier::InOut:
          ss << "inout ";
          break;
        }
        ss << param.type_name << ' ' << param.name;
        if (param.bundle) {
          append_bundle_signature(ss, *param.bundle);
        }
      }
      ss << ')';
      if (function.return_bundle) {
        append_bundle_signature(ss, *function.return_bundle);
      }
      return ss.str();
    }

    static std::string build_glsl_closure_signature_key(
      const Span<GLSLClosureCallback> callbacks)
    {
      std::stringstream ss;
      for (const GLSLClosureCallback& callback : callbacks)
      {
        ss << "\nclosure{" << build_function_signature_key(callback.function) << '}';
      }
      return ss.str();
    }

    static bool load_glsl_source(const bNode& node, std::string& r_source, std::string& r_error)
    {
      const NodeShaderGLSLFunction& storage = node_storage(node);

      if (storage.source_mode == SHD_GLSL_FUNCTION_SOURCE_INTERNAL)
      {
        Text* text = reinterpret_cast<Text*>(node.id);
        if (text == nullptr)
        {
          r_error = "Choose a Text datablock to use as the GLSL source";
          return false;
        }
        size_t buffer_len = 0;
        char* buffer = txt_to_buf(text, &buffer_len);
        BLI_SCOPED_DEFER([&]() { MEM_delete(buffer); });
        r_source.assign(buffer, buffer_len);
        return true;
      }

      if (storage.filepath[0] == '\0')
      {
        r_error = "Choose a GLSL file path";
        return false;
      }

      char absolute_path[FILE_MAX];
      STRNCPY(absolute_path, storage.filepath);
      if (!BLI_path_is_abs_from_cwd(absolute_path) && node.runtime->owner_tree != nullptr)
      {
        BLI_path_abs(absolute_path, ID_BLEND_PATH_FROM_GLOBAL(&node.runtime->owner_tree->id));
      }

      size_t buffer_len = 0;
      char* buffer = BLI_file_read_text_as_mem(absolute_path, 0, &buffer_len);
      if (buffer == nullptr)
      {
        if (storage.packed_source != nullptr)
        {
          r_source = storage.packed_source;
          return true;
        }

        r_error = "Could not open the GLSL file";
        return false;
      }
      BLI_SCOPED_DEFER([&]() { MEM_delete(buffer); });
      r_source.assign(buffer, buffer_len);
      return true;
    }

    static const bNodeSocket* find_closure_output_socket_by_name(const bNode& node, const StringRef name)
    {
      if (!node.is_type("NodeClosureOutput"_ustr))
      {
        return nullptr;
      }
      const auto& storage = *static_cast<const NodeClosureOutput*>(node.storage);
      for (const int i : IndexRange(storage.output_items.items_num))
      {
        const NodeClosureOutputItem& item = storage.output_items.items[i];
        if (item.name != nullptr && name == item.name)
        {
          return &node.input_socket(i);
        }
      }
      return nullptr;
    }

    static bool closure_output_has_required_sampler_signature(const bNode& closure_output_node,
      const GLSLBoundaryType sampler_type,
      std::string& r_error)
    {
      const auto& storage = *static_cast<const NodeClosureOutput*>(closure_output_node.storage);

      bool has_uv = false;
      for (const int i : IndexRange(storage.input_items.items_num))
      {
        const NodeClosureInputItem& item = storage.input_items.items[i];
        if (item.name != nullptr && STREQ(item.name, "UV") && item.socket_type == SOCK_VECTOR)
        {
          has_uv = true;
          break;
        }
      }
      if (!has_uv)
      {
        r_error = "Closure Output must expose a Vector input item named 'UV' for " +
          std::string(sampler_type_name(sampler_type).c_str());
        return false;
      }

      const bNodeSocket* color_socket = find_closure_output_socket_by_name(closure_output_node, "Color");
      if (color_socket == nullptr || !ELEM(color_socket->type, SOCK_FLOAT, SOCK_VECTOR, SOCK_RGBA))
      {
        r_error = "Closure Output must expose a Float, Vector, or RGBA output item named 'Color' for " +
          std::string(sampler_type_name(sampler_type).c_str());
        return false;
      }
      for (const int i : IndexRange(storage.output_items.items_num))
      {
        const NodeClosureOutputItem& item = storage.output_items.items[i];
        if (item.name != nullptr && STREQ(item.name, "Alpha") && item.socket_type != SOCK_FLOAT)
        {
          r_error = "Closure Output item named 'Alpha' must be a Float for " +
            std::string(sampler_type_name(sampler_type).c_str());
          return false;
        }
      }
      return true;
    }

    static void mark_node_upstream_for_closure_helper(const bNode& node, Set<const bNode*>& r_visited_nodes);

    static void mark_socket_upstream_for_closure_helper(const bNodeSocket& socket,
      Set<const bNode*>& r_visited_nodes)
    {
      if (socket.type == SOCK_CLOSURE)
      {
        /* A nested closure callback zone is compiled by its own helper with its own
         * callback frame. Marking it here would compile the nested Closure Input under
         * the outer frame, which has no bindings for it. */
        return;
      }
      for (const bNodeLink* link : socket.directly_linked_links())
      {
        if (!link->is_used() || link->fromnode == nullptr)
        {
          continue;
        }
        mark_node_upstream_for_closure_helper(*link->fromnode, r_visited_nodes);
      }
    }

    static void mark_node_upstream_for_closure_helper(const bNode& node, Set<const bNode*>& r_visited_nodes)
    {
      if (!r_visited_nodes.add(&node))
      {
        return;
      }
      const_cast<bNode&>(node).runtime->need_exec = 1;
      for (const bNodeSocket* input_socket : node.input_sockets())
      {
        mark_socket_upstream_for_closure_helper(*input_socket, r_visited_nodes);
      }
    }

    static bool build_closure_sample_helper(GPUMaterial* mat,
      const bNode& node,
      const GLSLFunctionParam& param,
      const StringRef source_filename,
      const StringRef helper_name,
      const StringRef uv_global_name,
      GLSLClosureSampleHelper& r_helper,
      std::string& r_error)
    {
      const bNode* logical_node = node.runtime->original ? node.runtime->original : &node;
      const bNode* eval_node = &node;

      const std::string helper_key = std::to_string(reinterpret_cast<uintptr_t>(eval_node)) + ":" +
        param.name;
      if (!active_closure_helper_keys.add(helper_key))
      {
        r_error = "Recursive nested Closure Output " +
          std::string(sampler_type_name(param.type).c_str()) +
          " helper dependency detected on node '" + std::string(logical_node->name) +
          "' parameter '" + param.name + "'";
        return false;
      }
      active_closure_helper_nodes.append(logical_node);
      const auto release_active_helper = [&]()
        {
          active_closure_helper_keys.remove(helper_key);
          active_closure_helper_nodes.pop_last();
        };
      bool active_helper_released = false;
      BLI_SCOPED_DEFER([&]()
        {
          if (!active_helper_released)
          {
            release_active_helper();
          }
        });

      const bNodeLink* used_link = nullptr;
      if (resolve_sampler_source_kind(*eval_node, param, used_link, logical_node) !=
        GLSLSamplerSourceKind::ClosureOutput ||
        used_link == nullptr || used_link->fromnode == nullptr)
      {
        r_error = std::string(sampler_type_name(param.type).c_str()) + " parameter '" +
          param.name + "' is missing a Closure Output source";
        return false;
      }

      const bNode* closure_output_node = used_link->fromnode;

      std::string closure_error;
      if (!closure_output_has_required_sampler_signature(
            *closure_output_node, param.type, closure_error))
      {
        r_error = "Closure Output connected to '" + param.name + "' is missing required closure items: " +
          closure_error;
        return false;
      }
      const bNodeSocket* color_socket = find_closure_output_socket_by_name(*closure_output_node, "Color");
      const bNodeLink* color_source_link = find_any_direct_link(*color_socket);
      const bNodeSocket* sample_socket = color_source_link != nullptr ? color_source_link->fromsock :
                                                                        color_socket;
      const bNodeSocket* alpha_socket = find_closure_output_socket_by_name(*closure_output_node, "Alpha");
      const bNodeLink* alpha_source_link = alpha_socket != nullptr ? find_any_direct_link(*alpha_socket) :
                                                                    nullptr;
      const bNodeSocket* alpha_sample_socket = alpha_source_link != nullptr ?
        alpha_source_link->fromsock :
        alpha_socket;

      bNodeExecContext context = {};
      bNodeTree* helper_tree = const_cast<bNodeTree*>(&closure_output_node->owner_tree());

      /* Snapshot need_exec BEFORE building the helper exec tree (see the typed callback helper
       * for why restoring an all-1 snapshot corrupts the calling compile). */
      Vector<int> previous_need_exec;
      for (bNode& tree_node : helper_tree->nodes)
      {
        previous_need_exec.append(tree_node.runtime->need_exec);
      }
      BLI_SCOPED_DEFER([&]()
        {
          int node_index = 0;
          for (bNode& tree_node : helper_tree->nodes)
          {
            tree_node.runtime->need_exec = previous_need_exec[node_index++];
          }
        });

      bNodeTreeExec* exec = ntreeShaderBeginExecTree_internal(&context, helper_tree, bke::NODE_INSTANCE_KEY_BASE);
      if (exec == nullptr)
      {
        r_error = "Could not build a helper shader tree for " +
          std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name + "'";
        return false;
      }
      BLI_SCOPED_DEFER([&]() { ntreeShaderEndExecTree_internal(exec); });

      for (bNode& tree_node : helper_tree->nodes)
      {
        tree_node.runtime->need_exec = 0;
      }
      Set<const bNode*> visited_nodes;
      if (color_source_link != nullptr && color_source_link->fromnode != nullptr)
      {
        mark_node_upstream_for_closure_helper(*color_source_link->fromnode, visited_nodes);
      }
      else
      {
        mark_socket_upstream_for_closure_helper(*color_socket, visited_nodes);
      }
      if (alpha_socket != nullptr)
      {
        if (alpha_source_link != nullptr && alpha_source_link->fromnode != nullptr)
        {
          mark_node_upstream_for_closure_helper(*alpha_source_link->fromnode, visited_nodes);
        }
        else
        {
          mark_socket_upstream_for_closure_helper(*alpha_socket, visited_nodes);
        }
      }

      const GPUType coordinate_type = glsl_boundary_type_is_sample3d(param.type) ? GPU_VEC3 :
                                                                                GPU_VEC2;
      GPU_material_closure_uv_source_push(mat, StringRefNull(uv_global_name), coordinate_type);
      BLI_SCOPED_DEFER([&]() { GPU_material_closure_uv_source_pop(mat); });

      ntreeExecGPUNodes(exec, mat, nullptr);

      bNodeStack* color_stack = node_get_socket_stack(exec->stack, const_cast<bNodeSocket*>(sample_socket));
      GPUNodeLink* color_link = (color_stack != nullptr) ? static_cast<GPUNodeLink*>(color_stack->data) :
        nullptr;
      if (color_link == nullptr && color_source_link != nullptr)
      {
        r_error = "Closure Output Color source node '" +
          std::string(color_source_link->fromnode->name) + "' could not compile for " +
          std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name + "'";
        return false;
      }
      if (color_link == nullptr && color_stack != nullptr)
      {
        color_link = GPU_uniform(color_stack->vec);
      }
      if (color_link == nullptr)
      {
        r_error = "Could not evaluate Closure Output Color for " +
          std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name + "'";
        return false;
      }

      GPUNodeLink* alpha_link = nullptr;
      if (alpha_sample_socket != nullptr)
      {
        bNodeStack* alpha_stack = node_get_socket_stack(
          exec->stack, const_cast<bNodeSocket*>(alpha_sample_socket));
        alpha_link = (alpha_stack != nullptr) ? static_cast<GPUNodeLink*>(alpha_stack->data) : nullptr;
        if (alpha_link == nullptr && alpha_source_link != nullptr)
        {
          r_error = "Closure Output Alpha source node '" +
            std::string(alpha_source_link->fromnode->name) + "' could not compile for " +
            std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name + "'";
          return false;
        }
        if (alpha_link == nullptr && alpha_stack != nullptr)
        {
          alpha_link = GPU_uniform(alpha_stack->vec);
        }
        if (alpha_link == nullptr)
        {
          r_error = "Could not evaluate Closure Output Alpha for " +
            std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name + "'";
          return false;
        }
      }

      GPUType helper_return_type = GPU_VEC4;
      if (color_link != nullptr)
      {
        const GPUType output_type = gpu_node_link_output_type(*color_link);
        if (output_type == GPU_FLOAT)
        {
          helper_return_type = GPU_FLOAT;
        }
        else if (ELEM(output_type, GPU_VEC2, GPU_VEC3))
        {
          helper_return_type = GPU_VEC3;
        }
        else if (output_type == GPU_NONE)
        {
          if (sample_socket->type == SOCK_FLOAT)
          {
            helper_return_type = GPU_FLOAT;
          }
          else if (sample_socket->type == SOCK_VECTOR)
          {
            helper_return_type = GPU_VEC3;
          }
        }
      }
      else if (sample_socket->type == SOCK_FLOAT)
      {
        helper_return_type = GPU_FLOAT;
      }
      else if (sample_socket->type == SOCK_VECTOR)
      {
        helper_return_type = GPU_VEC3;
      }

      if (alpha_link != nullptr)
      {
        GPUNodeLink* rgba_link = nullptr;
        if (!GPU_link(mat, "multiply_rgba_alpha", color_link, alpha_link, &rgba_link))
        {
          r_error = "Could not combine Closure Output Color and Alpha for " +
            std::string(sampler_type_name(param.type).c_str()) + " parameter '" + param.name + "'";
          return false;
        }
        color_link = rgba_link;
        helper_return_type = GPU_VEC4;
      }

      release_active_helper();
      active_helper_released = true;

      const char* sub_function_name = GPU_material_split_sub_function(
        mat, helper_return_type, &color_link, StringRefNull(source_filename));
      r_helper.param_name = param.name;
      r_helper.helper_name = helper_name;
      r_helper.uv_global_name = uv_global_name;
      r_helper.sub_function_name = sub_function_name;
      r_helper.coordinate_type = coordinate_type;
      r_helper.return_type = helper_return_type;
      return true;
    }

    static GPUType glsl_closure_callback_item_gpu_type(const ClosureSignature::Item &item)
    {
      return item.type ? shader_numeric::gpu_type(item.type->type, item.integer_subtype(),
                                                  item.dimensions) : GPU_NONE;
    }

    static bool glsl_closure_callback_signatures_have_same_abi(
      const ClosureSignature& expected,
      const ClosureSignature& actual,
      const StringRef helper_name,
      std::string& r_error)
    {
      const auto items_have_same_abi = [](const ClosureSignature::Item& expected_item,
                                          const ClosureSignature::Item& actual_item) {
        if (expected_item.has_same_abi(actual_item))
        {
          return true;
        }
        if (expected_item.key != actual_item.key ||
            expected_item.structure_type != actual_item.structure_type ||
            expected_item.type == nullptr || actual_item.type == nullptr)
        {
          return false;
        }
        const bool expected_is_vector3 = expected_item.type->type == SOCK_VECTOR &&
          expected_item.dimensions == 3;
        const bool actual_is_vector3 = actual_item.type->type == SOCK_VECTOR &&
          actual_item.dimensions == 3;
        return (expected_item.type->type == SOCK_RGBA && actual_is_vector3) ||
          (actual_item.type->type == SOCK_RGBA && expected_is_vector3);
      };

      auto compare_items = [&](const auto& expected_items,
                               const auto& actual_items,
                               const StringRef direction) {
        if (expected_items.size() != actual_items.size())
        {
          r_error = "GLSL closure callback '" + std::string(helper_name) + "' expects " +
            std::to_string(expected_items.size()) + " " + std::string(direction) +
            " items, but the connected Closure provides " +
            std::to_string(actual_items.size());
          return false;
        }
        for (const int i : expected_items.index_range())
        {
          if (!items_have_same_abi(expected_items[i], actual_items[i]))
          {
            r_error = "GLSL closure callback '" + std::string(helper_name) + "' " +
              std::string(direction) + " item '" + expected_items[i].key +
              "' does not match the connected Closure ABI";
            return false;
          }
        }
        return true;
      };

      return compare_items(expected.inputs, actual.inputs, "input") &&
        compare_items(expected.outputs, actual.outputs, "output");
    }

    static bool build_glsl_closure_callback_helper(GPUMaterial* mat,
      const bNode& node,
      const GLSLClosureCallback& callback,
      const StringRef source_filename,
      GLSLClosureCallbackHelper& r_helper,
      std::string& r_error)
    {
      const std::string socket_identifier = "closure." + callback.function.name;
      const bNodeSocket* callback_socket = find_node_input_socket_by_identifier(node,
        socket_identifier);
      const bNodeLink* callback_link = callback_socket != nullptr ?
        find_used_direct_link(*callback_socket) :
        nullptr;
      if (callback_link == nullptr || callback_link->fromnode == nullptr ||
          !callback_link->fromnode->is_type("NodeClosureOutput"_ustr))
      {
        r_error = "GLSL closure callback '" + callback.function.name +
          "' is connected but has no localized Closure Output source";
        return false;
      }

      const bNode* logical_node = node.runtime->original ? node.runtime->original : &node;
      const std::string helper_key = "callback:" +
        std::to_string(reinterpret_cast<uintptr_t>(&node)) + ":" + callback.function.name;
      if (!active_closure_helper_keys.add(helper_key))
      {
        r_error = "Recursive GLSL closure callback dependency detected for helper '" +
          callback.function.name + "'";
        return false;
      }
      active_closure_helper_nodes.append(logical_node);
      const auto release_active_helper = [&]() {
        active_closure_helper_keys.remove(helper_key);
        active_closure_helper_nodes.pop_last();
      };
      bool active_helper_released = false;
      BLI_SCOPED_DEFER([&]() {
        if (!active_helper_released)
        {
          release_active_helper();
        }
      });

      const bNode& closure_output_node = *callback_link->fromnode;
      const ClosureSignature expected_signature = build_glsl_closure_signature(callback);
      const ClosureSignature actual_signature = ClosureSignature::from_closure_output_node(
        closure_output_node, false);
      if (!glsl_closure_callback_signatures_have_same_abi(
            expected_signature, actual_signature, callback.function.name, r_error))
      {
        return false;
      }

      Vector<GPUType> input_types;
      Vector<GPUMaterialClosureCallbackInput> callback_inputs;
      input_types.reserve(actual_signature.inputs.size());
      callback_inputs.reserve(actual_signature.inputs.size());
      for (const ClosureSignature::Item& item : actual_signature.inputs)
      {
        const GPUType gpu_type = glsl_closure_callback_item_gpu_type(item);
        if (gpu_type == GPU_NONE)
        {
          r_error = "GLSL closure callback '" + callback.function.name + "' input item '" +
            item.key + "' has no GPU transport type";
          return false;
        }
        const int function_input_index = input_types.size();
        input_types.append(gpu_type);
        callback_inputs.append({closure_output_node.identifier,
                                StringRef(item.key),
                                gpu_type,
                                function_input_index});
      }

      struct OutputBinding
      {
        const ClosureSignature::Item* item = nullptr;
        const bNodeSocket* closure_socket = nullptr;
        const bNodeLink* source_link = nullptr;
        const bNodeSocket* sample_socket = nullptr;
        GPUType type = GPU_NONE;
        GPUNodeLink* link = nullptr;
        /* GPU_constant borrows the storage until the split function consumes the link. */
        GPUNodeStack constant = {};
      };
      Vector<OutputBinding> output_bindings;
      output_bindings.reserve(actual_signature.outputs.size());
      for (const ClosureSignature::Item& item : actual_signature.outputs)
      {
        const bNodeSocket* closure_socket = find_closure_output_socket_by_name(
          closure_output_node, item.key);
        if (closure_socket == nullptr)
        {
          r_error = "GLSL closure callback '" + callback.function.name + "' output item '" +
            item.key + "' was not found on the localized Closure Output";
          return false;
        }
        const GPUType gpu_type = glsl_closure_callback_item_gpu_type(item);
        if (gpu_type == GPU_NONE)
        {
          r_error = "GLSL closure callback '" + callback.function.name + "' output item '" +
            item.key + "' has no GPU transport type";
          return false;
        }
        const bNodeLink* source_link = find_any_direct_link(*closure_socket);
        output_bindings.append({&item,
                                closure_socket,
                                source_link,
                                source_link != nullptr ? source_link->fromsock : closure_socket,
                                gpu_type,
                                nullptr});
      }

      bNodeExecContext context = {};
      bNodeTree* helper_tree = const_cast<bNodeTree*>(&closure_output_node.owner_tree());

      /* Snapshot need_exec BEFORE building the helper exec tree: ntreeShaderBeginExecTree_internal
       * resets every node's need_exec to 1, so a snapshot taken after it would restore all-1s and
       * make the calling compile (e.g. an outer callback helper) recompile every remaining node,
       * including nested closure zones under the wrong frame. */
      Vector<int> previous_need_exec;
      for (bNode& tree_node : helper_tree->nodes)
      {
        previous_need_exec.append(tree_node.runtime->need_exec);
      }
      BLI_SCOPED_DEFER([&]() {
        int node_index = 0;
        for (bNode& tree_node : helper_tree->nodes)
        {
          tree_node.runtime->need_exec = previous_need_exec[node_index++];
        }
      });

      bNodeTreeExec* exec = ntreeShaderBeginExecTree_internal(
        &context, helper_tree, bke::NODE_INSTANCE_KEY_BASE);
      if (exec == nullptr)
      {
        r_error = "Could not build the localized shader tree for GLSL closure callback '" +
          callback.function.name + "'";
        return false;
      }
      BLI_SCOPED_DEFER([&]() { ntreeShaderEndExecTree_internal(exec); });

      for (bNode& tree_node : helper_tree->nodes)
      {
        tree_node.runtime->need_exec = 0;
      }

      Set<const bNode*> visited_nodes;
      for (const OutputBinding& binding : output_bindings)
      {
        if (binding.source_link != nullptr && binding.source_link->fromnode != nullptr)
        {
          mark_node_upstream_for_closure_helper(*binding.source_link->fromnode, visited_nodes);
        }
        else
        {
          mark_socket_upstream_for_closure_helper(*binding.closure_socket, visited_nodes);
        }
      }

      GPU_material_closure_callback_input_frame_push(mat, callback_inputs);
      BLI_SCOPED_DEFER([&]() { GPU_material_closure_callback_input_frame_pop(mat); });
      ntreeExecGPUNodes(exec, mat, nullptr);

      std::string callback_gpu_error;
      if (GPU_material_closure_callback_input_frame_error_get(mat, callback_gpu_error))
      {
        r_error = "GLSL closure callback '" + callback.function.name +
          "' GPU compilation failed: " + callback_gpu_error;
        return false;
      }

      for (OutputBinding& binding : output_bindings)
      {
        bNodeStack* stack = node_get_socket_stack(
          exec->stack, const_cast<bNodeSocket*>(binding.sample_socket));
        binding.link = stack != nullptr ? static_cast<GPUNodeLink*>(stack->data) : nullptr;
        if (binding.link == nullptr && binding.source_link != nullptr)
        {
          r_error = "GLSL closure callback '" + callback.function.name + "' output item '" +
            binding.item->key + "' could not compile from node '" +
            std::string(binding.source_link->fromnode->name) + "'";
          return false;
        }
        if (binding.link == nullptr && stack != nullptr)
        {
          node_gpu_stack_from_data(&binding.constant,
                                   const_cast<bNodeSocket *>(binding.sample_socket), stack);
          binding.link = GPU_constant(binding.constant);
        }
        if (binding.link == nullptr)
        {
          r_error = "Could not evaluate output item '" + binding.item->key +
            "' for GLSL closure callback '" + callback.function.name + "'";
          return false;
        }
      }

      Vector<GPUMaterialFunctionOutput> function_outputs;
      function_outputs.reserve(output_bindings.size());
      for (OutputBinding& binding : output_bindings)
      {
        function_outputs.append({binding.type, &binding.link});
      }

      release_active_helper();
      active_helper_released = true;
      const char* sub_function_name = GPU_material_split_sub_function_multi(
        mat, input_types, function_outputs, StringRefNull(source_filename));
      if (sub_function_name == nullptr)
      {
        r_error = "Could not create the multi-output GPU function for GLSL closure callback '" +
          callback.function.name + "'";
        return false;
      }

      r_helper.function_name = callback.function.name;
      r_helper.sub_function_name = sub_function_name;
      r_helper.input_types = std::move(input_types);
      r_helper.output_types.reserve(output_bindings.size());
      for (const OutputBinding& binding : output_bindings)
      {
        r_helper.output_types.append(binding.type);
      }
      return true;
    }

    static std::string trim_source_range(const StringRef source, const int64_t start, const int64_t end)
    {
      if (end <= start)
      {
        return "";
      }
      return trim_copy(source.substr(start, end - start));
    }

    static const GLSLClosureSampleHelper* find_closure_sample_helper(
      const Span<GLSLClosureSampleHelper> helpers, const StringRef param_name)
    {
      for (const GLSLClosureSampleHelper& helper : helpers)
      {
        if (param_name == helper.param_name)
        {
          return &helper;
        }
      }
      return nullptr;
    }

    static GPUType gpu_node_link_output_type(const GPUNodeLink& link)
    {
      return (link.link_type == GPU_NODE_LINK_OUTPUT && link.output != nullptr) ? link.output->type :
        GPU_NONE;
    }

    static std::string make_closure_texel_fetch_expression(const GLSLClosureSampleHelper& helper,
      const StringRef coord_expression)
    {
      std::stringstream ss;
      ss << helper.helper_name << "((vec2(" << coord_expression << ") + vec2(0.5)) / vec2(" <<
        float(closure_output_virtual_texture_size) << ", " <<
        float(closure_output_virtual_texture_size) << "))";
      return ss.str();
    }

    static std::string make_closure_gather_expression(const GLSLClosureSampleHelper& helper,
      const StringRef uv_expression,
      const StringRef component_expression)
    {
      const std::string texel = "vec2(1.0 / " + std::to_string(closure_output_virtual_texture_size) +
        ".0, 1.0 / " + std::to_string(closure_output_virtual_texture_size) +
        ".0)";
      const std::string component = component_expression.is_empty() ? "0" :
        std::string(component_expression);

      std::stringstream ss;
      ss << "vec4(";
      ss << helper.helper_name << "(" << uv_expression << " + vec2(-0.5, 0.5) * " << texel << ")["
        << component << "], ";
      ss << helper.helper_name << "(" << uv_expression << " + vec2(0.5, 0.5) * " << texel << ")["
        << component << "], ";
      ss << helper.helper_name << "(" << uv_expression << " + vec2(0.5, -0.5) * " << texel << ")["
        << component << "], ";
      ss << helper.helper_name << "(" << uv_expression << " + vec2(-0.5, -0.5) * " << texel << ")["
        << component << "])";
      return ss.str();
    }

    static int count_glsl_call_arguments(const StringRef source,
                                         const GLSLToken& open_paren,
                                         const GLSLToken& closing_paren)
    {
      if (open_paren.source_end > closing_paren.source_start)
      {
        return -1;
      }

      const StringRef arguments = source.substr(open_paren.source_end,
                                                closing_paren.source_start - open_paren.source_end);
      int nested_depth = 0;
      int argument_count = 0;
      bool has_argument_content = false;
      for (int64_t i = 0; i < arguments.size(); i++)
      {
        const char c = arguments[i];
        if (ELEM(c, '"', '\''))
        {
          const char quote = c;
          has_argument_content = true;
          while (++i < arguments.size())
          {
            if (arguments[i] == '\\' && (i + 1) < arguments.size())
            {
              i++;
              continue;
            }
            if (arguments[i] == quote)
            {
              break;
            }
          }
          continue;
        }
        if (ELEM(c, '(', '[', '{'))
        {
          nested_depth++;
          has_argument_content = true;
          continue;
        }
        if (ELEM(c, ')', ']', '}'))
        {
          nested_depth--;
          if (nested_depth < 0)
          {
            return -1;
          }
          has_argument_content = true;
          continue;
        }
        if (c == ',' && nested_depth == 0)
        {
          if (!has_argument_content)
          {
            return -1;
          }
          argument_count++;
          has_argument_content = false;
          continue;
        }
        if (!std::isspace(uchar(c)))
        {
          has_argument_content = true;
        }
      }
      if (nested_depth != 0 || (!has_argument_content && argument_count > 0))
      {
        return -1;
      }
      return has_argument_content ? argument_count + 1 : 0;
    }

    static bool fallback_sampler_call_has_valid_argument_count(const StringRef function_name,
                                                               const int argument_count)
    {
      if (function_name == "texture")
      {
        return ELEM(argument_count, 2, 3);
      }
      if (function_name == "textureLod")
      {
        return argument_count == 3;
      }
      if (function_name == "textureGrad")
      {
        return argument_count == 4;
      }
      if (function_name == "textureSize")
      {
        return argument_count == 2;
      }
      if (function_name == "texelFetch")
      {
        return argument_count == 3;
      }
      if (function_name == "textureGather")
      {
        return ELEM(argument_count, 2, 3);
      }
      return false;
    }

    static bool rewrite_glsl_source_for_closure_samplers(
      const StringRef source,
      const Vector<GLSLToken>& tokens,
      const Span<GLSLFunctionDefinition> functions,
      const GLSLFunctionDefinition& entry_function,
      const Map<std::string, GLSLSamplerSourceKind>& entry_source_kinds,
      const Span<GLSLClosureFunctionBindings> bindings_by_function,
      const Span<GLSLClosureSampleHelper> closure_helpers,
      std::string& r_rewritten_source,
      GLSLClosureSamplerDowngradeInfo& r_downgrade_info,
      std::string& r_error)
    {
      struct Replacement
      {
        int64_t start = 0;
        int64_t end = 0;
        std::string text;
      };

      Vector<Replacement> replacements;

      auto sampler_type = [&](const std::string &root) {
        return entry_source_kinds.lookup(root) == GLSLSamplerSourceKind::ImageHandle ?
                   "TextureHandle" : "float";
      };
      for (const GLSLFunctionDefinition& function : functions)
      {
        const GLSLClosureFunctionBindings* seed_bindings = find_glsl_closure_function_bindings(
          bindings_by_function, function.name);
        if (seed_bindings == nullptr || seed_bindings->bindings.is_empty())
        {
          continue;
        }

        for (const GLSLFunctionParam& param : function.params)
        {
          if (!glsl_boundary_type_is_sampler(param.type) || param.type_source_start < 0 ||
            param.type_source_end <= param.type_source_start || !seed_bindings->bindings.contains(param.name))
          {
            continue;
          }
          replacements.append({param.type_source_start, param.type_source_end,
                               sampler_type(seed_bindings->bindings.lookup(param.name))});
        }

        Map<std::string, std::string> local_bindings;
        if (!build_function_local_closure_bindings(
          tokens, function, seed_bindings->bindings, local_bindings, r_error))
        {
          return false;
        }

        const Vector<GLSLTokenRange> statements = collect_function_statement_ranges(tokens,
                                                                                     function);
        for (const GLSLTokenRange& statement : statements)
        {
          std::string lhs_identifier;
          std::string rhs_identifier;
          int lhs_token_index = -1;
          int rhs_token_index = -1;
          if (!parse_direct_identifier_assignment_statement(tokens,
                                                            statement,
                                                            lhs_identifier,
                                                            lhs_token_index,
                                                            rhs_identifier,
                                                            rhs_token_index) ||
              !local_bindings.contains(lhs_identifier) ||
              !local_bindings.contains(rhs_identifier) || lhs_token_index <= statement.start)
          {
            continue;
          }
          const GLSLToken& declared_type = tokens[lhs_token_index - 1];
          if (declared_type.kind == GLSLToken::Kind::Identifier &&
              ELEM(declared_type.text, "sampler2D", "sampler3D", "samplerCube"))
          {
            replacements.append(
              {declared_type.source_start, declared_type.source_end,
               sampler_type(local_bindings.lookup(lhs_identifier))});
          }
        }

        for (int i = function.body_token_start; i <= function.body_token_end; i++)
        {
          const GLSLToken& token = tokens[i];
          if (token.kind != GLSLToken::Kind::Identifier ||
            !is_sampler_sampling_function_name(token.text) ||
            (i + 1) > function.body_token_end || tokens[i + 1].kind != GLSLToken::Kind::Punctuation ||
            tokens[i + 1].punctuation != '(')
          {
            continue;
          }

          Vector<GLSLTokenRange> argument_ranges;
          int closing_paren_index = -1;
          if (!parse_call_argument_ranges(
            tokens, i + 1, function.body_token_end, argument_ranges, closing_paren_index) ||
            argument_ranges.is_empty())
          {
            continue;
          }

          std::string sampled_identifier;
          int sampled_identifier_token_index = -1;
          if (!parse_single_identifier_token_range(tokens,
            argument_ranges[0].start,
            argument_ranges[0].end,
            sampled_identifier,
            sampled_identifier_token_index))
          {
            continue;
          }
          if (sampled_identifier_token_index < 0)
          {
            continue;
          }

          const std::string* root_param_name = local_bindings.lookup_ptr(sampled_identifier);
          if (root_param_name == nullptr)
          {
            continue;
          }

          if (entry_source_kinds.lookup(*root_param_name) == GLSLSamplerSourceKind::ImageHandle) {
            replacements.append({token.source_start, token.source_end, "npr_handle_" + token.text});
            continue;
          }
          if (token.text == "textureQueryLevels") {
            r_error = "textureQueryLevels requires an image resource";
            return false;
          }
          const GLSLClosureSampleHelper* helper = find_closure_sample_helper(closure_helpers,
            *root_param_name);
          if (helper == nullptr)
          {
            r_error = "Could not resolve an emulated sampler helper for parameter '" +
              *root_param_name + "'";
            return false;
          }

          const GLSLSamplerSourceKind source_kind = entry_source_kinds.lookup_default(
            *root_param_name, GLSLSamplerSourceKind::None);
          if (source_kind == GLSLSamplerSourceKind::FallbackWhite)
          {
            const GLSLFunctionParam* root_param = find_glsl_function_param_by_name(
              entry_function, *root_param_name);
            if (root_param == nullptr)
            {
              r_error = "Could not resolve fallback sampler parameter '" + *root_param_name + "'";
              return false;
            }

            const bool is_sampler3d = glsl_boundary_type_is_sample3d(root_param->type);
            const int argument_count = count_glsl_call_arguments(
              source, tokens[i + 1], tokens[closing_paren_index]);
            if (!fallback_sampler_call_has_valid_argument_count(token.text, argument_count))
            {
              r_error = "Fallback " + std::string(sampler_type_name(root_param->type).c_str()) +
                " parameter '" + *root_param_name + "' cannot rewrite " + token.text +
                "(...) with " + std::to_string(std::max(argument_count, 0)) + " arguments";
              return false;
            }
            std::string replacement_text;
            if (token.text == "texture" || token.text == "textureLod" ||
                token.text == "textureGrad")
            {
              if (argument_ranges.size() < 2)
              {
                r_error = "Fallback " + std::string(sampler_type_name(root_param->type).c_str()) +
                  " parameter '" + *root_param_name + "' could not rewrite " + token.text +
                  "(...)";
                return false;
              }
              const std::string coordinate_expression = trim_source_range(
                source,
                tokens[argument_ranges[1].start].source_start,
                tokens[argument_ranges[1].end].source_end);
              replacement_text = helper->helper_name + "(" + coordinate_expression + ")";
            }
            else if (token.text == "textureSize")
            {
              replacement_text = is_sampler3d ? "ivec3(1)" : "ivec2(1)";
            }
            else if (token.text == "texelFetch")
            {
              if (argument_ranges.size() < 2)
              {
                r_error = "Fallback " + std::string(sampler_type_name(root_param->type).c_str()) +
                  " parameter '" + *root_param_name + "' could not rewrite texelFetch(...)";
                return false;
              }
              const std::string coordinate_expression = trim_source_range(
                source,
                tokens[argument_ranges[1].start].source_start,
                tokens[argument_ranges[1].end].source_end);
              const char* coordinate_type = is_sampler3d ? "vec3" : "vec2";
              replacement_text = helper->helper_name + "(" + coordinate_type + "(" +
                coordinate_expression + "))";
            }
            else if (token.text == "textureGather")
            {
              if (is_sampler3d)
              {
                r_error = "Fallback sampler3D parameter '" + *root_param_name +
                  "' does not support textureGather";
                return false;
              }
              if (argument_ranges.size() < 2)
              {
                r_error = "Fallback sampler2D parameter '" + *root_param_name +
                  "' could not rewrite textureGather(...)";
                return false;
              }
              const std::string coordinate_expression = trim_source_range(
                source,
                tokens[argument_ranges[1].start].source_start,
                tokens[argument_ranges[1].end].source_end);
              replacement_text = helper->helper_name + "(" + coordinate_expression + ")";
            }

            replacements.append(
              {token.source_start, tokens[closing_paren_index].source_end, replacement_text});
            continue;
          }

          r_downgrade_info.root_param_names.add(*root_param_name);
          std::string replacement_text;

          if (helper->coordinate_type == GPU_VEC3)
          {
            if (token.text != "texture" || argument_ranges.size() != 2)
            {
              r_error = "Closure Output driven sampler3D parameter '" + *root_param_name +
                "' only supports texture(sampler3D, vec3); '" + token.text +
                "' is not supported";
              return false;
            }
            const std::string coord_expression = trim_source_range(source,
              tokens[argument_ranges[1].start].source_start,
              tokens[argument_ranges[1].end].source_end);
            replacement_text = helper->helper_name + "(" + coord_expression + ")";
            replacements.append(
              { token.source_start, tokens[closing_paren_index].source_end, replacement_text });
            continue;
          }

          if (token.text == "texture")
          {
            if (argument_ranges.size() < 2)
            {
              r_error = "sampler2D parameter '" + *root_param_name +
                "' could not rewrite texture(...) from Closure Output";
              return false;
            }
            const std::string uv_expression = trim_source_range(source,
              tokens[argument_ranges[1].start].source_start,
              tokens[argument_ranges[1].end].source_end);
            replacement_text = helper->helper_name + "(" + uv_expression + ")";
            r_downgrade_info.uses_texture_bias |= argument_ranges.size() > 2;
          }
          else if (token.text == "textureLod")
          {
            if (argument_ranges.size() < 3)
            {
              r_error = "sampler2D parameter '" + *root_param_name +
                "' could not rewrite textureLod(...) from Closure Output";
              return false;
            }
            const std::string uv_expression = trim_source_range(source,
              tokens[argument_ranges[1].start].source_start,
              tokens[argument_ranges[1].end].source_end);
            replacement_text = helper->helper_name + "(" + uv_expression + ")";
            r_downgrade_info.uses_texture_lod = true;
          }
          else if (token.text == "textureGrad")
          {
            if (argument_ranges.size() < 4)
            {
              r_error = "sampler2D parameter '" + *root_param_name +
                "' could not rewrite textureGrad(...) from Closure Output";
              return false;
            }
            const std::string uv_expression = trim_source_range(source,
              tokens[argument_ranges[1].start].source_start,
              tokens[argument_ranges[1].end].source_end);
            replacement_text = helper->helper_name + "(" + uv_expression + ")";
            r_downgrade_info.uses_texture_grad = true;
          }
          else if (token.text == "textureSize")
          {
            replacement_text = "ivec2(" + std::to_string(closure_output_virtual_texture_size) + ", " +
              std::to_string(closure_output_virtual_texture_size) + ")";
            r_downgrade_info.uses_texture_size = true;
          }
          else if (token.text == "texelFetch")
          {
            if (argument_ranges.size() < 3)
            {
              r_error = "sampler2D parameter '" + *root_param_name +
                "' could not rewrite texelFetch(...) from Closure Output";
              return false;
            }
            const std::string coord_expression = trim_source_range(source,
              tokens[argument_ranges[1].start].source_start,
              tokens[argument_ranges[1].end].source_end);
            replacement_text = make_closure_texel_fetch_expression(*helper, coord_expression);
            r_downgrade_info.uses_texel_fetch = true;
          }
          else if (token.text == "textureGather")
          {
            if (argument_ranges.size() < 2)
            {
              r_error = "sampler2D parameter '" + *root_param_name +
                "' could not rewrite textureGather(...) from Closure Output";
              return false;
            }
            const std::string uv_expression = trim_source_range(source,
              tokens[argument_ranges[1].start].source_start,
              tokens[argument_ranges[1].end].source_end);
            const std::string component_expression =
              argument_ranges.size() >= 3 ?
              trim_source_range(source,
                tokens[argument_ranges[2].start].source_start,
                tokens[argument_ranges[2].end].source_end) :
              "";
            replacement_text = make_closure_gather_expression(*helper, uv_expression, component_expression);
            r_downgrade_info.uses_texture_gather = true;
          }

          replacements.append({ token.source_start, tokens[closing_paren_index].source_end, replacement_text });
        }
      }

      r_rewritten_source = std::string(source);
      for (int i = replacements.size() - 1; i >= 0; i--)
      {
        const Replacement& replacement = replacements[i];
        r_rewritten_source.replace(
          replacement.start, replacement.end - replacement.start, replacement.text);
      }
      return true;
    }

    static void log_closure_sampler_downgrades(GPUMaterial* mat,
      const bNode& node,
      const GLSLParseResult& parse_result,
      const GLSLClosureSamplerDowngradeInfo& info)
    {
      if (!info.uses_texture_bias && !info.uses_texture_lod && !info.uses_texture_grad &&
        !info.uses_texture_size && !info.uses_texel_fetch && !info.uses_texture_gather)
      {
        return;
      }

      std::stringstream ss;
      ss << "GLSL Function material '" << glsl_function_material_name(mat) << "' node '"
         << node.name << "' function '" << parse_result.analysis->function.name
         << "': Closure Output sampler2D downgraded ";
      bool need_separator = false;
      auto append_item = [&](const StringRef text)
        {
          if (need_separator)
          {
            ss << ", ";
          }
          ss << text;
          need_separator = true;
        };

      if (info.uses_texture_bias)
      {
        append_item("texture(..., bias)->texture");
      }
      if (info.uses_texture_lod)
      {
        append_item("textureLod->texture");
      }
      if (info.uses_texture_grad)
      {
        append_item("textureGrad->texture");
      }
      if (info.uses_texture_size)
      {
        append_item("textureSize->ivec2(1024, 1024)");
      }
      if (info.uses_texel_fetch)
      {
        append_item("texelFetch->texture using virtual 1024x1024 size");
      }
      if (info.uses_texture_gather)
      {
        append_item("textureGather->approximate 4-tap texture using virtual 1024x1024 size");
      }
      if (!info.root_param_names.is_empty())
      {
        ss << " for parameters ";
        bool need_param_separator = false;
        for (const std::string& param_name : info.root_param_names)
        {
          if (need_param_separator)
          {
            ss << ", ";
          }
          ss << "'" << param_name << "'";
          need_param_separator = true;
        }
      }

      CLOG_WARN(&LOG, "%s", ss.str().c_str());
    }

    static const GLSLClosureCallbackHelper* find_glsl_closure_callback_helper(
      const Span<GLSLClosureCallbackHelper> helpers, const StringRef function_name)
    {
      for (const GLSLClosureCallbackHelper& helper : helpers)
      {
        if (helper.function_name == function_name)
        {
          return &helper;
        }
      }
      return nullptr;
    }

    static const GLSLClosureCallback* find_glsl_closure_callback(
      const Span<GLSLClosureCallback> callbacks, const StringRef function_name)
    {
      for (const GLSLClosureCallback& callback : callbacks)
      {
        if (callback.function.name == function_name)
        {
          return &callback;
        }
      }
      return nullptr;
    }

    static std::string build_glsl_closure_callback_helper_block(
      const Span<GLSLClosureCallbackHelper> helpers)
    {
      if (helpers.is_empty())
      {
        return "";
      }

      std::stringstream ss;
      /* Prototypes are redeclarations inside the MSL wrapper class. */
      ss << "#ifndef GPU_METAL\n";
      for (const GLSLClosureCallbackHelper& helper : helpers)
      {
        ss << "void " << helper.sub_function_name << "(";
        bool needs_separator = false;
        for (const int i : helper.input_types.index_range())
        {
          if (needs_separator)
          {
            ss << ", ";
          }
          ss << shader_numeric::glsl_name(helper.input_types[i]) << " in" << i;
          needs_separator = true;
        }
        for (const int i : helper.output_types.index_range())
        {
          if (needs_separator)
          {
            ss << ", ";
          }
          ss << "out " << shader_numeric::glsl_name(helper.output_types[i]) << " out"
             << i;
          needs_separator = true;
        }
        ss << ");\n";
      }
      ss << "#endif\n\n";
      return ss.str();
    }

    static std::string make_wrapper_matrix_constructor_expression(const GLSLBoundaryType type,
                                                                  const StringRef type_name,
                                                                  const StringRef matrix_name)
    {
      switch (type) {
        case GLSLBoundaryType::Mat2:
          return "mat2(" + std::string(matrix_name) + "[0].xy, " +
                 std::string(matrix_name) + "[1].xy)";
        case GLSLBoundaryType::Mat3:
          return "mat3(" + std::string(matrix_name) + "[0].xyz, " +
                 std::string(matrix_name) + "[1].xyz, " + std::string(matrix_name) + "[2].xyz)";
        case GLSLBoundaryType::Mat4:
          return std::string(matrix_name);
        default:
          BLI_assert_unreachable();
          return std::string(type_name) + "(" + std::string(matrix_name) + ")";
      }
    }

    static std::string make_wrapper_matrix_output_expression(const GLSLBoundaryType type,
                                                             const StringRef value_name)
    {
      switch (type) {
        case GLSLBoundaryType::Mat2:
          return "mat4(vec4(" + std::string(value_name) + "[0], 0.0, 0.0), vec4(" +
                 std::string(value_name) + "[1], 0.0, 0.0), vec4(0.0, 0.0, 1.0, 0.0), "
                 "vec4(0.0, 0.0, 0.0, 1.0))";
        case GLSLBoundaryType::Mat3:
          return "mat4(vec4(" + std::string(value_name) + "[0], 0.0), vec4(" +
                 std::string(value_name) + "[1], 0.0), vec4(" + std::string(value_name) +
                 "[2], 0.0), vec4(0.0, 0.0, 0.0, 1.0))";
        case GLSLBoundaryType::Mat4:
          return std::string(value_name);
        default:
          BLI_assert_unreachable();
          return std::string(value_name);
      }
    }

    static void append_glsl_closure_callback_input_expressions(
        const GLSLFunctionParam &param,
        const Span<GPUType> input_types,
        int &r_input_index,
        Vector<std::string> &r_expressions)
    {
      const GPUType transport_type = input_types[r_input_index++];
      if (param.split_vec4) {
        r_expressions.append(param.name + ".xyz");
        r_expressions.append(param.name + ".w");
        r_input_index++;
      }
      else if (param.type == GLSLBoundaryType::Vec3 && transport_type == GPU_VEC4) {
        r_expressions.append("vec4(" + param.name + ", 1.0)");
      }
      else if (glsl_boundary_type_is_matrix(param.type)) {
        r_expressions.append(make_wrapper_matrix_output_expression(param.type, param.name));
      }
      else if (glsl_boundary_type_is_boolean_vector(param.type)) {
        r_expressions.append(std::string(glsl_boolean_vector_transport_type(param.type)) +
                             "(" + param.name + ")");
      }
      else {
        r_expressions.append(param.name);
      }
    }

    static std::string glsl_closure_callback_output_expression(
        const GLSLFunctionParam &param, const Span<GPUType> output_types, int &r_output_index)
    {
      const int index = r_output_index++;
      const std::string value = "npr_closure_callback_out_" + std::to_string(index);
      if (param.split_vec4) {
        return "vec4(" + value + ".xyz, npr_closure_callback_out_" +
               std::to_string(r_output_index++) + ")";
      }
      if (param.type == GLSLBoundaryType::Vec3 && output_types[index] == GPU_VEC4) {
        return value + ".rgb";
      }
      if (glsl_boundary_type_is_matrix(param.type)) {
        return make_wrapper_matrix_constructor_expression(param.type, param.type_name, value);
      }
      if (glsl_boundary_type_is_boolean_vector(param.type)) {
        return param.type_name + "(" + value + ")";
      }
      return value;
    }

    static std::string build_glsl_closure_callback_body(
      const GLSLClosureCallback& callback, const GLSLClosureCallbackHelper& helper)
    {
      std::stringstream ss;
      for (const int i : helper.output_types.index_range())
      {
        ss << "\n  " << shader_numeric::glsl_name(helper.output_types[i])
           << " npr_closure_callback_out_" << i << ";";
      }

      Vector<std::string> call_arguments;
      int input_index = 0;
      for (const GLSLFunctionParam& param : callback.function.params)
      {
        if (param.qualifier != GLSLFunctionParam::Qualifier::Out)
        {
          append_glsl_closure_callback_input_expressions(
            param, helper.input_types, input_index, call_arguments);
        }
      }
      BLI_assert(input_index == helper.input_types.size());
      for (const int i : helper.output_types.index_range())
      {
        call_arguments.append("npr_closure_callback_out_" + std::to_string(i));
      }

      ss << "\n  " << helper.sub_function_name << "(";
      for (const int i : call_arguments.index_range())
      {
        if (i != 0)
        {
          ss << ", ";
        }
        ss << call_arguments[i];
      }
      ss << ");";

      int output_index = 0;
      std::optional<std::string> return_expression;
      if (callback.function.return_type != GLSLBoundaryType::Void)
      {
        GLSLFunctionParam result;
        result.name = "Result";
        result.type = callback.function.return_type;
        result.split_vec4 = callback.function.split_return();
        result.type_name = callback.function.return_type_name;
        result.dimensions = glsl_boundary_dimensions(result.type);
        result.qualifier = GLSLFunctionParam::Qualifier::Out;
        result.meta = callback.function.return_meta;
        return_expression = glsl_closure_callback_output_expression(
          result, helper.output_types, output_index);
      }
      for (const GLSLFunctionParam& param : callback.function.params)
      {
        if (param.qualifier == GLSLFunctionParam::Qualifier::Out)
        {
          ss << "\n  " << param.name << " = " <<
            glsl_closure_callback_output_expression(param, helper.output_types, output_index) <<
            ";";
        }
      }
      BLI_assert(output_index == helper.output_types.size());
      if (return_expression.has_value())
      {
        ss << "\n  return " << *return_expression << ";";
      }
      ss << "\n";
      return ss.str();
    }

    static bool rewrite_glsl_source_for_closure_callbacks(
      const StringRef source,
      const Span<std::string> function_names,
      const Span<GLSLClosureCallback> callbacks,
      const Span<GLSLClosureCallbackHelper> helpers,
      std::string& r_rewritten_source,
      std::string& r_error)
    {
      if (helpers.is_empty())
      {
        r_rewritten_source = source;
        return true;
      }

      const Vector<GLSLToken> tokens = tokenize_glsl_source(source);
      Vector<GLSLFunctionDefinition> functions;
      if (!find_all_top_level_glsl_function_definitions(
            tokens, function_names, functions, r_error))
      {
        return false;
      }

      struct Replacement
      {
        int64_t start;
        int64_t end;
        std::string body;
      };
      Vector<Replacement> replacements;
      for (const GLSLClosureCallbackHelper& helper : helpers)
      {
        const GLSLClosureCallback* callback = find_glsl_closure_callback(callbacks,
          helper.function_name);
        const GLSLFunctionDefinition* function = find_glsl_function_definition_by_name(
          functions, helper.function_name);
        if (callback == nullptr || function == nullptr || function->body_source_start < 0 ||
            function->body_source_end < function->body_source_start)
        {
          r_error = "Could not locate the function body for connected GLSL closure callback '" +
            helper.function_name + "'";
          return false;
        }
        replacements.append({function->body_source_start,
                             function->body_source_end,
                             build_glsl_closure_callback_body(*callback, helper)});
      }

      std::sort(replacements.begin(),
                replacements.end(),
                [](const Replacement& a, const Replacement& b) { return a.start > b.start; });
      r_rewritten_source = source;
      for (const Replacement& replacement : replacements)
      {
        r_rewritten_source.replace(replacement.start,
                                   replacement.end - replacement.start,
                                   replacement.body);
      }
      return true;
    }

    static std::string build_closure_sampler_helper_block(
      const Span<GLSLClosureSampleHelper> closure_helpers)
    {
      if (closure_helpers.is_empty())
      {
        return "";
      }

      std::stringstream ss;
      for (const GLSLClosureSampleHelper& helper : closure_helpers)
      {
        if (helper.is_fallback_white)
        {
          continue;
        }
        switch (helper.return_type)
        {
        case GPU_FLOAT:
          ss << "float " << helper.sub_function_name << "();\n";
          break;
        case GPU_VEC3:
          ss << "vec3 " << helper.sub_function_name << "();\n";
          break;
        case GPU_VEC4:
        default:
          ss << "vec4 " << helper.sub_function_name << "();\n";
          break;
        }
      }
      ss << "\n";
      for (const GLSLClosureSampleHelper& helper : closure_helpers)
      {
        if (helper.is_fallback_white)
        {
          continue;
        }
        const char* coordinate_type = helper.coordinate_type == GPU_VEC3 ? "vec3" : "vec2";
        ss << coordinate_type << " " << helper.uv_global_name << " = " << coordinate_type
           << "(0.0);\n";
      }
      ss << "\n";
      for (const GLSLClosureSampleHelper& helper : closure_helpers)
      {
        const char* coordinate_type = helper.coordinate_type == GPU_VEC3 ? "vec3" : "vec2";
        const char* coordinate_name = helper.coordinate_type == GPU_VEC3 ? "coord" : "uv";
        ss << "vec4 " << helper.helper_name << "(" << coordinate_type << " " << coordinate_name
           << ")\n{\n";
        if (helper.is_fallback_white)
        {
          ss << "  return vec4(1.0);\n";
          ss << "}\n\n";
          continue;
        }
        ss << "  " << helper.uv_global_name << " = " << coordinate_name << ";\n";
        switch (helper.return_type)
        {
        case GPU_FLOAT:
          ss << "  return vec4(vec3(" << helper.sub_function_name << "()), 1.0);\n";
          break;
        case GPU_VEC3:
          ss << "  return vec4(" << helper.sub_function_name << "(), 1.0);\n";
          break;
        case GPU_VEC4:
        default:
          ss << "  return " << helper.sub_function_name << "();\n";
          break;
        }
        ss << "}\n\n";
      }
      return ss.str();
    }

    static std::string build_glsl_geometry_helper_block()
    {
      return R"GLSL(
#if defined(GPU_FRAGMENT_SHADER) && (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(MAT_DEPTH) || defined(MAT_SHADOW) || defined(NPR_SHADER))
vec3 glsl_position()
{
  return g_data.P;
}

vec3 glsl_normal()
{
  return g_data.N;
}

vec3 glsl_true_normal()
{
  return g_data.Ng;
}

vec3 glsl_incoming()
{
  return coordinate_incoming(g_data.P);
}
#else
vec3 glsl_position()
{
  return vec3(0.0);
}

vec3 glsl_normal()
{
  return vec3(0.0);
}

vec3 glsl_true_normal()
{
  return vec3(0.0);
}

vec3 glsl_incoming()
{
  return vec3(0.0);
}
#endif

)GLSL";
    }

    static std::string build_glsl_matrix_helper_block()
    {
      return R"GLSL(
/* Draw-view transform helpers for GLSL Function.
 * View/projection use the current draw ViewMatrices (includes overscan / film crop / TAA jitter).
 * Enabled in vertex+fragment (vertex required for true Displacement).
 * Model helpers are only live on object surface-like paths; Filter (MAT_FILTER) stubs them. */

#if (defined(GPU_VERTEX_SHADER) || defined(GPU_FRAGMENT_SHADER)) && \
    (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(MAT_DEPTH) || \
     defined(MAT_SHADOW) || defined(NPR_SHADER) || defined(MAT_FILTER))
mat4 glsl_view_matrix()
{
  return view_matrices_get().viewmat;
}
mat4 glsl_view_matrix_inverse()
{
  return view_matrices_get().viewinv;
}
mat4 glsl_projection_matrix()
{
  return view_matrices_get().winmat;
}
mat4 glsl_projection_matrix_inverse()
{
  return view_matrices_get().wininv;
}
mat4 glsl_view_projection_matrix()
{
  const ViewMatrices view = view_matrices_get();
  return view.winmat * view.viewmat;
}
mat4 glsl_view_projection_matrix_inverse()
{
  const ViewMatrices view = view_matrices_get();
  return view.viewinv * view.wininv;
}
#else
mat4 glsl_view_matrix()
{
  return mat4(1.0);
}
mat4 glsl_view_matrix_inverse()
{
  return mat4(1.0);
}
mat4 glsl_projection_matrix()
{
  return mat4(1.0);
}
mat4 glsl_projection_matrix_inverse()
{
  return mat4(1.0);
}
mat4 glsl_view_projection_matrix()
{
  return mat4(1.0);
}
mat4 glsl_view_projection_matrix_inverse()
{
  return mat4(1.0);
}
#endif

#if (defined(GPU_VERTEX_SHADER) || defined(GPU_FRAGMENT_SHADER)) && \
    (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(MAT_DEPTH) || \
     defined(MAT_SHADOW) || defined(NPR_SHADER)) && !defined(MAT_FILTER)
mat4 glsl_model_matrix()
{
  return object_matrices_get().model;
}
mat4 glsl_model_matrix_inverse()
{
  return object_matrices_get().model_inverse;
}
mat4 glsl_model_view_matrix()
{
  const ViewMatrices view = view_matrices_get();
  const ObjectMatrices obj = object_matrices_get();
  return view.viewmat * obj.model;
}
mat4 glsl_model_view_projection_matrix()
{
  const ViewMatrices view = view_matrices_get();
  const ObjectMatrices obj = object_matrices_get();
  return view.winmat * (view.viewmat * obj.model);
}
mat3 glsl_normal_matrix()
{
  /* Match normal_transform_object_to_world: N' = N * mat3(model_inverse)
   * for column vectors that is N' = transpose(mat3(model_inverse)) * N. */
  const ObjectMatrices obj = object_matrices_get();
  return transpose(to_float3x3(obj.model_inverse));
}
#else
mat4 glsl_model_matrix()
{
  return mat4(1.0);
}
mat4 glsl_model_matrix_inverse()
{
  return mat4(1.0);
}
mat4 glsl_model_view_matrix()
{
  return mat4(1.0);
}
mat4 glsl_model_view_projection_matrix()
{
  return mat4(1.0);
}
mat3 glsl_normal_matrix()
{
  return mat3(1.0);
}
#endif

/* Convert normalized draw-view projection coordinates to Stencil Value / Render Info UVs. */
vec2 glsl_stencil_uv(vec2 view_uv)
{
#if defined(GPU_FRAGMENT_SHADER) && \
    (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(NPR_SHADER))
  return view_uv * vec2(uniform_buf.film.render_extent) /
         max(vec2(uniform_buf.film.extent), vec2(1.0)) *
         uniform_buf.camera.uv_scale + uniform_buf.camera.uv_bias;
#else
  return view_uv;
#endif
}

)GLSL";
    }

    static std::string build_glsl_lightprobe_helper_block()
    {
      return R"GLSL(
#if defined(GPU_FRAGMENT_SHADER) && (defined(MAT_DEFERRED) || defined(MAT_FORWARD) || defined(NPR_SHADER))
vec3 glsl_ambient_lighting()
{
#if defined(CREATE_INFO_eevee_LightprobeRenderData)
  vec4 reflection;
  vec4 irradiance;
  vec4 combined;
  node_light_probe_color(vec3(0.0), 1.0, reflection, irradiance, combined);
  return max(irradiance.rgb, vec3(0.0));
#else
  return vec3(0.0);
#endif
}
#else
vec3 glsl_ambient_lighting()
{
  return vec3(0.0);
}
#endif

)GLSL";
    }

    /* User GLSL is compiled as-is by OpenGL and Vulkan, but on Metal it goes through the MSL
     * translation, which does not cover everything GLSL allows:
     * - Matrix casts such as `mat3(some_mat4)` are not MSL constructors. Route them to the
     *   `__matNxN` overloads of `gpu_shader_msl_matrix_legacy.msl` (as done for Python shaders).
     *   Function-like macros only expand when followed by `(`, so `mat3` declarations still use
     *   the type alias.
     * - Valid GLSL identifiers that are MSL keywords. Only rename the ones that no compatibility
     *   macro expands to (`thread` and `constant` are produced by `out`, `inout`, `static`...). */
    static constexpr const char *glsl_user_source_msl_compat_begin =
      "#ifdef GPU_METAL\n"
      "#  define mat2(...) __mat2x2(__VA_ARGS__)\n"
      "#  define mat3(...) __mat3x3(__VA_ARGS__)\n"
      "#  define mat4(...) __mat4x4(__VA_ARGS__)\n"
      "#  define mat2x2(...) __mat2x2(__VA_ARGS__)\n"
      "#  define mat3x3(...) __mat3x3(__VA_ARGS__)\n"
      "#  define mat4x4(...) __mat4x4(__VA_ARGS__)\n"
      "#  define vertex glsl_user_vertex\n"
      "#  define fragment glsl_user_fragment\n"
      "#  define kernel glsl_user_kernel\n"
      "#  define device glsl_user_device\n"
      "#endif\n";
    static constexpr const char *glsl_user_source_msl_compat_end =
      "#ifdef GPU_METAL\n"
      "#  undef mat2\n"
      "#  undef mat3\n"
      "#  undef mat4\n"
      "#  undef mat2x2\n"
      "#  undef mat3x3\n"
      "#  undef mat4x4\n"
      "#  undef vertex\n"
      "#  undef fragment\n"
      "#  undef kernel\n"
      "#  undef device\n"
      "#endif\n";

    static std::string build_namespaced_glsl_source(const StringRef prefix,
      const Span<std::string> function_names,
      const Span<std::string> global_names,
      const Span<GLSLDefineMeta> defines,
      const StringRef define_block,
      const StringRef source,
      const Span<GLSLClosureSampleHelper> closure_helpers,
      const Span<GLSLClosureCallbackHelper> callback_helpers)
    {
      std::stringstream ss;
      ss << build_glsl_closure_callback_helper_block(callback_helpers);
      ss << build_closure_sampler_helper_block(closure_helpers);
      ss << "#define sample2D sampler2D\n";
      for (const std::string& name : global_names)
      {
        ss << "#define " << name << " " << prefix << name << "\n";
      }
      for (const std::string& name : function_names)
      {
        ss << "#define " << name << " " << prefix << name << "\n";
      }
      if (!define_block.is_empty())
      {
        ss << define_block;
      }
      ss << glsl_user_source_msl_compat_begin;
      ss << "\n" << source;
      if (!source.is_empty() && source[source.size() - 1] != '\n')
      {
        ss << "\n";
      }
      ss << glsl_user_source_msl_compat_end;
      for (const GLSLDefineMeta& define : defines)
      {
        ss << "#undef " << define.name << "\n";
      }
      for (const std::string& name : function_names)
      {
        ss << "#undef " << name << "\n";
      }
      for (const std::string& name : global_names)
      {
        ss << "#undef " << name << "\n";
      }
      ss << "#undef sample2D\n";
      return ss.str();
    }

    static StringRefNull emitted_type_name(const GLSLFunctionParam& param,
      const GLSLSamplerSourceKind sampler_source_kind)
    {
      if (glsl_param_uses_color_socket(param))
      {
        return StringRefNull("vec4");
      }
      if (glsl_boundary_type_is_boolean_vector(param.type))
      {
        return glsl_boolean_vector_transport_type(param.type);
      }
      if (!glsl_boundary_type_is_sampler(param.type))
      {
        return param.type_name;
      }
      if (sampler_source_kind == GLSLSamplerSourceKind::ImageHandle) {
        return StringRefNull("TextureHandle");
      }
      if (ELEM(sampler_source_kind,
               GLSLSamplerSourceKind::ClosureOutput,
               GLSLSamplerSourceKind::FallbackWhite))
      {
        return StringRefNull("float");
      }
      return sampler_type_name(param.type);
    }

    static StringRefNull emitted_type_name(const GLSLBoundaryType type, const StringRefNull type_name)
    {
      if (glsl_boundary_type_is_boolean_vector(type)) {
        return glsl_boolean_vector_transport_type(type);
      }
      return type_name;
    }

    static std::string make_wrapper_split_vec4_expression(const StringRef vector_name)
    {
      const std::string name = std::string(vector_name);
      return "vec4(" + name + ", " + make_split_vec4_w_socket_identifier(name) + ")";
    }

    static void append_wrapper_split_vec4_assignment(std::stringstream& ss,
                                                     const StringRef output_name,
                                                     const StringRef value_name)
    {
      ss << "  " << output_name << " = " << value_name << ".xyz;\n";
      ss << "  " << make_split_vec4_w_socket_identifier(output_name) << " = " << value_name
         << ".w;\n";
    }

    static void append_wrapper_matrix_assignment(std::stringstream& ss,
                                                 const bool matrix_columns,
                                                 const GLSLBoundaryType type,
                                                 const StringRef output_name,
                                                 const StringRef value_name)
    {
      if (matrix_columns) {
        for (const int column : IndexRange(glsl_matrix_columns(type))) {
          const std::string name = matrix_column_identifier(output_name, column);
          const std::string value = std::string(value_name) + "[" + std::to_string(column) + "]";
          if (type == GLSLBoundaryType::Mat4) {
            append_wrapper_split_vec4_assignment(ss, name, value);
          }
          else {
            ss << "  " << name << " = " << value << ";\n";
          }
        }
        return;
      }
      ss << "  " << output_name << " = " << make_wrapper_matrix_output_expression(type, value_name)
         << ";\n";
    }

    static std::string wrapper_argument_expression(const bNode& node, const GLSLFunctionParam& param)
    {
      if (param.meta.default_expression.has_value() &&
        !glsl_function_input_is_directly_linked(node, param))
      {
        return *param.meta.default_expression;
      }
      const std::string argument_name = make_wrapper_argument_name("in", param.name);
      if (glsl_param_uses_color_socket(param) && param.type == GLSLBoundaryType::Vec3)
      {
        return argument_name + ".rgb";
      }
      if (param.split_vec4)
      {
        return make_wrapper_split_vec4_expression(argument_name);
      }
      if (glsl_boundary_type_is_matrix(param.type))
      {
        if (uses_matrix_columns(node)) {
          std::string expression = param.type_name + "(";
          for (const int column : IndexRange(glsl_matrix_columns(param.type))) {
            if (column != 0) {
              expression += ", ";
            }
            const std::string name = matrix_column_identifier(argument_name, column);
            expression += param.type == GLSLBoundaryType::Mat4 ?
                              make_wrapper_split_vec4_expression(name) : name;
          }
          return expression + ")";
        }
        return make_wrapper_matrix_constructor_expression(param.type, param.type_name, argument_name);
      }
      if (glsl_boundary_type_is_boolean_vector(param.type)) {
        return param.type_name + "(" + argument_name + ")";
      }
      return argument_name;
    }

    static bool glsl_boundary_type_uses_output_temp(const GLSLBoundaryType type, const bool split_vec4)
    {
      return split_vec4 || type == GLSLBoundaryType::Struct ||
             glsl_boundary_type_is_boolean_vector(type) || glsl_boundary_type_is_matrix(type);
    }

    static void foreach_bundle_leaf(const GLSLBundleField &field,
                                    const std::string &path,
                                    const FunctionRef<void(const GLSLBundleField &, StringRef)> fn)
    {
      if (field.members.is_empty()) {
        fn(field, path);
        return;
      }
      for (const GLSLBundleField &member : field.members) {
        foreach_bundle_leaf(member, path + "." + member.name, fn);
      }
    }

    static std::string bundle_default_function_name(const GLSLParseResult &parsed, StringRef path)
    {
      return parsed.wrapper_name + "_default_" +
             shader_glsl_bundle_leaf_identifier("default", path);
    }

    static void append_bundle_default_helpers(std::stringstream &ss,
                                              const GLSLParseResult &parsed,
                                              const GLSLBundleField &field,
                                              const std::string &path)
    {
      if (field.default_expression) {
        ss << field.type_name << ' ' << bundle_default_function_name(parsed, path)
           << "() { return " << *field.default_expression << "; }\n";
      }
      for (const GLSLBundleField &member : field.members) {
        append_bundle_default_helpers(ss, parsed, member, path + "." + member.name);
      }
    }

    static std::string bundle_input_expression(const bNode &node,
                                               const GLSLParseResult &parsed,
                                               const GLSLBundleField &field,
                                               const StringRef root_identifier,
                                               const std::string &path)
    {
      if (field.default_expression && node.runtime->glsl_bundle_lowering &&
          node.runtime->glsl_bundle_lowering->default_fields.contains(path))
      {
        return bundle_default_function_name(parsed, path) + "()";
      }
      if (!field.members.is_empty()) {
        std::string expression = (field.matrix ? field.type_name :
                                                 parsed.source_prefix + field.type_name) +
                                 "(";
        for (int i = 0; i < field.members.size(); i++) {
          if (i) {
            expression += ", ";
          }
          const GLSLBundleField &member = field.members[i];
          expression += bundle_input_expression(
              node, parsed, member, root_identifier, path + "." + member.name);
        }
        return expression + ")";
      }
      const std::string argument = shader_glsl_bundle_leaf_identifier(root_identifier, path);
      if (field.subtype == PROP_BOOL_VECTOR) {
        return field.type_name + "(" + argument + ")";
      }
      if (field.socket_type == SOCK_RGBA && field.dimensions == 3) {
        return argument + ".rgb";
      }
      return argument;
    }

    static void append_bundle_output_assignments(std::stringstream &ss,
                                                 const GLSLBundleField &field,
                                                 StringRef root_identifier,
                                                 const std::string &path,
                                                 const std::string &value)
    {
      if (!field.members.is_empty()) {
        for (int i = 0; i < field.members.size(); i++) {
          const GLSLBundleField &member = field.members[i];
          append_bundle_output_assignments(
              ss,
              member,
              root_identifier,
              path + "." + member.name,
              value + (field.matrix ? "[" + std::to_string(i) + "]" : "." + member.name));
        }
        return;
      }
      ss << "  " << shader_glsl_bundle_leaf_identifier(root_identifier, path) << " = ";
      if (field.subtype == PROP_BOOL_VECTOR) {
        ss << glsl_boolean_vector_transport_type(glsl_boundary_type_from_name(field.type_name))
           << "(" << value << ")";
      }
      else if (field.socket_type == SOCK_RGBA && field.dimensions == 3) {
        ss << "vec4(" << value << ", 1.0)";
      }
      else {
        ss << value;
      }
      ss << ";\n";
    }

    static StringRefNull bundle_transport_type(const GLSLBundleField &field)
    {
      if (field.socket_type == SOCK_RGBA) {
        return "vec4";
      }
      return emitted_type_name(glsl_boundary_type_from_name(field.type_name), field.type_name.c_str());
    }

    static std::string build_wrapper_glsl_source(
      const bNode& node,
      const GLSLParseResult& parse_result,
      const Map<std::string, GLSLSamplerSourceKind>& sampler_source_kinds)
    {
      const GLSLFunctionDefinition& function = parse_result.analysis->function;
      const bool uses_expression_defaults = [&]() {
        if (function.return_bundle) {
          return true;
        }
        for (const GLSLFunctionParam &param : function.params) {
          if (param.bundle || param.meta.default_expression.has_value()) {
            return true;
          }
        }
        return false;
      }();

      std::stringstream ss;
      if (uses_expression_defaults)
      {
        for (const std::string& name : parse_result.analysis->global_names)
        {
          ss << "#define " << name << " " << parse_result.source_prefix << name << "\n";
        }
        for (const std::string& name : parse_result.analysis->function_names)
        {
          ss << "#define " << name << " " << parse_result.source_prefix << name << "\n";
        }
        ss << "\n";
      }
      for (const GLSLFunctionParam &param : function.params) {
        if (param.bundle && glsl_param_has_input_socket(param)) {
          append_bundle_default_helpers(ss, parse_result, *param.bundle, param.name);
        }
      }
      ss << "void " << parse_result.wrapper_name << "(";
      bool need_comma = false;
      auto append_wrapper_input = [&](const StringRefNull type_name, const StringRef name)
        {
          if (need_comma)
          {
            ss << ", ";
          }
          ss << type_name << " " << name;
          need_comma = true;
        };
      auto append_wrapper_output = [&](const StringRefNull type_name, const StringRef name)
        {
          if (need_comma)
          {
            ss << ", ";
          }
          ss << "out " << type_name << " " << name;
          need_comma = true;
        };
      auto append_wrapper_split_vec4_input = [&](const StringRef name)
        {
          append_wrapper_input("vec3", name);
          append_wrapper_input("float", make_split_vec4_w_socket_identifier(name));
        };
      auto append_wrapper_split_vec4_output = [&](const StringRef name)
        {
          append_wrapper_output("vec3", name);
          append_wrapper_output("float", make_split_vec4_w_socket_identifier(name));
        };
      auto append_wrapper_matrix = [&](GLSLBoundaryType type, StringRef name, const auto &append) {
        if (!function.matrix_columns) {
          append("mat4", name);
          return;
        }
        for (const int column : IndexRange(glsl_matrix_columns(type))) {
          const std::string identifier = matrix_column_identifier(name, column);
          append(type == GLSLBoundaryType::Mat2 ? "vec2" : "vec3", identifier);
          if (type == GLSLBoundaryType::Mat4) {
            append("float", make_split_vec4_w_socket_identifier(identifier));
          }
        }
      };
      for (const GLSLFunctionParam& param : function.params)
      {
        if (!glsl_param_has_input_socket(param))
        {
          continue;
        }
        if (param.bundle) {
          foreach_bundle_leaf(
              *param.bundle, param.name, [&](const GLSLBundleField &field, StringRef path) {
                append_wrapper_input(bundle_transport_type(field),
                                     shader_glsl_bundle_leaf_identifier(param.identifier, path));
              });
          continue;
        }
        const std::string input_name = make_wrapper_argument_name("in", param.name);
        if (param.split_vec4)
        {
          append_wrapper_split_vec4_input(input_name);
          continue;
        }
        if (glsl_boundary_type_is_matrix(param.type))
        {
          append_wrapper_matrix(param.type, input_name, append_wrapper_input);
          continue;
        }
        const GLSLSamplerSourceKind source_kind = sampler_source_kinds.lookup_ptr(param.name) ?
          *sampler_source_kinds.lookup_ptr(param.name) :
          GLSLSamplerSourceKind::None;
        append_wrapper_input(emitted_type_name(param, source_kind), input_name);
      }
      if (function.return_type != GLSLBoundaryType::Void)
      {
        if (function.return_bundle) {
          foreach_bundle_leaf(*function.return_bundle,
                              "return",
                              [&](const GLSLBundleField &field, StringRef path) {
                                append_wrapper_output(bundle_transport_type(field),
                                                      shader_glsl_bundle_leaf_identifier(
                                                          result_socket_identifier, path));
                              });
        }
        else if (function.split_return()) {
          append_wrapper_split_vec4_output("out_result");
        }
        else if (glsl_boundary_type_is_matrix(function.return_type))
        {
          append_wrapper_matrix(function.return_type, "out_result", append_wrapper_output);
        }
        else
        {
          append_wrapper_output(emitted_type_name(function.return_type, function.return_type_name.c_str()),
            "out_result");
        }
      }
      for (const GLSLFunctionParam& param : function.params)
      {
        if (!glsl_param_has_output_socket(param))
        {
          continue;
        }
        if (param.bundle) {
          foreach_bundle_leaf(
              *param.bundle, param.name, [&](const GLSLBundleField &field, StringRef path) {
                append_wrapper_output(bundle_transport_type(field),
                                      shader_glsl_bundle_leaf_identifier(param.identifier, path));
              });
        }
        else if (param.split_vec4) {
          append_wrapper_split_vec4_output(make_wrapper_argument_name("out", param.name));
        }
        else if (glsl_boundary_type_is_matrix(param.type))
        {
          append_wrapper_matrix(param.type, make_wrapper_argument_name("out", param.name), append_wrapper_output);
        }
        else
        {
          append_wrapper_output(emitted_type_name(param.type, param.type_name.c_str()),
            make_wrapper_argument_name("out", param.name));
        }
      }
      ss << ")\n{\n";
      if (glsl_boundary_type_uses_output_temp(function.return_type, function.split_return()))
      {
        if (function.split_return())
        {
          ss << "  vec4 " << make_wrapper_vec4_temp_name("out_result") << ";\n";
        }
        else
        {
          ss << "  " << (function.return_bundle ? parse_result.source_prefix : "")
             << function.return_type_name << " " << make_wrapper_temp_name("out_result") << ";\n";
        }
      }
      for (const GLSLFunctionParam& param : function.params)
      {
        if (glsl_param_has_output_socket(param) && glsl_boundary_type_uses_output_temp(param.type, param.split_vec4))
        {
          if (param.split_vec4)
          {
            ss << "  vec4 "
              << make_wrapper_vec4_temp_name(make_wrapper_argument_name("out", param.name))
              << ";\n";
          }
          else
          {
            ss << "  " << (param.bundle ? parse_result.source_prefix : "") << param.type_name
               << " " << make_wrapper_temp_name(make_wrapper_argument_name("out", param.name))
               << ";\n";
          }
        }
      }
      ss << "  ";
      if (function.return_type != GLSLBoundaryType::Void)
      {
        if (function.split_return())
        {
          ss << make_wrapper_vec4_temp_name("out_result") << " = ";
        }
        else if (glsl_boundary_type_uses_output_temp(function.return_type, function.split_return()))
        {
          ss << make_wrapper_temp_name("out_result") << " = ";
        }
        else
        {
          ss << "out_result = ";
        }
      }
      ss << parse_result.source_prefix << function.name << "(";
      need_comma = false;
      for (const GLSLFunctionParam& param : function.params)
      {
        if (need_comma)
        {
          ss << ", ";
        }
        if (glsl_param_has_output_socket(param))
        {
          if (param.split_vec4)
          {
            ss << make_wrapper_vec4_temp_name(make_wrapper_argument_name("out", param.name));
          }
          else if (glsl_boundary_type_uses_output_temp(param.type, param.split_vec4))
          {
            ss << make_wrapper_temp_name(make_wrapper_argument_name("out", param.name));
          }
          else
          {
            ss << make_wrapper_argument_name("out", param.name);
          }
        }
        else
        {
          if (param.bundle) {
            ss << bundle_input_expression(
                node, parse_result, *param.bundle, param.identifier, param.name);
          }
          else {
            ss << wrapper_argument_expression(node, param);
          }
        }
        need_comma = true;
      }
      ss << ");\n";
      if (function.return_bundle) {
        append_bundle_output_assignments(ss,
                                         *function.return_bundle,
                                         result_socket_identifier,
                                         "return",
                                         make_wrapper_temp_name("out_result"));
      }
      else if (function.split_return()) {
        append_wrapper_split_vec4_assignment(ss, "out_result", make_wrapper_vec4_temp_name("out_result"));
      }
      else if (glsl_boundary_type_is_matrix(function.return_type))
      {
        append_wrapper_matrix_assignment(
          ss, function.matrix_columns, function.return_type, "out_result", make_wrapper_temp_name("out_result"));
      }
      else if (glsl_boundary_type_is_boolean_vector(function.return_type))
      {
        ss << "  out_result = " << glsl_boolean_vector_transport_type(function.return_type)
           << "(" << make_wrapper_temp_name("out_result") << ");\n";
      }
      for (const GLSLFunctionParam& param : function.params)
      {
        if (glsl_param_has_output_socket(param) && glsl_boundary_type_uses_output_temp(param.type, param.split_vec4))
        {
          const std::string output_name = make_wrapper_argument_name("out", param.name);
          if (param.bundle) {
            append_bundle_output_assignments(ss,
                                             *param.bundle,
                                             param.identifier,
                                             param.name,
                                             make_wrapper_temp_name(output_name));
          }
          else if (param.split_vec4) {
            const std::string temp_name = make_wrapper_vec4_temp_name(output_name);
            append_wrapper_split_vec4_assignment(ss, output_name, temp_name);
          }
          else if (glsl_boundary_type_is_matrix(param.type))
          {
            append_wrapper_matrix_assignment(
              ss, function.matrix_columns, param.type, output_name, make_wrapper_temp_name(output_name));
          }
          else if (glsl_boundary_type_is_boolean_vector(param.type))
          {
            ss << "  " << output_name << " = "
               << glsl_boolean_vector_transport_type(param.type) << "("
               << make_wrapper_temp_name(output_name) << ");\n";
          }
        }
      }
      ss << "}\n";
      if (uses_expression_defaults)
      {
        for (const std::string& name : parse_result.analysis->function_names)
        {
          ss << "#undef " << name << "\n";
        }
        for (const std::string& name : parse_result.analysis->global_names)
        {
          ss << "#undef " << name << "\n";
        }
      }
      return ss.str();
    }

    static bool add_unique_generated_identifier(Set<std::string>& identifiers,
                                                const std::string& identifier,
                                                const StringRef scope,
                                                std::string& r_error)
    {
      if (identifiers.add(identifier))
      {
        return true;
      }
      r_error = "Generated GLSL Function " + std::string(scope) + " identifier '" + identifier +
        "' is duplicated after splitting vec4 or matrix boundary sockets; rename parameters that "
        "end with generated suffixes such as _w or _tmp";
      return false;
    }

    static bool add_generated_boundary_identifiers(const GLSLFunctionDefinition &function,
                                                   Set<std::string>& identifiers,
                                                   const GLSLBoundaryType type,
                                                   const StringRef base_identifier,
                                                   const StringRef scope,
                                                   std::string& r_error)
    {
      if (type == GLSLBoundaryType::Void)
      {
        return true;
      }
      if (function.matrix_columns && glsl_boundary_type_is_matrix(type)) {
        for (const int column : IndexRange(glsl_matrix_columns(type))) {
          const std::string name = matrix_column_identifier(base_identifier, column);
          if (!add_unique_generated_identifier(identifiers, name, scope, r_error) ||
              (type == GLSLBoundaryType::Mat4 &&
               !add_unique_generated_identifier(
                   identifiers, make_split_vec4_w_socket_identifier(name), scope, r_error)))
          {
            return false;
          }
        }
        return true;
      }
      if (!function.native_vectors && type == GLSLBoundaryType::Vec4)
      {
        return add_unique_generated_identifier(
                 identifiers, std::string(base_identifier), scope, r_error) &&
          add_unique_generated_identifier(
                 identifiers, make_split_vec4_w_socket_identifier(base_identifier), scope, r_error);
      }
      return add_unique_generated_identifier(
        identifiers, std::string(base_identifier), scope, r_error);
    }

    static bool validate_generated_glsl_function_identifiers(
      const GLSLFunctionDefinition& function, std::string& r_error)
    {
      Set<std::string> input_socket_identifiers;
      Set<std::string> output_socket_identifiers;
      Set<std::string> wrapper_identifiers;

      for (const GLSLFunctionParam& param : function.params)
      {
        if (glsl_param_has_input_socket(param) &&
            !add_generated_boundary_identifiers(function, input_socket_identifiers,
                                                param.type,
                                                param.identifier,
                                                "input socket",
                                                r_error))
        {
          return false;
        }
        if (glsl_param_has_output_socket(param))
        {
          const std::string output_identifier = make_socket_identifier("Out", param.name);
          if (!add_generated_boundary_identifiers(function, output_socket_identifiers,
                                                 param.type,
                                                 output_identifier,
                                                 "output socket",
                                                 r_error))
          {
            return false;
          }
        }
      }

      if (!add_generated_boundary_identifiers(function, output_socket_identifiers,
                                             function.return_type,
                                             result_socket_identifier,
                                             "output socket",
                                             r_error))
      {
        return false;
      }

      for (const GLSLFunctionParam& param : function.params)
      {
        if (glsl_param_has_input_socket(param))
        {
          const std::string input_name = make_wrapper_argument_name("in", param.name);
          if (!add_generated_boundary_identifiers(function,
                wrapper_identifiers, param.type, input_name, "wrapper", r_error))
          {
            return false;
          }
        }
        if (glsl_param_has_output_socket(param))
        {
          const std::string output_name = make_wrapper_argument_name("out", param.name);
          if (!add_generated_boundary_identifiers(function,
                wrapper_identifiers, param.type, output_name, "wrapper", r_error))
          {
            return false;
          }
          if (param.split_vec4 &&
              !add_unique_generated_identifier(wrapper_identifiers,
                                               make_wrapper_vec4_temp_name(output_name),
                                               "wrapper",
                                               r_error))
          {
            return false;
          }
          if (param.type != GLSLBoundaryType::Vec4 &&
              glsl_boundary_type_uses_output_temp(param.type, param.split_vec4) &&
              !add_unique_generated_identifier(wrapper_identifiers,
                                               make_wrapper_temp_name(output_name),
                                               "wrapper",
                                               r_error))
          {
            return false;
          }
        }
      }

      if (!add_generated_boundary_identifiers(function,
            wrapper_identifiers, function.return_type, "out_result", "wrapper", r_error))
      {
        return false;
      }
      if (function.split_return())
      {
        return add_unique_generated_identifier(wrapper_identifiers,
                                               make_wrapper_vec4_temp_name("out_result"),
                                               "wrapper",
                                               r_error);
      }
      if (glsl_boundary_type_uses_output_temp(function.return_type, function.split_return()))
      {
        return add_unique_generated_identifier(wrapper_identifiers,
                                               make_wrapper_temp_name("out_result"),
                                               "wrapper",
                                               r_error);
      }
      return true;
    }

    static bool build_specialized_glsl_sources(GPUMaterial* mat,
      const bNode& node,
      const GLSLParseResult& parse_result,
      std::string& r_library_source,
      std::string& r_wrapper_source,
      bool &r_uses_handles,
      std::string& r_error)
    {
      const GLSLSourceAnalysis &analysis = *parse_result.analysis;
      const std::string &stripped_source = analysis.source;
      const Vector<GLSLToken> &tokens = analysis.tokens;
      const Vector<GLSLFunctionDefinition> &all_functions = analysis.all_functions;
      const Map<std::string, GLSLSamplerSourceKind> source_kinds = resolve_sampler_source_kinds(
        node, analysis.function, true);
      for (const auto kind : source_kinds.values()) {
        r_uses_handles |= kind == GLSLSamplerSourceKind::ImageHandle;
      }
      if (!analysis.all_functions_valid)
      {
        r_error = analysis.all_functions_error;
        return false;
      }

      Vector<GLSLClosureFunctionBindings> bindings_by_function;
      if (!build_closure_sampler_bindings_by_function(
        tokens, all_functions, parse_result.analysis->function, source_kinds, bindings_by_function, r_error))
      {
        return false;
      }
      if (!validate_closure_sampler_bindings(tokens,
                                             all_functions,
                                             parse_result.analysis->function,
                                             source_kinds,
                                             bindings_by_function,
                                             r_error))
      {
        return false;
      }

      Vector<GLSLClosureSampleHelper> closure_helpers;
      for (const GLSLFunctionParam& param : parse_result.analysis->function.params)
      {
        const GLSLSamplerSourceKind* source_kind = source_kinds.lookup_ptr(param.name);
        if (source_kind == nullptr ||
            !ELEM(*source_kind,
                  GLSLSamplerSourceKind::ClosureOutput,
                  GLSLSamplerSourceKind::FallbackWhite))
        {
          continue;
        }

        GLSLClosureSampleHelper helper;
        const std::string sampler_dimension = param.type == GLSLBoundaryType::SampleCube ? "cube" :
                                              glsl_boundary_type_is_sample3d(param.type) ? "3d" :
                                                                                           "2d";
        const char* helper_prefix = *source_kind == GLSLSamplerSourceKind::FallbackWhite ?
          "glsl_sampler_fallback" :
          "glsl_sampler";
        const std::string helper_name = helper_prefix + sampler_dimension + "_" +
          std::to_string(node.identifier) + "_" + param.identifier;
        const std::string uv_global_name = helper_name +
          (glsl_boundary_type_is_sample3d(param.type) ? "_coord" : "_uv");
        if (*source_kind == GLSLSamplerSourceKind::FallbackWhite)
        {
          helper.param_name = param.name;
          helper.helper_name = helper_name;
          helper.coordinate_type = !glsl_boundary_type_is_sample2d(param.type) ? GPU_VEC3 :
                                                                                 GPU_VEC2;
          helper.is_fallback_white = true;
          closure_helpers.append(std::move(helper));
          continue;
        }
        if (!build_closure_sample_helper(
          mat, node, param, parse_result.source_filename, helper_name, uv_global_name, helper, r_error))
        {
          return false;
        }
        closure_helpers.append(helper);
      }

      Vector<GLSLClosureCallbackHelper> callback_helpers;
      for (const GLSLClosureCallback& callback : parse_result.analysis->closure_callbacks)
      {
        const std::string socket_identifier = "closure." + callback.function.name;
        const bNodeSocket* callback_socket = find_node_input_socket_by_identifier(
          node, socket_identifier);
        const bNodeLink* callback_link = callback_socket != nullptr ?
          find_used_direct_link(*callback_socket) :
          nullptr;
        if (callback_link == nullptr)
        {
          continue;
        }

        GLSLClosureCallbackHelper helper;
        if (!build_glsl_closure_callback_helper(
              mat, node, callback, parse_result.source_filename, helper, r_error))
        {
          return false;
        }
        const bool collides_with_user_name =
          std::find(parse_result.analysis->function_names.begin(),
                    parse_result.analysis->function_names.end(),
                    helper.sub_function_name) != parse_result.analysis->function_names.end() ||
          std::find(parse_result.analysis->global_names.begin(),
                    parse_result.analysis->global_names.end(),
                    helper.sub_function_name) != parse_result.analysis->global_names.end() ||
          std::any_of(parse_result.analysis->defines.begin(),
                      parse_result.analysis->defines.end(),
                      [&](const GLSLDefineMeta& define) {
                        return define.name == helper.sub_function_name;
                      });
        if (collides_with_user_name)
        {
          r_error = "Generated GPU function name '" + helper.sub_function_name +
            "' conflicts with GLSL source while compiling closure callback '" +
            callback.function.name + "'";
          return false;
        }
        callback_helpers.append(std::move(helper));
      }

      std::string sampler_rewritten_source;
      GLSLClosureSamplerDowngradeInfo downgrade_info;
      if (!rewrite_glsl_source_for_closure_samplers(
        stripped_source,
        tokens,
        all_functions,
        parse_result.analysis->function,
        source_kinds,
        bindings_by_function,
        closure_helpers,
        sampler_rewritten_source,
        downgrade_info,
        r_error))
      {
        return false;
      }
      log_closure_sampler_downgrades(mat, node, parse_result, downgrade_info);

      std::string callback_rewritten_source;
      if (!rewrite_glsl_source_for_closure_callbacks(sampler_rewritten_source,
                                                     parse_result.analysis->function_names,
                                                     parse_result.analysis->closure_callbacks,
                                                     callback_helpers,
                                                     callback_rewritten_source,
                                                     r_error))
      {
        return false;
      }

      const std::string define_block = build_glsl_define_block(node, parse_result.analysis->defines);
      r_library_source = build_namespaced_glsl_source(
        parse_result.source_prefix,
        parse_result.analysis->function_names,
        parse_result.analysis->global_names,
        parse_result.analysis->defines,
        define_block,
        callback_rewritten_source,
        closure_helpers,
        callback_helpers);
      r_wrapper_source = build_wrapper_glsl_source(node, parse_result, source_kinds);

      return true;
    }

    static bool rewrite_light_parameter_names(std::string &source,
                                               Vector<std::string> &names,
                                               std::string &error)
    {
      /* Splice physical lines before comment handling, as the GLSL preprocessor does. Keep the
       * logical source for later parsing and GPU compilation too, so a continued macro body is
       * not mistaken for top-level code or split by the shader backend's preprocessing. */
      for (size_t i = 0; (i = source.find('\\', i)) != std::string::npos;) {
        if (i + 1 < source.size() && source[i + 1] == '\n') {
          source.erase(i, 2);
        }
        else if (i + 2 < source.size() && source[i + 1] == '\r' && source[i + 2] == '\n') {
          source.erase(i, 3);
        }
        else {
          i++;
        }
      }
      const std::string stripped = strip_glsl_comments(source);
      const Vector<GLSLToken> tokens = tokenize_glsl_source(stripped, true);
      struct Edit { int64_t start, length; std::string text; };
      Vector<Edit> edits;
      for (int i = 0; i + 1 < tokens.size(); i++) {
        const auto &token = tokens[i];
        if (token.kind != GLSLToken::Kind::Identifier ||
            !StringRef(token.text).startswith("glsl_light_parameter_")) {
          continue;
        }
        if (!ELEM(token.text, "glsl_light_parameter_float", "glsl_light_parameter_int",
                   "glsl_light_parameter_bool", "glsl_light_parameter_vec2",
                   "glsl_light_parameter_vec3", "glsl_light_parameter_vec4",
                   "glsl_light_parameter_color")) {
          error = "Unknown light parameter accessor: " + token.text;
          return false;
        }
        if (tokens[i + 1].punctuation != '(') {
          error = "Light parameter accessors must be called directly";
          return false;
        }
        int depth = 1;
        Vector<int> commas;
        for (int j = i + 2; j < tokens.size(); j++) {
          const char punctuation = tokens[j].punctuation;
          if (punctuation == '(') { depth++; }
          else if (punctuation == ')') {
            if (--depth == 0) { break; }
          }
          else if (punctuation == ',' && depth == 1) { commas.append(j); }
        }
        if (depth != 0 || commas.size() != 3) {
          error = token.text + " expects (light, \"parameter name\", fallback, is_valid)";
          return false;
        }
        const int64_t start = tokens[commas[0]].source_end;
        const int64_t end = tokens[commas[1]].source_start;
        const std::string literal = trim_copy(StringRef(stripped).substr(start, end - start));
        if (literal.size() < 3 || literal.front() != '"' || literal.back() != '"') {
          error = "Light parameter names must be non-empty string literals";
          return false;
        }
        std::string name;
        for (int64_t c = 1; c < int64_t(literal.size()) - 1; c++) {
          char ch = literal[c];
          if (ch == '\\') {
            if (++c >= int64_t(literal.size()) - 1) {
              error = "Incomplete escape in light parameter name";
              return false;
            }
            ch = literal[c];
            if (ch == 'n') { ch = '\n'; }
            else if (ch == 'r') { ch = '\r'; }
            else if (ch == 't') { ch = '\t'; }
            else if (ch != '\\' && ch != '"') {
              error = "Unsupported escape in light parameter name";
              return false;
            }
          }
          else if (ch == '"' || ch == '\n' || ch == '\r') {
            error = "Invalid light parameter string literal";
            return false;
          }
          name += ch;
        }
        if (name.empty() || name.size() >= 64 || name.find('\0') != std::string::npos) {
          error = "Light parameter names must contain 1 to 63 UTF-8 bytes";
          return false;
        }
        if (!names.contains(name)) { names.append(name); }
        const uint64_t key = GPU_light_shader_parameter_key(name.c_str());
        const int64_t literal_start = stripped.find('"', start);
        edits.append({literal_start, int64_t(literal.size()),
                      std::to_string(uint32_t(key)) + "u, " +
                      std::to_string(uint32_t(key >> 32)) + "u"});
      }
      std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.start < b.start; });
      for (int i = edits.size() - 1; i >= 0; i--) {
        source.replace(edits[i].start, edits[i].length, edits[i].text);
      }
      return true;
    }

    static bool choose_glsl_entry_function(const Vector<GLSLToken> &tokens,
                                           const Span<std::string> function_names,
                                           const Set<std::string> &functions_with_meta,
                                           const Map<std::string, GLSLRawClosureMeta> &closures,
                                           std::string &r_name,
                                           std::string &r_error)
    {
      Vector<std::string> candidates;
      for (const std::string &name : function_names) {
        if (functions_with_meta.contains(name) && !closures.contains(name)) {
          candidates.append(name);
        }
      }
      if (candidates.is_empty()) {
        /* Inspect calls without parsing helper signatures: helpers may legitimately use
         * arrays, inout, or private structs that are unsupported on the node boundary. */
        Set<std::string> called;
        int brace_depth = 0;
        for (int i = 0; i + 1 < tokens.size(); i++) {
          const GLSLToken &token = tokens[i];
          if (token.kind == GLSLToken::Kind::Punctuation) {
            if (token.punctuation == '{') {
              brace_depth++;
            }
            else if (token.punctuation == '}') {
              brace_depth = std::max(0, brace_depth - 1);
            }
          }
          if (brace_depth > 0 && token.kind == GLSLToken::Kind::Identifier &&
              tokens[i + 1].kind == GLSLToken::Kind::Punctuation &&
              tokens[i + 1].punctuation == '(')
          {
            called.add(token.text);
          }
        }
        for (const std::string &name : function_names) {
          if (!called.contains(name) && !closures.contains(name)) {
            candidates.append(name);
          }
        }
      }
      if (candidates.size() == 1) {
        r_name = candidates.first();
        return true;
      }
      r_error = "Cannot automatically select a GLSL function; enter its name";
      if (!candidates.is_empty()) {
        r_error += " (candidates: ";
        for (const int i : candidates.index_range()) {
          r_error += (i ? ", " : "") + candidates[i];
        }
        r_error += ")";
      }
      return false;
    }

    static std::shared_ptr<const GLSLSourceAnalysis> analyze_glsl_source(const bNode& node,
                                                      const std::string& original_source,
                                                      const StringRef function_name)
    {
      auto analysis = std::make_shared<GLSLSourceAnalysis>();
      GLSLSourceAnalysis &result = *analysis;
      std::string source = original_source;
      if (!rewrite_light_parameter_names(source, result.light_parameter_names, result.error)) {
        return analysis;
      }

      if (trim_copy(source).empty())
      {
        result.error = "The GLSL source is empty";
        return analysis;
      }

      Map<std::string, GLSLRawParamMeta> meta_by_key;
      Map<std::string, Vector<GLSLPanelMeta>> panels_by_function;
      Set<std::string> functions_with_meta;
      Map<std::string, GLSLRawClosureMeta> raw_closures;
      if (!extract_glsl_meta(
              source, meta_by_key, panels_by_function, functions_with_meta, result.error))
      {
        return analysis;
      }
      if (!extract_glsl_closures(source, raw_closures, result.error))
      {
        return analysis;
      }
      if (!extract_glsl_defines(
            source, result.defines, result.defines_panel_default_closed, result.error))
      {
        return analysis;
      }
      result.defines_parsed = true;

      std::string stripped_source = specialize_glsl_static_branches(
          node, strip_glsl_comments(source), result.defines);
      if (!validate_glsl_closure_function_like_macros(
            stripped_source, raw_closures, result.error))
      {
        return analysis;
      }
      result.tokens = tokenize_glsl_source(stripped_source);
      const Vector<GLSLToken> &tokens = result.tokens;
      std::string deprecated_identifier;
      if (glsl_source_uses_deprecated_eevee_light_access(tokens, deprecated_identifier))
      {
        result.error = "Deprecated Eevee light helper '" + deprecated_identifier +
          "' was removed. Use glsl_light_get() to read GLSLLight.diffuse_color, "
          "GLSLLight.specular_color, and GLSLLight.attenuation, then combine them with "
          "glsl_light_shadow() manually.";
        return analysis;
      }
      result.uses_geometry_access = glsl_source_uses_geometry_access(tokens);
      result.uses_lightprobe_access = glsl_source_uses_lightprobe_access(tokens);
      /* Ordinary token discovery excludes #define lines. A parameter accessor may live
       * entirely inside a macro, but still needs the light helpers and pipeline resources. */
      result.uses_eevee_light_access = !result.light_parameter_names.is_empty() ||
                                     glsl_source_uses_eevee_light_access(tokens);
      result.uses_matrix_access = glsl_source_uses_matrix_access(tokens);
      if (!validate_no_top_level_conditional_glsl_code(stripped_source, tokens, result.error))
      {
        return analysis;
      }
      result.function_names = find_top_level_glsl_function_names(tokens);
      if (result.function_names.is_empty())
      {
        result.error = "No top-level GLSL function definition was found";
        return analysis;
      }
      if (!validate_top_level_glsl_declarations(tokens, result.error))
      {
        return analysis;
      }
      result.global_names = find_top_level_glsl_global_names(tokens, result.function_names);
      if (!validate_glsl_define_name_collisions(
        result.defines, result.function_names, result.global_names, result.error))
      {
        return analysis;
      }

      std::string requested_function_name = std::string(function_name);
      if (requested_function_name.empty() && !choose_glsl_entry_function(tokens,
                                                                         result.function_names,
                                                                         functions_with_meta,
                                                                         raw_closures,
                                                                         requested_function_name,
                                                                         result.error))
      {
        return analysis;
      }
      if (!find_glsl_function_definition(tokens, requested_function_name, result.function, result.error))
      {
        return analysis;
      }
      result.function.set_interface(node_storage(node).interface_mode == SHD_GLSL_FUNCTION_INTERFACE_NATIVE);
      result.function.matrix_columns = uses_matrix_columns(node);
      if (!prepare_glsl_entry_interface(result.function, result.error) ||
          !resolve_glsl_bundle_types(tokens, result.function, result.error)) {
        return analysis;
      }
      if (!apply_glsl_meta_to_function(
        meta_by_key, panels_by_function, result.function, result.meta_hash, result.error))
      {
        return analysis;
      }
      if (!build_glsl_closure_callbacks(tokens,
                                        result.function_names,
                                        raw_closures,
                                        result.function,
                                        result.closure_callbacks,
                                        result.error))
      {
        return analysis;
      }
      const std::string define_meta_signature_key = build_glsl_define_meta_signature_key(
        result.defines, result.defines_panel_default_closed);
      if (!define_meta_signature_key.empty())
      {
        const std::string meta_hash_key = std::to_string(result.meta_hash) +
          "\n\x1fglsl_define_meta\x1f" + define_meta_signature_key;
        result.meta_hash = int(BLI_ghashutil_strhash_p(meta_hash_key.c_str()));
      }
      if (!result.closure_callbacks.is_empty())
      {
        const std::string meta_hash_key = std::to_string(result.meta_hash) +
          "\n\x1fglsl_closure_meta\x1f" + source;
        result.meta_hash = int(BLI_ghashutil_strhash_p(meta_hash_key.c_str()));
      }
      if (glsl_function_meta_uses_deprecated_eevee_light_access(result.function, deprecated_identifier))
      {
        result.error = "Deprecated Eevee light helper '" + deprecated_identifier +
          "' was removed. Use glsl_light_get() to read GLSLLight.diffuse_color, "
          "GLSLLight.specular_color, and GLSLLight.attenuation, then combine them with "
          "glsl_light_shadow() manually.";
        return analysis;
      }
      result.uses_geometry_access |= glsl_function_meta_uses_geometry_access(result.function);
      result.uses_lightprobe_access |= glsl_function_meta_uses_lightprobe_access(result.function);
      result.uses_eevee_light_access |= glsl_function_meta_uses_eevee_light_access(result.function);
      result.uses_matrix_access |= glsl_function_meta_uses_matrix_access(result.function);
      if (!validate_generated_glsl_function_identifiers(result.function, result.error))
      {
        return analysis;
      }
      int input_count = result.closure_callbacks.size(), output_count = 0;
      Set<std::string> leaf_identifiers;
      auto count_boundary = [&](GLSLBoundaryType type,
                                const std::shared_ptr<GLSLBundleField> &bundle,
                                StringRef root_identifier) {
        int count = 0;
        if (bundle) {
          foreach_bundle_leaf(*bundle, bundle->name, [&](const GLSLBundleField &, StringRef path) {
            const std::string identifier = shader_glsl_bundle_leaf_identifier(root_identifier,
                                                                              path);
            if (!leaf_identifiers.add(identifier)) {
              result.error = "Generated bundle leaf identifier collision at '" +
                             std::string(path) + "'";
            }
            count++;
          });
          std::function<void(const GLSLBundleField &)> dependencies;
          dependencies = [&](const GLSLBundleField &field) {
            if (field.default_expression) {
              const auto default_tokens = tokenize_glsl_source(*field.default_expression);
              result.uses_geometry_access |= glsl_source_uses_geometry_access(default_tokens);
              result.uses_matrix_access |= glsl_source_uses_matrix_access(default_tokens);
              result.uses_lightprobe_access |= glsl_source_uses_lightprobe_access(default_tokens);
              result.uses_eevee_light_access |= glsl_source_uses_eevee_light_access(
                  default_tokens);
            }
            for (const auto &member : field.members) {
              dependencies(member);
            }
          };
          dependencies(*bundle);
          return count;
        }
        if (type == GLSLBoundaryType::Void) {
          return 0;
        }
        if (!result.function.native_vectors && type == GLSLBoundaryType::Vec4) {
          return 2;
        }
        if (result.function.matrix_columns && glsl_boundary_type_is_matrix(type)) {
          return glsl_matrix_columns(type) * (type == GLSLBoundaryType::Mat4 ? 2 : 1);
        }
        return 1;
      };
      output_count += count_boundary(
          result.function.return_type, result.function.return_bundle, result_socket_identifier);
      for (const GLSLFunctionParam &param : result.function.params) {
        const int count = count_boundary(param.type, param.bundle, param.identifier);
        if (glsl_param_has_input_socket(param)) {
          input_count += count;
        }
        else {
          output_count += count;
        }
      }
      if (!result.error.empty()) {
        return analysis;
      }
      if (input_count > MAX_SOCKET || output_count > MAX_SOCKET) {
        result.error = "Expanded GLSL Function exceeds the " + std::to_string(MAX_SOCKET) +
                       " socket limit (inputs=" + std::to_string(input_count) +
                       ", outputs=" + std::to_string(output_count) + ")";
        return analysis;
      }
      result.ok = true;
      result.source = std::move(stripped_source);

      const std::string signature_key = build_function_signature_key(result.function) +
        build_glsl_closure_signature_key(result.closure_callbacks) +
        (result.function.native_vectors ? "#native" : "") +
        (result.function.matrix_columns ? "#columns" : "");
      const uint signature_hash = BLI_ghashutil_strhash_p(signature_key.c_str());
      result.signature_hash = int(signature_hash);

      const std::string define_signature_key = build_glsl_define_signature_key(node, result.defines);
      const uint define_hash = define_signature_key.empty() ?
        0 :
        BLI_ghashutil_strhash_p(define_signature_key.c_str());
      result.define_hash = int(define_hash);

      std::string source_hash_key = source;
      if (result.function.native_vectors) {
        source_hash_key += "\n#native";
      }
      if (result.function.matrix_columns) {
        source_hash_key += "\n#columns";
      }
      if (!define_signature_key.empty())
      {
        source_hash_key += "\n\x1fglsl_defines\x1f";
        source_hash_key += define_signature_key;
      }
      const uint source_hash = BLI_ghashutil_strhash_p(source_hash_key.c_str());
      char source_hash_hex[16];
      SNPRINTF(source_hash_hex, "%08x", source_hash);
      result.source_hash_hex = source_hash_hex;
      /* Preserve the existing distinction: helper-signature errors are reported by GPU
       * specialization, not while declaring the selected entry function's sockets. */
      result.all_functions_valid = find_all_top_level_glsl_function_definitions(
        tokens, result.function_names, result.all_functions, result.all_functions_error);
      result.shadow_independent = glsl_shadow_independent(result);
      return analysis;
    }

    static size_t glsl_analysis_dynamic_bytes(const std::string &value)
    {
      /* Count capacity, terminator and allocator overhead. Counting small-string storage again
       * is conservative and avoids relying on the standard library's small-string layout. */
      return value.capacity() + 1 + 32;
    }

    static size_t glsl_analysis_dynamic_bytes(const std::optional<std::string> &value)
    {
      return value ? glsl_analysis_dynamic_bytes(*value) : 0;
    }

    template<typename T> static size_t glsl_analysis_dynamic_bytes(const Vector<T> &values)
    {
      size_t bytes = sizeof(T) * values.capacity() + 32;
      for (const T &value : values) {
        bytes += glsl_analysis_dynamic_bytes(value);
      }
      return bytes;
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLToken &value)
    {
      return glsl_analysis_dynamic_bytes(value.text);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLFunctionParam::IntChoiceItem &value)
    {
      return glsl_analysis_dynamic_bytes(value.label);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLFunctionParam::Meta &value)
    {
      return glsl_analysis_dynamic_bytes(value.default_expression) +
             glsl_analysis_dynamic_bytes(value.panel_name) +
             glsl_analysis_dynamic_bytes(value.description) +
             glsl_analysis_dynamic_bytes(value.label) +
             glsl_analysis_dynamic_bytes(value.int_choices);
    }

    static size_t glsl_bundle_dynamic_bytes(const GLSLBundleField &field)
    {
      size_t bytes = field.name.capacity() + field.type_name.capacity() + field.label.capacity() +
                     field.description.capacity() +
                     field.members.capacity() * sizeof(GLSLBundleField);
      if (field.default_expression) {
        bytes += field.default_expression->capacity();
      }
      for (const auto &member : field.members) {
        bytes += glsl_bundle_dynamic_bytes(member);
      }
      return bytes;
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLFunctionParam &value)
    {
      return glsl_analysis_dynamic_bytes(value.type_name) +
             glsl_analysis_dynamic_bytes(value.name) +
             glsl_analysis_dynamic_bytes(value.identifier) +
             glsl_analysis_dynamic_bytes(value.meta) +
             (value.bundle ? sizeof(GLSLBundleField) + glsl_bundle_dynamic_bytes(*value.bundle) :
                             0);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLPanelMeta &value)
    {
      return glsl_analysis_dynamic_bytes(value.name);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLDefineMeta &value)
    {
      return glsl_analysis_dynamic_bytes(value.name) +
             glsl_analysis_dynamic_bytes(value.label) +
             glsl_analysis_dynamic_bytes(value.description) +
             glsl_analysis_dynamic_bytes(value.int_choices);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLFunctionDefinition &value)
    {
      return glsl_analysis_dynamic_bytes(value.name) +
             glsl_analysis_dynamic_bytes(value.return_type_name) +
             glsl_analysis_dynamic_bytes(value.return_meta) +
             glsl_analysis_dynamic_bytes(value.params) +
             glsl_analysis_dynamic_bytes(value.panels) +
             (value.return_bundle ?
                  sizeof(GLSLBundleField) + glsl_bundle_dynamic_bytes(*value.return_bundle) :
                  0);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLClosureCallback &value)
    {
      return glsl_analysis_dynamic_bytes(value.function) +
             glsl_analysis_dynamic_bytes(value.label) +
             glsl_analysis_dynamic_bytes(value.description);
    }

    static size_t glsl_analysis_dynamic_bytes(const GLSLSourceAnalysis &value)
    {
      return glsl_analysis_dynamic_bytes(value.error) +
             glsl_analysis_dynamic_bytes(value.source) +
             glsl_analysis_dynamic_bytes(value.source_hash_hex) +
             glsl_analysis_dynamic_bytes(value.all_functions_error) +
             glsl_analysis_dynamic_bytes(value.tokens) +
             glsl_analysis_dynamic_bytes(value.all_functions) +
             glsl_analysis_dynamic_bytes(value.function_names) +
             glsl_analysis_dynamic_bytes(value.global_names) +
             glsl_analysis_dynamic_bytes(value.light_parameter_names) +
             glsl_analysis_dynamic_bytes(value.defines) +
             glsl_analysis_dynamic_bytes(value.closure_callbacks) +
             glsl_analysis_dynamic_bytes(value.function);
    }

    class GLSLSourceAnalysisCache {
      static constexpr size_t capacity_bytes = 64 * 1024 * 1024;

      struct Entry {
        size_t hash;
        std::string source;
        std::string function;
        std::string defines;
        std::shared_ptr<const GLSLSourceAnalysis> analysis;
        size_t bytes;
      };
      using Entries = std::list<Entry>;
      Entries entries_;
      /* A tree index has no retained hash-bucket allocation after eviction. Hash collisions
       * are resolved by comparing every byte of the three key components. */
      std::multimap<size_t, Entries::iterator> index_;
      std::mutex mutex_;
      size_t resident_bytes_ = 0;

      Entries::iterator find_locked(const size_t hash,
                                    const std::string &source,
                                    const StringRef function,
                                    const std::string &defines)
      {
        const auto [first, last] = index_.equal_range(hash);
        for (auto item = first; item != last; ++item) {
          Entry &entry = *item->second;
          if (entry.source == source && StringRef(entry.function) == function &&
              entry.defines == defines)
          {
            entries_.splice(entries_.begin(), entries_, item->second);
            return item->second;
          }
        }
        return entries_.end();
      }

      void erase_locked(Entries::iterator entry)
      {
        const auto [first, last] = index_.equal_range(entry->hash);
        for (auto item = first; item != last; ++item) {
          if (item->second == entry) {
            index_.erase(item);
            break;
          }
        }
        resident_bytes_ -= entry->bytes;
        entries_.erase(entry);
      }

     public:
      std::shared_ptr<const GLSLSourceAnalysis> get(const bNode &node,
                                                   const std::string &source,
                                                   const StringRef function)
      {
        /* The source includes defaults for defines not yet materialized in node storage.
         * Preserve the exact stored name/type/value sequence as well: including obsolete or
         * unclamped entries can only cause a conservative miss, never alias distinct inputs. */
        const NodeShaderGLSLFunction &storage = node_storage(node);
        std::string defines = std::to_string(storage.interface_mode) + ";";
        if (uses_matrix_columns(node)) {
          defines += "columns;";
        }
        if (storage.define_values != nullptr) {
          for (const int i : IndexRange(storage.define_values_num)) {
            const NodeShaderGLSLDefineValue &value = storage.define_values[i];
            defines += std::to_string(strlen(value.name));
            defines += ':';
            defines += value.name;
            defines += ':';
            defines += std::to_string(value.type);
            defines += '=';
            defines += std::to_string(value.value);
            defines += ';';
          }
        }
        const std::hash<std::string_view> string_hash;
        const size_t hash = get_default_hash(
            uint64_t(string_hash(source)),
            uint64_t(string_hash(std::string_view(function.data(), function.size()))),
            uint64_t(string_hash(defines)));
        GPU_material_profile_count(GPUMaterialProfileCounter::GLSLSourceBytes, source.size());
        {
          std::lock_guard lock(mutex_);
          const auto found = find_locked(hash, source, function, defines);
          if (found != entries_.end()) {
            GPU_material_profile_count(GPUMaterialProfileCounter::GLSLCacheHits);
            GPU_material_profile_max(GPUMaterialProfileCounter::GLSLCacheBytes, resident_bytes_);
            return found->analysis;
          }
        }
        GPU_material_profile_count(GPUMaterialProfileCounter::GLSLCacheMisses);
        std::shared_ptr<const GLSLSourceAnalysis> analysis;
        {
          GPUMaterialProfileTimer timer(GPUMaterialProfileStage::GLSLParse);
          analysis = analyze_glsl_source(node, source, function);
        }
        GPU_material_profile_count(GPUMaterialProfileCounter::GLSLTokens, analysis->tokens.size());

        /* Charge actual container capacities and conservative list/map/control-block overhead.
         * The per-call result of an oversized source remains usable but is never retained. */
        const size_t analysis_bytes = sizeof(GLSLSourceAnalysis) +
                                      glsl_analysis_dynamic_bytes(*analysis);
        if (analysis_bytes + source.size() + function.size() + defines.size() > capacity_bytes) {
          std::lock_guard lock(mutex_);
          GPU_material_profile_max(GPUMaterialProfileCounter::GLSLCacheBytes, resident_bytes_);
          return analysis;
        }
        Entry candidate{hash, source, std::string(function), std::move(defines), analysis, 0};
        candidate.bytes = sizeof(Entry) + analysis_bytes + 256 +
                          glsl_analysis_dynamic_bytes(candidate.source) +
                          glsl_analysis_dynamic_bytes(candidate.function) +
                          glsl_analysis_dynamic_bytes(candidate.defines);
        std::lock_guard lock(mutex_);
        /* Another thread may have completed the same analysis while this one parsed. */
        const auto found = find_locked(hash, source, function, candidate.defines);
        if (found != entries_.end()) {
          GPU_material_profile_max(GPUMaterialProfileCounter::GLSLCacheBytes, resident_bytes_);
          return found->analysis;
        }
        if (candidate.bytes <= capacity_bytes) {
          auto eviction = entries_.end();
          while (resident_bytes_ + candidate.bytes > capacity_bytes && eviction != entries_.begin()) {
            --eviction;
            if (eviction->analysis.use_count() != 1) {
              /* Keep in-use entries charged to the budget until their callers release them.
               * Eviction must not hide still-live allocations from the resident byte count. */
              continue;
            }
            const auto next = std::next(eviction);
            erase_locked(eviction);
            eviction = next;
          }
          if (resident_bytes_ + candidate.bytes <= capacity_bytes) {
            resident_bytes_ += candidate.bytes;
            entries_.push_front(std::move(candidate));
            index_.emplace(hash, entries_.begin());
          }
        }
        GPU_material_profile_max(GPUMaterialProfileCounter::GLSLCacheBytes, resident_bytes_);
        return analysis;
      }
    };

    static std::shared_ptr<const GLSLSourceAnalysis> glsl_source_analysis_cached(
        const bNode &node, const std::string &source, const StringRef function)
    {
      static GLSLSourceAnalysisCache cache;
      return cache.get(node, source, function);
    }

    static GLSLParseResult parse_glsl_source_for_node(const bNode &node,
                                                      const std::string &original_source,
                                                      const StringRef function_name)
    {
      GLSLParseResult result;
      result.keep_existing_sockets = true;
      result.analysis = glsl_source_analysis_cached(node, original_source, function_name);
      result.error = result.analysis->error;
      if (!result.analysis->ok ||
          !validate_sampler_inputs(node, result.analysis->tokens, result.analysis->function, result.error))
      {
        return result;
      }
      result.ok = true;
      char signature_hash_hex[16];
      char define_hash_hex[16];
      SNPRINTF(signature_hash_hex, "%08x", uint(result.analysis->signature_hash));
      SNPRINTF(define_hash_hex, "%08x", uint(result.analysis->define_hash));
      const std::string node_id_suffix = std::to_string(node.identifier);
      result.source_prefix = "glsl_src_" + result.analysis->source_hash_hex + "_" + node_id_suffix + "_";
      result.source_filename =
        "glsl_function_source_" + result.analysis->source_hash_hex + "_" + node_id_suffix + ".glsl";
      result.wrapper_name = "glsl_fn_" + std::to_string(node.identifier) + "_" + signature_hash_hex;
      if (!result.analysis->defines.is_empty())
      {
        result.wrapper_name += "_";
        result.wrapper_name += define_hash_hex;
      }
      result.wrapper_filename = result.wrapper_name + ".glsl";
      return result;
    }

    static GLSLParseResult parse_glsl_for_node(const bNode& node)
    {
      GLSLParseResult result;
      result.keep_existing_sockets = true;

      std::string source;
      if (!load_glsl_source(node, source, result.error))
      {
        return result;
      }
      return parse_glsl_source_for_node(node, source, node_storage(node).function_name);
    }

    static bool validate_glsl_candidate_with_gpu(const bNode& node,
                                                 const GLSLParseResult& parse_result,
                                                 std::string& r_error)
    {
      if (GPU_context_active_get() == nullptr)
      {
        /* Background automation has no running GPU material to preserve. The structural parser
         * validation above still prevents invalid function signatures and metadata from applying. */
        r_error.clear();
        return true;
      }

      static constexpr char validation_preamble[] = R"GLSL(
#define GLSL_LIGHT_TYPE_INVALID 0
#define GLSL_LIGHT_TYPE_SUN 1
#define GLSL_LIGHT_TYPE_POINT 2
#define GLSL_LIGHT_TYPE_SPOT 3
#define GLSL_LIGHT_TYPE_AREA_RECT 4
#define GLSL_LIGHT_TYPE_AREA_ELLIPSE 5

struct GLSLLight {
  bool valid;
  uint index;
  uint shader_parameter_uid;
  int type;
  int lightgroup_id;
  vec3 vector;
  vec3 position;
  vec3 direction;
  float distance;
  vec3 diffuse_color;
  vec3 specular_color;
  float attenuation;
  float influence_radius;
};

GLSLLight glsl_light_default()
{
  GLSLLight light;
  light.valid = false;
  light.index = 0u;
  light.shader_parameter_uid = 0u;
  light.type = GLSL_LIGHT_TYPE_INVALID;
  light.lightgroup_id = 0;
  light.vector = vec3(0.0, 0.0, 1.0);
  light.position = vec3(0.0);
  light.direction = vec3(0.0);
  light.distance = 0.0;
  light.diffuse_color = vec3(0.0);
  light.specular_color = vec3(0.0);
  light.attenuation = 0.0;
  light.influence_radius = 0.0;
  return light;
}

int glsl_light_count() { return 0; }
GLSLLight glsl_light_get(int light_ordinal) { return glsl_light_default(); }
float glsl_light_parameter_float(GLSLLight l, uint lo, uint hi, float fallback, out bool valid)
{ valid = false; return fallback; }
int glsl_light_parameter_int(GLSLLight l, uint lo, uint hi, int fallback, out bool valid)
{ valid = false; return fallback; }
bool glsl_light_parameter_bool(GLSLLight l, uint lo, uint hi, bool fallback, out bool valid)
{ valid = false; return fallback; }
vec2 glsl_light_parameter_vec2(GLSLLight l, uint lo, uint hi, vec2 fallback, out bool valid)
{ valid = false; return fallback; }
vec3 glsl_light_parameter_vec3(GLSLLight l, uint lo, uint hi, vec3 fallback, out bool valid)
{ valid = false; return fallback; }
vec4 glsl_light_parameter_vec4(GLSLLight l, uint lo, uint hi, vec4 fallback, out bool valid)
{ valid = false; return fallback; }
vec4 glsl_light_parameter_color(GLSLLight l, uint lo, uint hi, vec4 fallback, out bool valid)
{ valid = false; return fallback; }
float glsl_light_shadow(int light_ordinal, vec3 shading_normal) { return 0.0; }
vec3 glsl_position() { return vec3(0.0); }
vec3 glsl_normal() { return vec3(0.0); }
vec3 glsl_true_normal() { return vec3(0.0); }
vec3 glsl_incoming() { return vec3(0.0); }
vec3 glsl_ambient_lighting() { return vec3(0.0); }
)GLSL";

      gpu::shader::ShaderCreateInfo create_info("pyGPU_Shader");
      create_info.fragment_out(0, gpu::shader::Type::float4_t, "frag_out");
      create_info.vertex_source_generated = "void main() { gl_Position = vec4(0.0); }";
      create_info.fragment_source_generated = validation_preamble;
      /* Only standalone validation needs the unspecialized source. Material compilation
       * generates its own source with the actual sampler and closure bindings. */
      const std::string define_block = build_glsl_define_block(node, parse_result.analysis->defines);
      create_info.fragment_source_generated += build_namespaced_glsl_source(
        parse_result.source_prefix,
        parse_result.analysis->function_names,
        parse_result.analysis->global_names,
        parse_result.analysis->defines,
        define_block,
        parse_result.analysis->source,
        Span<GLSLClosureSampleHelper>(),
        Span<GLSLClosureCallbackHelper>());
      create_info.fragment_source_generated += build_wrapper_glsl_source(
        node, parse_result, Map<std::string, GLSLSamplerSourceKind>());
      create_info.fragment_source_generated += "\nvoid main() { frag_out = vec4(0.0); }\n";

      gpu::Shader* shader = GPU_shader_create_from_info_python(
        reinterpret_cast<GPUShaderCreateInfo*>(&create_info));
      if (shader == nullptr)
      {
        r_error = "The GPU shader compiler rejected the current GLSL source";
        return false;
      }
      GPU_shader_free(shader);
      r_error.clear();
      return true;
    }

    static void cache_parse_status(bNode& node, const GLSLParseResult& parse_result)
    {
      NodeShaderGLSLFunction& storage = node_storage(node);
      if (parse_result.ok)
      {
        storage.parse_status = SHD_GLSL_FUNCTION_PARSE_READY;
        storage.signature_hash = parse_result.analysis->signature_hash;
      }
      else if (parse_result.error.empty())
      {
        storage.parse_status = SHD_GLSL_FUNCTION_PARSE_DIRTY;
        storage.signature_hash = 0;
      }
      else
      {
        storage.parse_status = SHD_GLSL_FUNCTION_PARSE_ERROR;
        storage.signature_hash = 0;
      }
    }

    static std::string glsl_socket_display_name(const GLSLFunctionParam& param)
    {
      return param.meta.label.value_or(param.name);
    }

    static void register_glsl_param_int_choices(
      bNodeSocket& socket,
      const Span<GLSLFunctionParam::IntChoiceItem> choices);

    static std::shared_ptr<const BundleSignature> bundle_signature(const GLSLBundleField &field,
                                                                   bool output)
    {
      auto signature = std::make_shared<BundleSignature>();
      signature->strict = true;
      for (const GLSLBundleField &member : field.members) {
        BundleSignature::Item item;
        item.key = member.name;
        item.type = bke::node_socket_type_find_static(member.socket_type);
        item.dimensions = member.dimensions;
        item.optional = !output && member.is_optional();
        item.default_is_expression = !output && member.default_expression &&
                                     !member.literal_default;
        if (!member.label.empty()) {
          item.ui.label = member.label;
        }
        if (!member.description.empty()) {
          item.ui.description = member.description;
        }
        item.ui.subtype = member.subtype;
        if (member.int_min_value) {
          item.ui.min_value = *member.int_min_value;
        }
        else if (member.min_value) {
          item.ui.min_value = *member.min_value;
        }
        if (member.int_max_value) {
          item.ui.max_value = *member.int_max_value;
        }
        else if (member.max_value) {
          item.ui.max_value = *member.max_value;
        }
        if (!output && member.literal_default && member.members.is_empty()) {
          switch (member.socket_type) {
            case SOCK_FLOAT:
              item.ui.default_value = member.default_value.x;
              break;
            case SOCK_INT:
              item.ui.default_value = member.int_default;
              break;
            case SOCK_BOOLEAN:
              item.ui.default_value = member.default_value.x != 0.0f;
              break;
            case SOCK_VECTOR:
            case SOCK_RGBA: {
              float4 value = member.default_value;
              if (member.socket_type == SOCK_RGBA && member.dimensions == 3) {
                value.w = 1.0f;
              }
              item.ui.default_value = value;
              break;
            }
            default:
              break;
          }
        }
        if (!member.members.is_empty()) {
          item.nested = bundle_signature(member, output);
        }
        signature->items.add(std::move(item));
      }
      return signature;
    }

    static void add_bundle_leaf_declaration(DeclarationListBuilder &b,
                                            const GLSLBundleField &field,
                                            const bool output,
                                            const UString identifier,
                                            const UString name)
    {
      if (field.socket_type == SOCK_VECTOR) {
        auto &decl = output ? b.add_output<decl::Vector>(name, identifier) :
                              b.add_input<decl::Vector>(name, identifier);
        decl.dimensions(field.dimensions);
      }
      else if (field.socket_type == SOCK_INT_VECTOR) {
        auto &decl = output ? b.add_output<decl::IntVector>(name, identifier) :
                              b.add_input<decl::IntVector>(name, identifier);
        decl.dimensions(field.dimensions).subtype(field.subtype);
      }
      else if (field.socket_type == SOCK_INT) {
        auto &decl = output ? b.add_output<decl::Int>(name, identifier) :
                              b.add_input<decl::Int>(name, identifier);
        decl.subtype(field.subtype);
      }
      else {
        if (output) {
          b.add_output(field.socket_type, name, identifier);
        }
        else {
          b.add_input(field.socket_type, name, identifier);
        }
      }
    }

    static void add_bundle_declaration(DeclarationListBuilder &b,
                                       const bNode &node,
                                       const GLSLBundleField &field,
                                       const bool output,
                                       const UString name,
                                       const UString identifier)
    {
      if (node.runtime->glsl_bundle_lowering) {
        foreach_bundle_leaf(field, field.name, [&](const GLSLBundleField &member, StringRef path) {
          add_bundle_leaf_declaration(
              b,
              member,
              output,
              UString(shader_glsl_bundle_leaf_identifier(identifier.ref(), path)),
              UString(path));
        });
        return;
      }
      auto &decl = output ? b.add_output<decl::Bundle>(name, identifier) :
                            b.add_input<decl::Bundle>(name, identifier);
      decl.structure_type(StructureType::Single);
      decl.signature(bundle_signature(field, output));
      if (!field.description.empty()) {
        decl.description(field.description);
      }
    }

    static void add_glsl_socket_declaration(DeclarationListBuilder &b,
                                            const GLSLFunctionParam &param,
                                            const bool is_output,
                                            const UString socket_name,
                                            const UString socket_identifier,
                                            const bNode *node = nullptr)
    {
      if (param.bundle && node) {
        add_bundle_declaration(b, *node, *param.bundle, is_output, socket_name, socket_identifier);
        return;
      }
      auto apply_input_description = [&](auto& decl) {
        if (!is_output && param.meta.description.has_value())
        {
          decl.description(*param.meta.description);
        }
      };
      auto configure_float_input_decl = [&](auto& decl, const float default_value)
        {
          decl.min(param.meta.has_min ? param.meta.min_value : -10000.0f)
            .max(param.meta.has_max ? param.meta.max_value : 10000.0f);
          if (param.meta.has_default_value)
          {
            decl.default_value(default_value);
          }
          if (param.meta.hide_value)
          {
            decl.hide_value();
          }
          apply_input_description(decl);
        };
      auto configure_vector_decl = [&](auto& decl, const int dimensions, const float4 default_value)
        {
          decl.dimensions(dimensions)
            .min(param.meta.has_min ? param.meta.min_value : -10000.0f)
            .max(param.meta.has_max ? param.meta.max_value : 10000.0f);
          if (param.meta.has_default_value)
          {
            switch (dimensions)
            {
            case 2:
              decl.default_value(float2(default_value.x, default_value.y));
              break;
            case 3:
              decl.default_value(float3(default_value.x, default_value.y, default_value.z));
              break;
            case 4:
              decl.default_value(default_value);
              break;
            default:
              break;
            }
          }
          if (param.meta.subtype.has_value())
          {
            decl.subtype(*param.meta.subtype);
          }
          if (param.meta.hide_value)
          {
            decl.hide_value();
          }
          apply_input_description(decl);
        };
      auto add_split_vec4_declarations =
        [&](const UString name, const UString identifier, const float4 default_value)
        {
          if (is_output)
          {
            auto& vector_decl = b.add_output<decl::Vector>(name, identifier);
            vector_decl.dimensions(3);
            b.add_output<decl::Float>(UString(make_split_vec4_w_socket_name(name.c_str())),
                                      UString(make_split_vec4_w_socket_identifier(
                                        identifier.c_str())));
            return;
          }

          auto& vector_decl = b.add_input<decl::Vector>(name, identifier);
          configure_vector_decl(vector_decl, 3, default_value);
          auto& w_decl = b.add_input<decl::Float>(
            UString(make_split_vec4_w_socket_name(name.c_str())),
            UString(make_split_vec4_w_socket_identifier(identifier.c_str())));
          configure_float_input_decl(w_decl, default_value.w);
        };
      if (glsl_boundary_type_is_sampler(param.type))
      {
        BLI_assert(!is_output);
        auto& decl = b.add_input<decl::Closure>(socket_name, socket_identifier);
        apply_input_description(decl);
        return;
      }

      if (param.type == GLSLBoundaryType::Float)
      {
        if (is_output)
        {
          b.add_output<decl::Float>(socket_name, socket_identifier);
        }
        else
        {
          auto& decl = b.add_input<decl::Float>(socket_name, socket_identifier)
            .min(param.meta.has_min ? param.meta.min_value : -10000.0f)
            .max(param.meta.has_max ? param.meta.max_value : 10000.0f);
          if (param.meta.has_default_value)
          {
            decl.default_value(param.meta.default_value.x);
          }
          if (param.meta.hide_value)
          {
            decl.hide_value();
          }
          if (param.meta.subtype.has_value())
          {
            decl.subtype(*param.meta.subtype);
          }
          apply_input_description(decl);
        }
        return;
      }

      if (param.type == GLSLBoundaryType::Int)
      {
        if (is_output)
        {
          b.add_output<decl::Int>(socket_name, socket_identifier);
        }
        else
        {
          BLI_assert(!param.meta.has_default_value || param.meta.int_default_value.has_value());
          BLI_assert(!param.meta.has_min || param.meta.int_min_value.has_value());
          BLI_assert(!param.meta.has_max || param.meta.int_max_value.has_value());
          auto& decl = b.add_input<decl::Int>(socket_name, socket_identifier)
            .min(param.meta.has_min ? param.meta.int_min_value.value_or(-10000) : -10000)
            .max(param.meta.has_max ? param.meta.int_max_value.value_or(10000) : 10000);
          if (param.meta.has_default_value)
          {
            decl.default_value(param.meta.int_default_value.value_or(0));
          }
          if (param.meta.hide_value)
          {
            decl.hide_value();
          }
          if (!param.meta.int_choices.is_empty())
          {
            Vector<GLSLFunctionParam::IntChoiceItem> choices = param.meta.int_choices;
            const bool show_label = param.meta.int_choices_show_label;
            decl.custom_draw([choices, show_label](CustomSocketDrawParams& params) {
              if (params.socket.is_logically_linked() || (params.socket.flag & SOCK_HIDE_VALUE))
              {
                params.draw_standard(params.layout);
                return;
              }
              register_glsl_param_int_choices(params.socket, choices);
              params.layout.prop(&params.socket_ptr,
                                 "glsl_int_choice_value",
                                 UI_ITEM_NONE,
                                 show_label ? params.label : "",
                                 ICON_NONE);
            });
          }
          apply_input_description(decl);
        }
        return;
      }

      if (param.type == GLSLBoundaryType::UInt)
      {
        if (is_output)
        {
          b.add_output<decl::Int>(socket_name, socket_identifier).subtype(PROP_UNSIGNED);
        }
        else
        {
          auto &decl = b.add_input<decl::Int>(socket_name, socket_identifier)
                           .subtype(PROP_UNSIGNED)
                           .min(param.meta.has_min ? param.meta.int_min_value.value_or(0) : 0)
                           .max(param.meta.has_max ? param.meta.int_max_value.value_or(INT_MAX) : INT_MAX);
          if (param.meta.has_default_value)
          {
            decl.default_value(param.meta.int_default_value.value_or(0));
          }
          if (param.meta.hide_value)
          {
            decl.hide_value();
          }
          apply_input_description(decl);
        }
        return;
      }

      if (param.type == GLSLBoundaryType::Bool)
      {
        if (is_output)
        {
          b.add_output<decl::Bool>(socket_name, socket_identifier);
        }
        else
        {
          auto& decl = b.add_input<decl::Bool>(socket_name, socket_identifier);
          if (param.meta.has_default_value)
          {
            decl.default_value(param.meta.default_value.x != 0.0f);
          }
          if (param.meta.hide_value)
          {
            decl.hide_value();
          }
          apply_input_description(decl);
        }
        return;
      }

      if (param.split_vec4)
      {
        add_split_vec4_declarations(socket_name, socket_identifier, param.meta.default_value);
        return;
      }

      if (glsl_boundary_type_is_integer_vector(param.type))
      {
        const PropertySubType subtype = glsl_boundary_type_is_unsigned_integer_vector(param.type) ?
                                            PROP_UNSIGNED :
                                        glsl_boundary_type_is_boolean_vector(param.type) ?
                                            PROP_BOOL_VECTOR :
                                            PROP_NONE;
        if (is_output)
        {
          auto &decl = b.add_output<decl::IntVector>(socket_name, socket_identifier);
          decl.dimensions(param.dimensions).subtype(subtype);
        }
        else
        {
          auto &decl = b.add_input<decl::IntVector>(socket_name, socket_identifier);
          decl.dimensions(param.dimensions).subtype(subtype);
          if (subtype != PROP_NONE) {
            decl.min(0);
          }
          if (subtype == PROP_BOOL_VECTOR) {
            decl.max(1);
          }
          if (param.meta.has_default_value) {
            decl.default_value(param.meta.int_vector_default);
          }
          if (param.meta.hide_value) {
            decl.hide_value();
          }
          apply_input_description(decl);
        }
        return;
      }

      if (glsl_boundary_type_is_matrix(param.type))
      {
        if (node && uses_matrix_columns(*node)) {
          const int dimensions = glsl_matrix_columns(param.type);
          for (const int column : IndexRange(dimensions)) {
            const UString name(std::string(socket_name.c_str()) + " C" + std::to_string(column + 1));
            const UString identifier(matrix_column_identifier(socket_identifier.c_str(), column));
            if (dimensions == 4) {
              add_split_vec4_declarations(name, identifier, float4(0.0f));
            }
            else if (is_output) {
              b.add_output<decl::Vector>(name, identifier).dimensions(dimensions);
            }
            else {
              auto &decl = b.add_input<decl::Vector>(name, identifier);
              configure_vector_decl(decl, dimensions, float4(0.0f));
            }
          }
          return;
        }
        if (is_output)
        {
          b.add_output<decl::Matrix>(socket_name, socket_identifier);
        }
        else
        {
          b.add_input<decl::Matrix>(socket_name, socket_identifier);
        }
        return;
      }

      const bool use_color_socket = glsl_param_uses_color_socket(param) &&
                                    (!is_output || param.type == GLSLBoundaryType::Vec4);
      if (use_color_socket)
      {
        if (is_output) {
          b.add_output<decl::Color>(socket_name, socket_identifier);
          return;
        }
        auto& decl = b.add_input<decl::Color>(socket_name, socket_identifier);
        if (param.meta.has_default_value)
        {
          decl.default_value(ColorGeometry4f(param.meta.default_value.x,
            param.meta.default_value.y,
            param.meta.default_value.z,
            param.dimensions == 4 ? param.meta.default_value.w : 1.0f));
        }
        if (param.meta.hide_value)
        {
          decl.hide_value();
        }
        apply_input_description(decl);
        return;
      }

      if (is_output)
      {
        auto& decl = b.add_output<decl::Vector>(socket_name, socket_identifier);
        configure_vector_decl(decl, param.dimensions, param.meta.default_value);
      }
      else
      {
        auto& decl = b.add_input<decl::Vector>(socket_name, socket_identifier);
        configure_vector_decl(decl, param.dimensions, param.meta.default_value);
      }
    }

    static ClosureSignature::ItemUIData glsl_closure_item_ui_data(
      const GLSLFunctionParam& param,
      const bool w_component)
    {
      ClosureSignature::ItemUIData ui;
      if (param.meta.label.has_value())
      {
        ui.label = w_component ? make_split_vec4_w_socket_name(*param.meta.label) :
                               *param.meta.label;
      }
      ui.description = param.meta.description;
      if (!w_component)
      {
        ui.subtype = param.meta.subtype;
      }
      if (param.type == GLSLBoundaryType::UInt || glsl_boundary_type_is_unsigned_integer_vector(param.type)) {
        ui.subtype = PROP_UNSIGNED;
        if (param.type == GLSLBoundaryType::UInt) {
          ui.min_value = 0;
        }
      }
      else if (glsl_boundary_type_is_boolean_vector(param.type)) {
        ui.subtype = PROP_BOOL_VECTOR;
      }
      return ui;
    }

    static void add_glsl_closure_signature_item(ClosureSignature& signature,
      const GLSLFunctionParam& param,
      const StringRef key,
      const bool is_output,
      const bool w_component = false)
    {
      eNodeSocketDatatype socket_type = SOCK_FLOAT;
      int dimensions = 0;
      if (!w_component) {
        if (ELEM(param.type, GLSLBoundaryType::Int, GLSLBoundaryType::UInt)) {
          socket_type = SOCK_INT;
        }
        else if (param.type == GLSLBoundaryType::Bool) {
          socket_type = SOCK_BOOLEAN;
        }
        else if (glsl_boundary_type_is_matrix(param.type)) {
          socket_type = SOCK_MATRIX;
        }
        else if (glsl_param_uses_color_socket(param)) {
          socket_type = SOCK_RGBA;
        }
        else if (param.dimensions) {
          socket_type = glsl_boundary_type_is_integer_vector(param.type) ? SOCK_INT_VECTOR : SOCK_VECTOR;
          dimensions = param.split_vec4 ? 3 : param.dimensions;
        }
      }

      ClosureSignature::Item item;
      item.key = key;
      item.type = bke::node_socket_type_find_static(socket_type);
      item.structure_type = NodeSocketInterfaceStructureType::Single;
      item.dimensions = dimensions;
      item.ui = glsl_closure_item_ui_data(param, w_component);
      if (is_output)
      {
        signature.outputs.add(std::move(item));
      }
      else
      {
        signature.inputs.add(std::move(item));
      }
    }

    static ClosureSignature build_glsl_closure_signature(const GLSLClosureCallback& callback)
    {
      ClosureSignature signature;
      auto add_param = [&](const GLSLFunctionParam& param,
                           const StringRef key,
                           const bool is_output) {
        add_glsl_closure_signature_item(signature, param, key, is_output);
        if (param.split_vec4)
        {
          add_glsl_closure_signature_item(
            signature, param, std::string(key) + ".__w", is_output, true);
        }
      };

      if (callback.function.return_type != GLSLBoundaryType::Void)
      {
        GLSLFunctionParam result;
        result.name = "Result";
        result.type = callback.function.return_type;
        result.split_vec4 = callback.function.split_return();
        result.type_name = callback.function.return_type_name;
        result.dimensions = glsl_boundary_dimensions(result.type);
        result.qualifier = GLSLFunctionParam::Qualifier::Out;
        result.meta = callback.function.return_meta;
        add_param(result, "Result", true);
      }
      for (const GLSLFunctionParam& param : callback.function.params)
      {
        add_param(param, param.name, param.qualifier == GLSLFunctionParam::Qualifier::Out);
      }
      return signature;
    }

    static void add_glsl_closure_declarations(DeclarationListBuilder& builder,
      const GLSLParseResult& parse_result)
    {
      for (const GLSLClosureCallback& callback : parse_result.analysis->closure_callbacks)
      {
        const ClosureSignature signature = build_glsl_closure_signature(callback);
        auto& decl = builder.add_input<decl::Closure>(
          UString(callback.label.value_or(callback.function.name)),
          UString("closure." + callback.function.name));
        if (callback.description.has_value())
        {
          decl.description(*callback.description);
        }
        decl.create_signature([signature](const bNode& /*node*/) { return signature; });
      }
    }

    static void unregister_glsl_param_int_choices(bNode& node)
    {
      for (bNodeSocket* socket : node.input_sockets())
      {
        if (socket->type != SOCK_INT)
        {
          continue;
        }
        RNA_node_socket_glsl_int_choices_unregister(socket);
      }
    }

    static void register_glsl_param_int_choices(
      bNodeSocket& socket,
      const Span<GLSLFunctionParam::IntChoiceItem> choices)
    {
      if (choices.is_empty())
      {
        RNA_node_socket_glsl_int_choices_unregister(&socket);
        return;
      }

      Vector<int> values;
      Vector<const char*> labels;
      values.reserve(choices.size());
      labels.reserve(choices.size());
      for (const GLSLFunctionParam::IntChoiceItem& choice : choices)
      {
        values.append(choice.value);
        labels.append(choice.label.c_str());
      }
      RNA_node_socket_glsl_int_choices_register(
        &socket, values.data(), labels.data(), int(choices.size()));
    }

    static void sync_glsl_param_int_choices(bNode& node, const GLSLParseResult& parse_result)
    {
      unregister_glsl_param_int_choices(node);
      if (!parse_result.ok)
      {
        return;
      }

      for (const GLSLFunctionParam& param : parse_result.analysis->function.params)
      {
        if (param.type != GLSLBoundaryType::Int || param.meta.int_choices.is_empty())
        {
          continue;
        }
        bNodeSocket* socket = find_node_input_socket_by_identifier(node, param.identifier);
        if (socket == nullptr || socket->type != SOCK_INT)
        {
          continue;
        }
        register_glsl_param_int_choices(*socket, param.meta.int_choices);
      }
    }

    static void sync_glsl_meta_defaults(bNode& node, const GLSLParseResult& parse_result)
    {
      NodeShaderGLSLFunction& storage = node_storage(node);
      if (!parse_result.ok)
      {
        unregister_glsl_param_int_choices(node);
        storage.meta_hash = 0;
        return;
      }
      sync_glsl_param_int_choices(node, parse_result);
      for (const GLSLClosureCallback& callback : parse_result.analysis->closure_callbacks)
      {
        bNodeSocket* socket = find_node_input_socket_by_identifier(
          node, "closure." + callback.function.name);
        if (socket == nullptr || socket->type != SOCK_CLOSURE)
        {
          continue;
        }
        if (callback.description.has_value())
        {
          BLI_strncpy_utf8(
            socket->description, callback.description->c_str(), sizeof(socket->description));
        }
        else
        {
          socket->description[0] = '\0';
        }
      }
      if (storage.meta_hash == parse_result.analysis->meta_hash)
      {
        return;
      }

      /* Socket declarations already initialize defaults for newly created sockets. Re-applying
       * GLSL meta defaults here would overwrite user-edited values on refresh for unchanged
       * parameters with the same identifier. */
      for (const GLSLFunctionParam& param : parse_result.analysis->function.params)
      {
        if (param.type != GLSLBoundaryType::Int || param.meta.int_choices.is_empty())
        {
          continue;
        }
        bNodeSocket* socket = find_node_input_socket_by_identifier(node, param.identifier);
        if (socket == nullptr || socket->type != SOCK_INT || socket->default_value == nullptr)
        {
          continue;
        }
        bNodeSocketValueInt& value = *static_cast<bNodeSocketValueInt*>(socket->default_value);
        if (!glsl_int_choice_contains_value(param.meta.int_choices, value.value))
        {
          BLI_assert(param.meta.int_default_value.has_value());
          value.value = param.meta.int_default_value.value_or(0);
        }
      }
      storage.meta_hash = parse_result.analysis->meta_hash;
    }

    static void draw_glsl_define_settings(ui::Layout& layout,
                                          PointerRNA* ptr,
                                          Span<GLSLDefineMeta> defines);

    static void node_declare(NodeDeclarationBuilder& b)
    {
      const bNode* node = b.node_or_null();
      if (node == nullptr)
      {
        return;
      }

      const GLSLParseResult parse_result = parse_glsl_for_node(*node);
      if (!parse_result.ok)
      {
        b.declaration().skip_updating_sockets = parse_result.keep_existing_sockets;
        return;
      }

      const bool has_define_panel = !parse_result.analysis->defines.is_empty();
      const bool has_closure_panel = !parse_result.analysis->closure_callbacks.is_empty();
      b.use_custom_socket_order();
      b.allow_any_socket_order();

      auto add_output_declarations = [&](DeclarationListBuilder& builder) {
        if (parse_result.analysis->function.return_type != GLSLBoundaryType::Void)
        {
          GLSLFunctionParam output_param;
          output_param.type = parse_result.analysis->function.return_type;
          output_param.split_vec4 = parse_result.analysis->function.split_return();
          output_param.meta = parse_result.analysis->function.return_meta;
          output_param.type_name = parse_result.analysis->function.return_type_name;
          output_param.bundle = parse_result.analysis->function.return_bundle;
          output_param.dimensions = glsl_boundary_dimensions(parse_result.analysis->function.return_type);
          add_glsl_socket_declaration(builder,
                                      output_param,
                                      true,
                                      output_param.meta.label ? UString(*output_param.meta.label) :
                                      output_param.bundle && !output_param.bundle->label.empty() ?
                                          UString(output_param.bundle->label) :
                                          "Result"_ustr,
                                      UString(result_socket_identifier),
                                      node);
        }

        for (const GLSLFunctionParam& param : parse_result.analysis->function.params)
        {
          if (glsl_param_has_output_socket(param))
          {
            const UString socket_name(glsl_socket_display_name(param));
            const UString socket_identifier(make_socket_identifier("Out", param.name));
            add_glsl_socket_declaration(
                builder, param, true, socket_name, socket_identifier, node);
          }
        }
      };

      auto add_closure_panel = [&]() {
        if (!has_closure_panel)
        {
          return;
        }
        PanelDeclarationBuilder& closures_panel =
          b.add_panel("Closures"_ustr, make_closures_panel_identifier());
        add_glsl_closure_declarations(closures_panel, parse_result);
      };

      add_output_declarations(b);
      b.add_panel("Code Settings"_ustr, make_code_settings_panel_identifier())
          .default_closed(false)
          .add_default_layout();

      if (has_define_panel)
      {
        PanelDeclarationBuilder& defines_panel =
          b.add_panel("Defines"_ustr,
                      make_defines_panel_identifier(parse_result.analysis->defines_panel_default_closed))
            .default_closed(parse_result.analysis->defines_panel_default_closed);
        /* A declaration outlives parsing. Retain only its UI metadata, never the source/tokens
         * shared with the bounded analysis cache (including oversized, uncached results). */
        defines_panel.add_layout([defines = parse_result.analysis->defines](ui::Layout& layout,
                                                                           bContext* /*C*/,
                                                                           PointerRNA* ptr) {
          draw_glsl_define_settings(layout, ptr, defines);
        });
      }

      Map<std::string, int> panel_indices;
      for (const int panel_index : parse_result.analysis->function.panels.index_range())
      {
        const GLSLPanelMeta& panel = parse_result.analysis->function.panels[panel_index];
        panel_indices.add(panel.name, panel_index);
      }
      Map<std::string, PanelDeclarationBuilder*> panel_builders;
      auto ensure_panel_builder = [&](const std::string& panel_name) -> PanelDeclarationBuilder* {
        if (PanelDeclarationBuilder** existing_builder = panel_builders.lookup_ptr(panel_name))
        {
          return *existing_builder;
        }
        const int* panel_index = panel_indices.lookup_ptr(panel_name);
        if (panel_index == nullptr)
        {
          return nullptr;
        }
        const GLSLPanelMeta& panel = parse_result.analysis->function.panels[*panel_index];
        PanelDeclarationBuilder& panel_builder =
          b.add_panel(UString(panel.name), make_panel_identifier(panel.name)).default_closed(
            panel.default_closed);
        panel_builders.add(panel.name, &panel_builder);
        return &panel_builder;
      };

      for (const GLSLFunctionParam& param : parse_result.analysis->function.params)
      {
        if (glsl_param_has_input_socket(param))
        {
          const UString socket_name(glsl_socket_display_name(param));
          const UString socket_identifier(param.identifier);
          if (param.meta.panel_name.has_value())
          {
            if (PanelDeclarationBuilder* panel_builder = ensure_panel_builder(
                  *param.meta.panel_name))
            {
              add_glsl_socket_declaration(
                  *panel_builder, param, false, socket_name, socket_identifier, node);
              continue;
            }
          }
          add_glsl_socket_declaration(b, param, false, socket_name, socket_identifier, node);
        }
      }

      add_closure_panel();

    }

    static void draw_display_mode_switch(ui::Layout& layout, PointerRNA* ptr)
    {
      ui::Layout& row = layout.row(true);
      row.prop(ptr, "display_mode", ui::ITEM_R_EXPAND, std::nullopt, ICON_NONE);
    }

    static GLSLParseResult draw_node_layout_content(ui::Layout& layout, bContext* C, PointerRNA* ptr)
    {
      bNode& node = *static_cast<bNode*>(ptr->data);
      layout.use_property_split_set(false);
      layout.use_property_decorate_set(false);
      draw_display_mode_switch(layout, ptr);

      layout.use_property_split_set(true);
      layout.use_property_decorate_set(false);

      {
        ui::Layout& row = layout.row(false);
        row.prop(
          ptr, "source_mode", ui::ITEM_R_SPLIT_EMPTY_NAME | ui::ITEM_R_EXPAND, std::nullopt, ICON_NONE);
      }

      {
        const bool is_internal = RNA_enum_get(ptr, "source_mode") == SHD_GLSL_FUNCTION_SOURCE_INTERNAL;
        const bool has_script = RNA_pointer_get(ptr, "script").data != nullptr;

        if (is_internal && !has_script)
        {
          ui::Layout &split = layout.split(0.4f, false);
          split.use_property_split_set(false);
          split.use_property_decorate_set(false);

          ui::Layout &label_row = split.row(false);
          label_row.use_property_split_set(false);
          label_row.use_property_decorate_set(false);
          label_row.label("", ICON_NONE);

          ui::Layout &field_row = split.row(true);
          field_row.use_property_split_set(false);
          field_row.use_property_decorate_set(false);
          field_row.op("node.glsl_function_new_text", "", ICON_ADD);
          if (C != nullptr)
          {
            template_id(&field_row, C, ptr, "script", nullptr, nullptr, nullptr);
          }
          else
          {
            field_row.prop(ptr, "script", UI_ITEM_NONE, "", ICON_NONE);
          }
          field_row.op("node.glsl_function_reset_defaults", "", ICON_LOOP_BACK);
          field_row.op("node.glsl_function_refresh", "", ICON_FILE_REFRESH);
        }
        else
        {
          ui::Layout& row = layout.row(true);
          row.use_property_split_set(false);
          row.use_property_decorate_set(false);

          ui::Layout& source_row = row.row(true);
          if (is_internal)
          {
            if (C != nullptr)
            {
              template_id(&source_row, C, ptr, "script", nullptr, nullptr, nullptr);
            }
            else
            {
              source_row.prop(ptr, "script", UI_ITEM_NONE, "", ICON_NONE);
            }
          }
          else
          {
            source_row.prop(ptr, "filepath", UI_ITEM_NONE, "", ICON_NONE);
          }
          row.op("node.glsl_function_reset_defaults", "", ICON_LOOP_BACK);
          row.op("node.glsl_function_refresh", "", ICON_FILE_REFRESH);
        }
      }

      ui::Layout& function_row = layout.row(false);
      function_row.prop(ptr,
                        RNA_struct_find_property(ptr, "function_name"),
                        RNA_NO_INDEX,
                        0,
                        ui::ITEM_R_SPLIT_EMPTY_NAME,
                        std::nullopt,
                        ICON_NONE,
                        IFACE_("Auto"));

      const NodeShaderGLSLFunction& storage = node_storage(node);
      const GLSLParseResult parse_result = parse_glsl_for_node(node);
      cache_parse_status(node, parse_result);
      sync_glsl_define_values(node, parse_result);
      sync_glsl_meta_defaults(node, parse_result);

      if (parse_result.ok)
      {
        std::string label = (storage.function_name[0] == '\0' ? "Auto: " : "Using function: ") +
                            parse_result.analysis->function.name;
        layout.label(label.c_str(), ICON_NONE);
      }
      else if (!parse_result.error.empty())
      {
        layout.label(parse_result.error.c_str(), ICON_ERROR);
      }

      return parse_result;
    }

    static void draw_code_layout_content(ui::Layout& layout, bContext* C, PointerRNA* ptr)
    {
      layout.use_property_split_set(false);
      layout.use_property_decorate_set(false);

      bNode& node = *static_cast<bNode*>(ptr->data);
      const NodeShaderGLSLFunction& storage = node_storage(node);
      const bool is_internal = storage.source_mode == SHD_GLSL_FUNCTION_SOURCE_INTERNAL;
      const bool has_script = node.id != nullptr;
      draw_display_mode_switch(layout, ptr);

      ui::Layout& toolbar = layout.row(true);
      ui::Layout& function_field = toolbar.row(true);
      function_field.enabled_set(!is_internal || has_script);
      const GLSLParseResult parse_result = parse_glsl_for_node(node);
      function_field.red_alert_set(!parse_result.ok && !parse_result.error.empty());
      function_field.prop(ptr,
                          RNA_struct_find_property(ptr, "function_name"),
                          RNA_NO_INDEX,
                          0,
                          UI_ITEM_NONE,
                          "",
                          ICON_NONE,
                          IFACE_("Auto"));
      toolbar.op("node.glsl_function_refresh", "", ICON_FILE_REFRESH);

      ui::Layout& editor = layout.column(false);
      editor.enabled_set(is_internal && has_script && ID_IS_EDITABLE(node.id));
      if (C != nullptr)
      {
        editor.textbox(C, ptr, "source_code", std::nullopt, std::nullopt, 10);
      }
      else
      {
        editor.prop(ptr, "source_code", UI_ITEM_NONE, "", ICON_NONE);
      }

    }

    static void draw_glsl_define_settings(ui::Layout& layout,
                                          PointerRNA* ptr,
                                          Span<GLSLDefineMeta> defines)
    {
      if (defines.is_empty())
      {
        return;
      }

      bNode& node = *static_cast<bNode*>(ptr->data);
      NodeShaderGLSLFunction& storage = node_storage(node);
      if (storage.define_values == nullptr)
      {
        return;
      }

      layout.use_property_split_set(true);
      layout.use_property_decorate_set(false);

      for (const GLSLDefineMeta& define : defines)
      {
        NodeShaderGLSLDefineValue* value = nullptr;
        for (const int i : IndexRange(storage.define_values_num))
        {
          NodeShaderGLSLDefineValue& candidate = storage.define_values[i];
          if (candidate.type == define.type && define.name == candidate.name)
          {
            value = &candidate;
            break;
          }
        }
        if (value == nullptr)
        {
          continue;
        }

        PointerRNA value_ptr = RNA_pointer_create_discrete(
          ptr->owner_id, RNA_ShaderNodeGLSLDefineValue, value);
        const std::string label = define.label.value_or(define.name);
        if (define.type == SHD_GLSL_FUNCTION_DEFINE_INT && !define.int_choices.is_empty())
        {
          register_glsl_define_int_choices(*value, define.int_choices);
          layout.prop(&value_ptr,
                      "choice_value",
                      UI_ITEM_NONE,
                      define.int_choices_show_label ? label.c_str() : "",
                      ICON_NONE);
        }
        else
        {
          RNA_shader_node_glsl_define_value_choices_unregister(value, 1);
          const char* prop_name = define.type == SHD_GLSL_FUNCTION_DEFINE_BOOL ? "bool_value" :
                                                                                  "int_value";
          layout.prop(&value_ptr, prop_name, UI_ITEM_NONE, label.c_str(), ICON_NONE);
        }
        if (define.description.has_value() && !define.description->empty())
        {
          ui::Layout& description_row = layout.row(false);
          description_row.use_property_split_set(false);
          description_row.active_set(false);
          description_row.label(define.description->c_str(), ICON_NONE);
        }
      }
    }

    static void draw_glsl_define_panel(ui::Layout& layout,
                                       bContext* C,
                                       PointerRNA* ptr,
                                       const GLSLParseResult& parse_result,
                                       const char* panel_id)
    {
      if (C == nullptr || !parse_result.ok || parse_result.analysis->defines.is_empty())
      {
        return;
      }
      if (ui::Layout* panel = layout.panel(
            C, panel_id, parse_result.analysis->defines_panel_default_closed, IFACE_("Defines")))
      {
        draw_glsl_define_settings(*panel, ptr, parse_result.analysis->defines);
      }
    }

    static void node_layout(ui::Layout& layout, bContext* C, PointerRNA* ptr)
    {
      const bNode& node = *static_cast<const bNode*>(ptr->data);
      if ((node_storage(node).flags & SHD_GLSL_FUNCTION_CODE_MODE) != 0)
      {
        draw_code_layout_content(layout, C, ptr);
        return;
      }
      draw_node_layout_content(layout, C, ptr);
    }

    static void node_layout_ex(ui::Layout& layout, bContext* C, PointerRNA* ptr)
    {
      const bNode& node = *static_cast<const bNode*>(ptr->data);
      if ((node_storage(node).flags & SHD_GLSL_FUNCTION_CODE_MODE) != 0)
      {
        draw_code_layout_content(layout, C, ptr);
        return;
      }
      layout.prop(ptr, "interface_mode", UI_ITEM_NONE, IFACE_("Interface"), ICON_NONE);
      const GLSLParseResult parse_result = draw_node_layout_content(layout, C, ptr);
      draw_glsl_define_panel(layout,
                             C,
                             ptr,
                             parse_result,
                             parse_result.analysis->defines_panel_default_closed ?
                               "glsl_function_defines_closed" :
                               "glsl_function_defines");
    }

    static void node_init(bNodeTree* /*ntree*/, bNode* node)
    {
      node->storage = MEM_new<NodeShaderGLSLFunction>(__func__);
    }

    static bool prepare_sampler_input_bindings(GPUMaterial* mat,
      const bNode& node,
      const GLSLFunctionDefinition& function,
      GPUNodeStack* in)
    {
      if (in == nullptr || !glsl_function_has_sampler_inputs(function))
      {
        return true;
      }

      auto find_input_stack_by_identifier = [&](const StringRef identifier) -> GPUNodeStack*
        {
          int input_index = 0;
          for (const bNodeSocket* socket : node.input_sockets())
          {
            if (identifier == socket->identifier)
            {
              return &in[input_index];
            }
            input_index++;
          }
          return nullptr;
        };

      for (const GLSLFunctionParam& param : function.params)
      {
        if (!glsl_param_has_input_socket(param))
        {
          continue;
        }

        if (glsl_boundary_type_is_sampler(param.type))
        {
          const std::string socket_identifier = param.identifier;
          GPUNodeStack* stack = find_input_stack_by_identifier(socket_identifier);
          if (stack == nullptr)
          {
            return false;
          }

          const bNodeLink* sampler_link = nullptr;
          GLSLSamplerSourceKind source_kind = resolve_sampler_source_kind(
            node, param, sampler_link);
          if (source_kind == GLSLSamplerSourceKind::GLSLFunction && sampler_link != nullptr)
          {
            source_kind = resolve_nested_sampler_source_kind(param, *sampler_link, sampler_link);
          }
          if (source_kind == GLSLSamplerSourceKind::GroupInput)
          {
            source_kind = GLSLSamplerSourceKind::FallbackWhite;
          }
          if (ELEM(source_kind,
                   GLSLSamplerSourceKind::ClosureOutput,
                   GLSLSamplerSourceKind::FallbackWhite))
          {
            stack->type = GPU_FLOAT;
            /* Let graph linking create the placeholder only when it is consumed. Helper
             * specialization can fail before the wrapper is linked. */
            stack->link = nullptr;
            stack->value = GPU_node_stack_default_value(stack->type);
            continue;
          }

          if (source_kind == GLSLSamplerSourceKind::ImageHandle) {
            if (!stack->link || !glsl_boundary_type_is_sample2d(param.type)) {
              return false;
            }
            stack->type = GPU_TEX_HANDLE;
            continue;
          }
          std::string error;
          if (source_kind != GLSLSamplerSourceKind::ImageToClosure || sampler_link == nullptr ||
              !node_shader_image_to_closure_bind(mat, *sampler_link->fromnode, *stack, error))
          {
            return false;
          }
        }
      }

      return true;
    }

    static void node_update(bNodeTree* /*ntree*/, bNode* node)
    {
      const GLSLParseResult parse_result = parse_glsl_for_node(*node);
      cache_parse_status(*node, parse_result);
      sync_glsl_define_values(*node, parse_result);
      sync_glsl_meta_defaults(*node, parse_result);
    }

    static std::optional<std::string> find_connected_glsl_closure_callback_name(
      const bNode& node, const StringRef error)
    {
      const bNode* original_node = node.runtime->original;
      Vector<std::string> connected_helpers;
      const auto gather_connected_helpers = [&](const bNode& candidate_node) {
        for (const bNodeSocket* socket : candidate_node.input_sockets())
        {
          const StringRef identifier(socket->identifier);
          if (socket->type != SOCK_CLOSURE || !identifier.startswith("closure.") ||
              find_used_direct_link(*socket) == nullptr)
          {
            continue;
          }
          const std::string helper_name = identifier.drop_prefix(8);
          if (std::find(connected_helpers.begin(), connected_helpers.end(), helper_name) ==
              connected_helpers.end())
          {
            connected_helpers.append(helper_name);
          }
        }
      };

      gather_connected_helpers(node);
      if (original_node != nullptr && original_node != &node)
      {
        gather_connected_helpers(*original_node);
      }
      for (const std::string& helper_name : connected_helpers)
      {
        const std::string quoted_helper = "'" + helper_name + "'";
        if (error.find(quoted_helper) != StringRef::not_found)
        {
          return helper_name;
        }
      }
      return connected_helpers.is_empty() ? std::nullopt :
                                            std::make_optional(connected_helpers.first());
    }

    static int fail_glsl_closure_callback_material_compile(
      GPUMaterial* mat,
      bNode* node,
      const StringRef helper_name,
      const StringRef error,
      GPUNodeStack* out)
    {
      CLOG_ERROR(&LOG,
                 "GLSL Function material '%s' node '%s' closure callback '%s' failed: %.*s",
                 glsl_function_material_name(mat),
                 node->name,
                 std::string(helper_name).c_str(),
                 int(error.size()),
                 error.data());

      /* Keep a custom node call in the graph and make its generated dependency fail shader
       * compilation explicitly. This also works when parsing failed and no regular wrapper exists. */
      const std::string failure_name = "glsl_closure_callback_failure_" +
        std::to_string(node->identifier);
      const std::string failure_filename = failure_name + ".glsl";
      const std::string error_source = "#error GLSL_closure_callback_" +
        std::string(helper_name) + "_failed\n";
      GPU_material_generated_source_add(
        mat, failure_filename.c_str(), {}, error_source.c_str());
      return GPU_stack_link_custom(mat,
                                   node,
                                   failure_name.c_str(),
                                   failure_filename.c_str(),
                                   GPU_CUSTOM_NODE_DEPENDENCY_NONE,
                                   nullptr,
                                   out);
    }

    static bool node_insert_link(bke::NodeInsertLinkParams& params)
    {
      if (params.link.tonode != &params.node || params.link.tosock->type != SOCK_CLOSURE ||
        params.link.fromnode == nullptr || !params.link.fromnode->is_type("NodeClosureOutput"_ustr))
      {
        return true;
      }
      if (params.C == nullptr)
      {
        return true;
      }
      SpaceNode* snode = CTX_wm_space_node(params.C);
      if (snode == nullptr || snode->edittree != &params.ntree)
      {
        return true;
      }

      bNode& closure_output_node = *params.link.fromnode;
      const bke::bNodeZoneType* closure_zone_type = bke::zone_type_by_node_type(NODE_CLOSURE_OUTPUT);
      if (closure_zone_type == nullptr)
      {
        return true;
      }
      bNode* closure_input_node = closure_zone_type->get_corresponding_input(params.ntree,
        closure_output_node);
      if (closure_input_node == nullptr)
      {
        return true;
      }

      sync_sockets_closure(*snode, *closure_input_node, closure_output_node, nullptr, params.link.fromsock);
      return true;
    }

    /* Only transform the material's generated copy. The accepted Text, Meta, socket defaults and
     * standalone validation source retain the public GLSL API. In 5.3, node-tree state is passed
     * explicitly, including through user helper functions and captured closure callbacks. */
    static std::string glsl_material_context_source(
      const StringRef source,
      Set<std::string>& context_functions,
      const StringRef wrapper_name,
      const std::string& kg_name,
      const std::string& sd_name)
    {
      const Vector<GLSLToken> tokens = tokenize_glsl_source(source);
      Set<int64_t> declarations;
      Set<std::string> definitions;
      int brace_depth = 0;
      for (int i = 0; i < tokens.size(); i++) {
        const GLSLToken& token = tokens[i];
        if (token.kind != GLSLToken::Kind::Punctuation) {
          continue;
        }
        if (token.punctuation == '{') {
          brace_depth++;
        }
        else if (token.punctuation == '}') {
          brace_depth--;
        }
        else if (token.punctuation == '(' && brace_depth == 0 && i >= 2 &&
                 tokens[i - 1].kind == GLSLToken::Kind::Identifier &&
                 tokens[i - 2].kind == GLSLToken::Kind::Identifier)
        {
          int depth = 1;
          int j = i + 1;
          for (; j < tokens.size() && depth != 0; j++) {
            if (tokens[j].kind == GLSLToken::Kind::Punctuation) {
              depth += tokens[j].punctuation == '(';
              depth -= tokens[j].punctuation == ')';
            }
          }
          if (depth == 0 && j < tokens.size() &&
              tokens[j].kind == GLSLToken::Kind::Punctuation &&
              ELEM(tokens[j].punctuation, '{', ';'))
          {
            declarations.add(token.source_start);
            context_functions.add(tokens[i - 1].text);
            if (tokens[j].punctuation == '{') {
              definitions.add(tokens[i - 1].text);
            }
          }
        }
      }

      struct Edit {
        int64_t start;
        int64_t length;
        std::string text;
      };
      Vector<Edit> edits;
      /* Include macro bodies: a call inside a user macro needs the enclosing function's context
       * as well. Object-like namespace aliases have no opening parenthesis and stay unchanged. */
      const Vector<GLSLToken> call_tokens = tokenize_glsl_source(source, true);
      for (int i = 1; i + 1 < call_tokens.size(); i++) {
        const GLSLToken& token = call_tokens[i];
        const GLSLToken& name = call_tokens[i - 1];
        if (token.kind != GLSLToken::Kind::Punctuation || token.punctuation != '(' ||
            name.kind != GLSLToken::Kind::Identifier)
        {
          continue;
        }
        const bool context_function = context_functions.contains(name.text);
        if (!context_function && name.text != "texture_lod_bias_get" &&
            name.text != "drw_depth_screen_to_view")
        {
          continue;
        }
        const bool declaration = declarations.contains(token.source_start);
        /* This tokenizer omits numeric literals. Inspect the source so f(0) is not mistaken
         * for f(), while still accepting comment-only empty argument lists. */
        int64_t argument_start = token.source_end;
        while (argument_start < source.size()) {
          const char c = source[argument_start];
          if (std::isspace(static_cast<unsigned char>(c))) {
            argument_start++;
          }
          else if (c == '/' && argument_start + 1 < source.size() &&
                   source[argument_start + 1] == '*')
          {
            argument_start += 2;
            while (argument_start + 1 < source.size() &&
                   !(source[argument_start] == '*' && source[argument_start + 1] == '/'))
            {
              argument_start++;
            }
            argument_start = std::min(argument_start + 2, source.size());
          }
          else if (c == '/' && argument_start + 1 < source.size() &&
                   source[argument_start + 1] == '/')
          {
            while (argument_start < source.size() && source[argument_start] != '\n') {
              argument_start++;
            }
          }
          else {
            break;
          }
        }
        const bool empty = argument_start < source.size() && source[argument_start] == ')';
        if (!context_function) {
          /* Material GLSL bypasses BSL member-call lowering. Resolve engine helpers against
           * the current pass, leaving user-defined functions and explicit arguments alone. */
          if (name.text == "texture_lod_bias_get" && empty) {
            edits.append({token.source_end, 0, kg_name});
          }
          else if (name.text == "drw_depth_screen_to_view" && !empty) {
            edits.append({name.source_start, name.source_end - name.source_start,
                          "_depth_screen_to_view"});
            edits.append({token.source_end, 0, "_view_matrices_get(" + kg_name + ", " +
                                                sd_name + "), "});
          }
          continue;
        }
        const bool void_parameter = declaration && call_tokens[i + 1].text == "void" &&
                                    i + 2 < call_tokens.size() &&
                                    call_tokens[i + 2].punctuation == ')';
        const std::string parameters = declaration ?
          "KernelGlobals " + kg_name +
            (definitions.contains(name.text) ? ", inout ShadingData " : ", ShadingData ") + sd_name :
          kg_name + ", " + sd_name;
        if (declaration && name.text == wrapper_name) {
          /* GPU_stack_link_custom appends hidden inputs before the output sockets. */
          int depth = 0;
          for (int j = i + 1; j < call_tokens.size(); j++) {
            const GLSLToken& arg = call_tokens[j];
            if (depth == 0 && arg.kind == GLSLToken::Kind::Identifier && arg.text == "out") {
              edits.append({arg.source_start, 0, parameters + ", "});
              break;
            }
            if (arg.kind == GLSLToken::Kind::Punctuation) {
              if (arg.punctuation == ')' && depth == 0) {
                edits.append({arg.source_start, 0, (empty ? "" : ", ") + parameters});
                break;
              }
              depth += arg.punctuation == '(';
              depth -= arg.punctuation == ')';
            }
          }
        }
        else {
          edits.append({token.source_end,
                        void_parameter ? call_tokens[i + 1].source_end - token.source_end : 0,
                        parameters + (empty || void_parameter ? "" : ", ")});
        }
      }
      std::string result(source);
      for (int i = edits.size() - 1; i >= 0; i--) {
        result.replace(edits[i].start, edits[i].length, edits[i].text);
      }
      return result;
    }

    static std::string glsl_material_builtin_context_source(
      const StringRef source,
      Set<std::string>& context_functions,
      const std::string& kg_name,
      const std::string& sd_name)
    {
      std::string result = glsl_material_context_source(
        source, context_functions, {}, kg_name, sd_name);
      const auto replace_all = [&](const StringRef from, const std::string& to) {
        size_t offset = 0;
        while ((offset = result.find(std::string(from), offset)) != std::string::npos) {
          result.replace(offset, from.size(), to);
          offset += to.size();
        }
      };
      replace_all("g_data.", sd_name + ".");
      replace_all("coordinate_incoming(", "coordinate_incoming(" + kg_name + ", " + sd_name + ", ");
      /* Runtime GLSL bypasses BSL's member-call lowering. Use its emitted free functions. */
      replace_all("view_matrices_get()", "_view_matrices_get(" + kg_name + ", " + sd_name + ")");
      replace_all("object_matrices_get()", "_object_matrices_get(" + kg_name + ", " + sd_name + ")");
      replace_all("node_light_probe_color(vec3(0.0), 1.0,",
                  "node_light_probe_color(vec3(0.0), 1.0, " + kg_name + ", " + sd_name + ",");
      replace_all("#if defined(CREATE_INFO_eevee_LightprobeRenderData)", "#if 1");
      return result;
    }

    static int glsl_zero_outputs(GPUMaterial *mat, GPUNodeStack *out)
    {
      for (GPUNodeStack *socket = out; socket && !socket->end; socket++) {
        if (!socket->hasoutput || socket->type == GPU_NONE) {
          continue;
        }
        /* GPU_constant is consumed by its first input. Only a node output can be
         * shared by all downstream users while the function is invalid. */
        const char *set_function = GPU_material_set_function(socket->type);
        socket->value = GPU_node_stack_default_value(socket->type);
        if (!set_function || !GPU_link(mat, set_function, GPU_constant(*socket), &socket->link)) {
          return 0;
        }
      }
      return 1;
    }

    static int gpu_shader_glsl_function(GPUMaterial* mat,
      bNode* node,
      bNodeExecData* /*execdata*/,
      GPUNodeStack* in,
      GPUNodeStack* out)
    {
      if (!active_closure_helper_nodes.is_empty())
      {
        const bNode* logical_node = node->runtime->original ? node->runtime->original : node;
        for (const bNode* active_logical_node : active_closure_helper_nodes)
        {
          if (active_logical_node == logical_node)
          {
            if (GPU_material_closure_uv_source_get(mat).is_empty())
            {
              GPU_material_closure_callback_input_frame_error_set(
                mat,
                "Recursive GLSL Function dependency reached node '" +
                  std::string(logical_node->name) + "'");
              CLOG_ERROR(&LOG,
                         "Recursive GLSL closure callback dependency reached node '%s'",
                         logical_node->name);
              return 0;
            }
            return glsl_zero_outputs(mat, out);
          }
        }
      }

      const GLSLParseResult parse_result = parse_glsl_for_node(*node);
      cache_parse_status(*node, parse_result);
      sync_glsl_define_values(*node, parse_result);
      sync_glsl_meta_defaults(*node, parse_result);

      if (!parse_result.ok)
      {
        if (const std::optional<std::string> helper_name =
              find_connected_glsl_closure_callback_name(*node, parse_result.error))
        {
          return fail_glsl_closure_callback_material_compile(
            mat, node, *helper_name, parse_result.error, out);
        }
        if (GPU_material_closure_callback_input_frame_error_set(
              mat,
              "GLSL Function node '" + std::string(node->name) +
                "' could not parse: " + parse_result.error))
        {
          return 0;
        }
        return glsl_zero_outputs(mat, out);
      }
      if (parse_result.analysis->uses_eevee_light_access)
      {
        GPU_material_flag_set(mat, GPU_MATFLAG_GLSL_LIGHT_ACCESS);
      }
      for (const std::string &name : parse_result.analysis->light_parameter_names) {
        GPU_material_light_shader_parameter_ensure(mat, name.c_str());
      }
      if (parse_result.analysis->uses_lightprobe_access)
      {
        GPU_material_flag_set(mat, GPU_MATFLAG_LIGHTPROBE_ACCESS);
      }
      if (!prepare_sampler_input_bindings(mat, *node, parse_result.analysis->function, in))
      {
        if (const std::optional<std::string> helper_name =
              find_connected_glsl_closure_callback_name(*node, {}))
        {
          return fail_glsl_closure_callback_material_compile(
            mat, node, *helper_name, "sampler input preparation failed", out);
        }
        if (GPU_material_closure_callback_input_frame_error_set(
              mat,
              "GLSL Function node '" + std::string(node->name) +
                "' sampler input preparation failed"))
        {
          return 0;
        }
        CLOG_WARN(&LOG,
          "GLSL Function material '%s' node '%s' sampler preparation failed",
          glsl_function_material_name(mat),
          node->name);
        return glsl_zero_outputs(mat, out);
      }

      std::string library_source;
      std::string wrapper_source;
      std::string specialized_error;
      bool uses_handles = false;
      if (!build_specialized_glsl_sources(
        mat, *node, parse_result, library_source, wrapper_source, uses_handles, specialized_error))
      {
        GPU_material_node_error_record(mat,
                                       *node,
                                       shader_glsl_bundle_error_signature(*node),
                                       "GLSL Function specialization failed: " + specialized_error);
        if (const std::optional<std::string> helper_name =
              find_connected_glsl_closure_callback_name(*node, specialized_error))
        {
          return fail_glsl_closure_callback_material_compile(
            mat, node, *helper_name, specialized_error, out);
        }
        if (GPU_material_closure_callback_input_frame_error_set(
              mat,
              "GLSL Function node '" + std::string(node->name) +
                "' specialization failed: " + specialized_error))
        {
          return 0;
        }
        CLOG_WARN(&LOG,
          "GLSL Function material '%s' node '%s' specialized source build failed: %s",
          glsl_function_material_name(mat),
          node->name,
          specialized_error.c_str());
        return glsl_zero_outputs(mat, out);
      }
      /* Pick hidden identifiers absent from this user's source, including locals and macros. */
      std::string context_prefix = "npr_material_context_";
      while (library_source.find(context_prefix) != std::string::npos ||
             wrapper_source.find(context_prefix) != std::string::npos)
      {
        context_prefix += "x";
      }
      const std::string kg_name = context_prefix + "kg";
      const std::string sd_name = context_prefix + "sd";
      Set<std::string> context_functions;
      const std::string diagnostic_signature = shader_glsl_bundle_error_signature(*node);
      const auto register_diagnostic = [&](const std::string &name) {
        GPU_material_expression_source_add(
            mat, *node, {name, "GLSL Function", ""}, diagnostic_signature);
      };
      register_diagnostic(parse_result.wrapper_name);
      for (const std::string &name : parse_result.analysis->function_names) {
        register_diagnostic(parse_result.source_prefix + name);
      }
      for (const char* name : {"glsl_light_count", "glsl_light_iterator_next", "glsl_light_get",
                               "glsl_light_shadow", "glsl_light_shadow_raw",
                               "glsl_light_cast_shadow_raw"})
      {
        context_functions.add(name);
      }
      for (const std::string& name : parse_result.analysis->function_names) {
        context_functions.add(name);
        context_functions.add(parse_result.source_prefix + name);
      }
      if (parse_result.analysis->uses_geometry_access)
      {
        const std::string geometry_helper_source = glsl_material_builtin_context_source(
          build_glsl_geometry_helper_block(), context_functions, kg_name, sd_name);
        GPU_material_generated_source_add(
          mat, GPU_GLSL_FUNCTION_GEOMETRY_HELPER_FILENAME, {}, geometry_helper_source.c_str());
      }
      if (parse_result.analysis->uses_matrix_access)
      {
        for (const char *name : {"glsl_view_matrix", "glsl_view_matrix_inverse",
                                 "glsl_projection_matrix", "glsl_projection_matrix_inverse",
                                 "glsl_view_projection_matrix", "glsl_view_projection_matrix_inverse",
                                 "glsl_model_matrix", "glsl_model_matrix_inverse",
                                 "glsl_model_view_matrix", "glsl_model_view_projection_matrix",
                                 "glsl_normal_matrix", "glsl_stencil_uv"}) {
          register_diagnostic(name);
        }
        const std::string matrix_helper_source = glsl_material_builtin_context_source(
          build_glsl_matrix_helper_block(), context_functions, kg_name, sd_name);
        GPU_material_generated_source_add(
          mat, GPU_GLSL_FUNCTION_MATRIX_HELPER_FILENAME, {}, matrix_helper_source.c_str());
      }
      if (parse_result.analysis->uses_lightprobe_access)
      {
        const std::string lightprobe_helper_source = glsl_material_builtin_context_source(
          build_glsl_lightprobe_helper_block(), context_functions, kg_name, sd_name);
        Vector<StringRefNull> lightprobe_helper_dependencies;
        lightprobe_helper_dependencies.append(glsl_light_probe_color_helper_filename);
        GPU_material_generated_source_add(
          mat,
          GPU_GLSL_FUNCTION_LIGHTPROBE_HELPER_FILENAME,
          lightprobe_helper_dependencies,
          lightprobe_helper_source.c_str());
      }
      std::string bundle_diagnostic_signature;
      std::function<void(const GLSLBundleField &, const std::string &)> register_bundle_defaults;
      register_bundle_defaults = [&](const GLSLBundleField &field, const std::string &path) {
        if (field.default_expression) {
          if (bundle_diagnostic_signature.empty()) {
            bundle_diagnostic_signature = shader_glsl_bundle_error_signature(*node);
          }
          GPU_material_expression_source_add(mat,
                                             *node,
                                             {bundle_default_function_name(parse_result, path),
                                              "Bundle default '" + path + "'",
                                              ""},
                                             bundle_diagnostic_signature);
        }
        for (const auto &member : field.members) {
          register_bundle_defaults(member, path + "." + member.name);
        }
      };
      for (const auto &param : parse_result.analysis->function.params) {
        if (param.bundle && glsl_param_has_input_socket(param)) {
          register_bundle_defaults(*param.bundle, param.name);
        }
      }
      Vector<StringRefNull> library_dependencies;
      if (uses_handles) {
        Set<std::string> handle_functions;
        handle_functions.add("TextureHandle_eval_uv");
        const std::string helpers = std::string(
            "#ifdef MAT_FILTER\n"
            "ivec2 filter_source_extent(TextureHandle img);\n"
            "vec4 filter_sample_uv(TextureHandle img, vec2 uv, bool linear_sample);\n"
            "#endif\n") +
            glsl_material_context_source(nodes::glsl_image_handle_source, handle_functions, {},
                                         "handle_kg", "handle_sd");
        for (const std::string &name : handle_functions) {
          context_functions.add(name);
        }
        GPU_material_generated_source_add(mat, "glsl_image_handle.glsl", {}, helpers.c_str());
        library_dependencies.append("glsl_image_handle.glsl");
      }
      library_source = glsl_material_context_source(
        library_source, context_functions, {}, kg_name, sd_name);
      wrapper_source = glsl_material_context_source(
        wrapper_source, context_functions, parse_result.wrapper_name, kg_name, sd_name);
      GPU_material_generated_source_add(
        mat,
        parse_result.source_filename.c_str(),
        library_dependencies,
        library_source.c_str(),
        parse_result.analysis->shadow_independent);

      Vector<StringRefNull> dependencies;
      if (parse_result.analysis->uses_eevee_light_access)
      {
        /* Share one helper library across all GLSL Function nodes in the material and let the
         * dependency resolver deduplicate Eevee light/shadow support code. */
        dependencies.append(glsl_light_access_helper_filename);
      }
      dependencies.append(parse_result.source_filename.c_str());
      eGPUCustomNodeDependencyFlag dependency_flags = GPU_CUSTOM_NODE_DEPENDENCY_SHADING_CONTEXT;
      if (parse_result.analysis->uses_geometry_access)
      {
        dependency_flags = eGPUCustomNodeDependencyFlag(
          dependency_flags | GPU_CUSTOM_NODE_DEPENDENCY_GLSL_GEOMETRY_HELPERS);
      }
      if (parse_result.analysis->uses_matrix_access)
      {
        dependency_flags = eGPUCustomNodeDependencyFlag(
          dependency_flags | GPU_CUSTOM_NODE_DEPENDENCY_GLSL_MATRIX_HELPERS);
      }
      if (parse_result.analysis->uses_lightprobe_access)
      {
        dependency_flags = eGPUCustomNodeDependencyFlag(
          dependency_flags | GPU_CUSTOM_NODE_DEPENDENCY_GLSL_LIGHTPROBE_HELPERS);
      }
      GPU_material_generated_source_add(
        mat,
        parse_result.wrapper_filename.c_str(),
        dependencies,
        wrapper_source.c_str(),
        parse_result.analysis->shadow_independent);

      const int link_result = GPU_stack_link_custom(mat,
                                                    node,
                                                    parse_result.wrapper_name.c_str(),
                                                    parse_result.wrapper_filename.c_str(),
                                                    dependency_flags,
                                                    in,
                                                    out);
      if (link_result == 0)
      {
        if (const std::optional<std::string> helper_name =
              find_connected_glsl_closure_callback_name(*node, {}))
        {
          return fail_glsl_closure_callback_material_compile(
            mat, node, *helper_name, "generated wrapper graph link failed", out);
        }
        GPU_material_closure_callback_input_frame_error_set(
          mat,
          "GLSL Function node '" + std::string(node->name) +
            "' generated wrapper graph link failed");
      }
      return link_result;
    }

  }  // namespace nodes::node_shader_glsl_function_cc

  namespace nodes {

  bool GLSLBundleField::is_optional() const
  {
    if (default_expression) {
      return true;
    }
    if (members.is_empty() || matrix) {
      return false;
    }
    return std::all_of(members.begin(), members.end(), [](const GLSLBundleField &member) {
      return member.is_optional();
    });
  }

  std::string shader_glsl_bundle_leaf_identifier(StringRef root, StringRef path)
  {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char c : std::string(root) + ":" + std::string(path)) {
      hash = (hash ^ c) * UINT64_C(1099511628211);
    }
    std::stringstream ss;
    ss << "bundle_" << std::hex << hash;
    return ss.str();
  }

  bool glsl_interface_layout(bNodeTree &tree,
                             bNode &node,
                             const int target_mode,
                             Vector<GLSLVectorPort> &ports,
                             Vector<GLSLClosureLayout> &zones,
                             std::string &error)
  {
    using namespace node_shader_glsl_function_cc;
    if (node.inputs.is_empty() && node.outputs.is_empty()) {
      return true;
    }
    /* Check both layouts before changing links. An otherwise valid Native signature can collide
     * with a generated Legacy W identifier. */
    const auto current = parse_glsl_for_node(node);
    if (!current.ok) {
      error = current.error;
      return false;
    }
    auto &storage = node_storage(node);
    const int old_mode = storage.interface_mode;
    storage.interface_mode = target_mode;
    const auto candidate = parse_glsl_for_node(node);
    storage.interface_mode = old_mode;
    if (!candidate.ok) {
      error = candidate.error;
      return false;
    }
    for (const auto &callback : candidate.analysis->closure_callbacks) {
      const auto &fn = callback.function;
      const bool changes = fn.return_type == GLSLBoundaryType::Vec4 ||
          std::any_of(fn.params.begin(), fn.params.end(), [](const GLSLFunctionParam &param) {
            return param.type == GLSLBoundaryType::Vec4;
          });
      auto *socket = bke::node_find_socket(node, SOCK_IN, UString("closure." + fn.name));
      if (!changes || !socket || !socket->is_directly_linked()) {
        continue;
      }
      bNodeLink *link = socket->directly_linked_links().first();
      while (link->fromnode->is_reroute() && link->fromsock->directly_linked_links().size() == 1 &&
             link->fromnode->input_socket(0).is_directly_linked() && (link->flag & NODE_LINK_VALID))
      {
        link = link->fromnode->input_socket(0).directly_linked_links().first();
      }
      bNode &exit = *link->fromnode;
      if (!exit.is_type("NodeClosureOutput"_ustr) || link->fromsock->directly_linked_links().size() != 1) {
        error = "Resolve the shared or indirect vec4 Closure signature for '" + fn.name +
                "' before changing the interface";
        return false;
      }
      bNode *entry = bke::zone_type_by_node_type(NODE_CLOSURE_OUTPUT)->get_corresponding_input(tree, exit);
      if (!entry) {
        error = "Pair the Closure Input for '" + fn.name + "' before changing the interface";
        return false;
      }
      GLSLClosureCallback previous = callback;
      previous.function.set_interface(old_mode == SHD_GLSL_FUNCTION_INTERFACE_NATIVE);
      const ClosureSignature before = build_glsl_closure_signature(previous);
      if (!glsl_closure_callback_signatures_have_same_abi(
              before, ClosureSignature::from_closure_output_node(exit, false), fn.name, error))
      {
        return false;
      }
      ClosureSignature after = build_glsl_closure_signature(callback);
      const auto add_zone_port = [&](const std::string &key, const bool output) {
        bNode &owner = output ? exit : *entry;
        const auto &old_items = output ? before.outputs : before.inputs;
        const auto &new_items = output ? after.outputs : after.inputs;
        const int index = old_items.index_of_try_as(key);
        const auto sockets = output ? owner.input_sockets() : owner.output_sockets();
        const UString w = fn.native_vectors ? sockets[index + 1]->identifier_ustr() : ""_ustr;
        ports.append({output ? SOCK_IN : SOCK_OUT, sockets[index]->identifier_ustr(), w,
                      &owner, int(new_items.index_of_try_as(key))});
      };
      if (fn.return_type == GLSLBoundaryType::Vec4) {
        add_zone_port("Result", true);
      }
      for (const auto &param : fn.params) {
        if (param.type == GLSLBoundaryType::Vec4) {
          add_zone_port(param.name, glsl_param_has_output_socket(param));
        }
      }
      zones.append({entry, &exit, std::move(after)});
    }
    const auto add_port = [&](eNodeSocketInOut direction, const std::string &identifier) {
      ports.append({direction, UString(identifier),
                    UString(make_split_vec4_w_socket_identifier(identifier)), &node});
    };
    const auto &fn = candidate.analysis->function;
    if (fn.return_type == GLSLBoundaryType::Vec4) {
      add_port(SOCK_OUT, result_socket_identifier);
    }
    for (const auto &param : fn.params) {
      if (param.type == GLSLBoundaryType::Vec4) {
        if (glsl_param_has_input_socket(param)) {
          add_port(SOCK_IN, param.identifier);
        }
        if (glsl_param_has_output_socket(param)) {
          add_port(SOCK_OUT, make_socket_identifier("Out", param.name));
        }
      }
    }
    return true;
  }

  bool shader_glsl_bundle_interface(const bNode &node,
                                    GLSLBundleInterface &r_interface,
                                    std::string &r_error)
  {
    if (!node.is_type("ShaderNodeGLSLFunction"_ustr)) {
      return true;
    }
    const auto parsed = node_shader_glsl_function_cc::parse_glsl_for_node(node);
    if (!parsed.ok) {
      r_error = parsed.error;
      return false;
    }
    const auto &function = parsed.analysis->function;
    for (const auto &param : function.params) {
      if (param.bundle) {
        r_interface.sockets.append(
            {param.identifier,
             node_shader_glsl_function_cc::glsl_param_has_output_socket(param) ? SOCK_OUT :
                                                                                 SOCK_IN,
             *param.bundle});
      }
    }
    if (function.return_bundle) {
      r_interface.sockets.append({node_shader_glsl_function_cc::result_socket_identifier,
                                  SOCK_OUT,
                                  *function.return_bundle});
    }
    return true;
  }

  void shader_glsl_bundle_lower_node(bNodeTree &tree,
                                     bNode &node,
                                     std::shared_ptr<const GLSLBundleLowering> lowering)
  {
    node.runtime->glsl_bundle_lowering = std::move(lowering);
    update_node_declaration_and_sockets(tree, node);
  }

  std::string shader_glsl_bundle_error_signature(const bNode &node)
  {
    std::string source, error;
    if (node.is_type("ShaderNodeGLSLFunction"_ustr)) {
      node_shader_glsl_function_cc::load_glsl_source(node, source, error);
      source += "\n" +
                std::string(
                    static_cast<const NodeShaderGLSLFunction *>(node.storage)->function_name);
    }
    else {
      source = node.idname;
    }
    return shader_glsl_bundle_leaf_identifier("diagnostic", source);
  }

  std::string shader_glsl_bundle_error_get(const bNode &node)
  {
    if (node.is_type("ShaderNodeGLSLFunction"_ustr)) {
      const auto parsed = node_shader_glsl_function_cc::parse_glsl_for_node(node);
      if (!parsed.ok) {
        return parsed.error;
      }
    }
    std::string result;
    for (const std::string &message :
         bke::shader_node_compile_errors(node, shader_glsl_bundle_error_signature(node)))
    {
      if (!result.empty()) {
        result += "\n";
      }
      result += message;
    }
    return result;
  }

  bool shader_glsl_bundle_create_input(Main &bmain,
                                       bNodeTree &tree,
                                       bNode &node,
                                       StringRef socket_identifier,
                                       StringRef override_path,
                                       std::string &r_error)
  {
    GLSLBundleInterface interface;
    if (!shader_glsl_bundle_interface(node, interface, r_error)) {
      return false;
    }
    const GLSLBundleSocket *schema = nullptr;
    for (const auto &candidate : interface.sockets) {
      if (candidate.in_out == SOCK_IN && candidate.identifier == socket_identifier) {
        schema = &candidate;
        break;
      }
    }
    if (!schema) {
      r_error = "This input has no valid GLSL bundle interface";
      return false;
    }
    tree.ensure_topology_cache();
    bNodeSocket *target = node.input_by_identifier(UString(socket_identifier));
    if (!target) {
      r_error = "The GLSL input interface is out of date";
      return false;
    }
    const std::string requested = std::string(override_path);
    if (!requested.empty()) {
      const std::string prefix = schema->field.name + ".";
      if (!StringRef(requested).startswith(prefix)) {
        r_error = "Invalid bundle member path";
        return false;
      }
      GLSLBundleField copy = schema->field;
      GLSLBundleField *field = node_shader_glsl_function_cc::find_bundle_field(
          copy, StringRef(requested).drop_prefix(prefix.size()));
      if (!field || !field->default_expression) {
        r_error = "Only optional members can be added as overrides";
        return false;
      }
    }
    auto source_combine = [&](bNodeSocket &socket) -> bNode * {
      const bNodeLink *link = node_shader_glsl_function_cc::find_used_direct_link(socket);
      if (!link) {
        return nullptr;
      }
      bNode *source = link->fromnode;
      int depth = 0;
      while (source && source->is_reroute() && depth++ < 32) {
        link = node_shader_glsl_function_cc::find_used_direct_link(source->input_socket(0));
        source = link ? link->fromnode : nullptr;
      }
      return source && source->is_type("NodeCombineBundle"_ustr) &&
                     &source->owner_tree() == &tree ?
                 source :
                 nullptr;
    };
    bNode *existing = source_combine(*target);
    if (target->is_directly_linked() && !existing) {
      r_error =
          "Edit the source bundle inside its node group; this operation only changes a local "
          "Combine Bundle";
      return false;
    }
    if (existing && requested.empty()) {
      r_error = "An input bundle is already connected; use Sync on its Combine Bundle";
      return false;
    }
    auto wanted = [&](const GLSLBundleField &field, const std::string &path) {
      return !field.is_optional() || requested == path ||
             StringRef(requested).startswith(path + ".");
    };
    /* Validate the entire edited path before creating or changing any node. */
    std::function<bool(bNode *, const GLSLBundleField &, const std::string &)> validate;
    validate = [&](bNode *combine, const GLSLBundleField &field, const std::string &path) {
      if (!combine) {
        return true;
      }
      auto &storage = *static_cast<NodeCombineBundle *>(combine->storage);
      for (const auto &member : field.members) {
        const std::string child_path = path + "." + member.name;
        if (!wanted(member, child_path)) {
          continue;
        }
        for (int i = 0; i < storage.items_num; i++) {
          const auto &item = storage.items[i];
          if (member.name != item.name) {
            continue;
          }
          if (!bundle_socket_types_compatible(member.socket_type,
                                              member.dimensions,
                                              item.socket_type,
                                              item.vector_socket_dimensions))
          {
            r_error = "Bundle field '" + child_path +
                      "' has an incompatible type; no fields were changed";
            return false;
          }
          if (!member.members.is_empty() && StringRef(requested).startswith(child_path + ".")) {
            bNodeSocket &input = combine->input_socket(i);
            bNode *child = source_combine(input);
            if (input.is_directly_linked() && !child) {
              r_error = "Edit the source of nested bundle '" + child_path + "' directly";
              return false;
            }
            if (!validate(child, member, child_path)) {
              return false;
            }
          }
        }
      }
      return true;
    };
    if (!validate(existing, schema->field, schema->field.name)) {
      return false;
    }
    std::function<bNode &(bNode *, const GLSLBundleField &, const std::string &, float, float)>
        create;
    create = [&](bNode *combine,
                 const GLSLBundleField &field,
                 const std::string &path,
                 float x,
                 float y) -> bNode & {
      if (!combine) {
        combine = bke::node_add_node(nullptr, tree, "NodeCombineBundle"_ustr);
        combine->parent = node.parent;
        STRNCPY_UTF8(combine->label, field.type_name.c_str());
        combine->location[0] = x;
        combine->location[1] = y;
        /* Dynamic nodes have no sockets until their declaration is built. An all-optional
         * interface adds no members below, but its empty Bundle still needs an output. */
        update_node_declaration_and_sockets(tree, *combine);
        tree.ensure_topology_cache();
      }
      int child_index = 0;
      for (const auto &member : field.members) {
        const std::string child_path = path + "." + member.name;
        if (!wanted(member, child_path)) {
          continue;
        }
        auto &storage = *static_cast<NodeCombineBundle *>(combine->storage);
        NodeCombineBundleItem *item = nullptr;
        for (int i = 0; i < storage.items_num; i++) {
          if (member.name == storage.items[i].name) {
            item = &storage.items[i];
            break;
          }
        }
        const bool added = item == nullptr;
        if (!item) {
          item = socket_items::add_item_with_socket_type_and_name<CombineBundleItemsAccessor>(
              tree,
              *combine,
              member.socket_type,
              member.name.c_str(),
              member.socket_type == SOCK_VECTOR ? std::make_optional(member.dimensions) :
                                                  std::nullopt);
          item->structure_type = NodeSocketInterfaceStructureType::Single;
          update_node_declaration_and_sockets(tree, *combine);
          tree.ensure_topology_cache();
        }
        bNodeSocket *input = combine->input_by_identifier(
            UString(CombineBundleItemsAccessor::socket_identifier_for_item(*item)));
        if (!member.members.is_empty()) {
          if (!input->is_directly_linked() || StringRef(requested).startswith(child_path + ".")) {
            bNode *child = source_combine(*input);
            bNode &created = create(
                child, member, child_path, x - 260.0f, y - child_index * 160.0f);
            if (!input->is_directly_linked()) {
              bke::node_add_link(tree, created, created.output_socket(0), *combine, *input);
            }
            child_index++;
          }
        }
        else if (added && member.literal_default) {
          switch (member.socket_type) {
            case SOCK_FLOAT:
              input->default_value_typed<bNodeSocketValueFloat>()->value = member.default_value.x;
              break;
            case SOCK_INT:
              input->default_value_typed<bNodeSocketValueInt>()->value = member.int_default;
              break;
            case SOCK_BOOLEAN:
              input->default_value_typed<bNodeSocketValueBoolean>()->value =
                  member.default_value.x != 0.0f;
              break;
            case SOCK_VECTOR:
              copy_v4_v4(input->default_value_typed<bNodeSocketValueVector>()->value,
                         member.default_value);
              break;
            case SOCK_RGBA: {
              copy_v4_v4(input->default_value_typed<bNodeSocketValueRGBA>()->value,
                         member.default_value);
              if (member.dimensions == 3) {
                input->default_value_typed<bNodeSocketValueRGBA>()->value[3] = 1.0f;
              }
              break;
            }
            default:
              break;
          }
        }
        if (added) {
          if (!member.description.empty()) {
            STRNCPY_UTF8(input->description, member.description.c_str());
          }
          if (!member.label.empty()) {
            STRNCPY_UTF8(input->label, member.label.c_str());
          }
          if (member.socket_type == SOCK_FLOAT) {
            auto &value = *input->default_value_typed<bNodeSocketValueFloat>();
            value.subtype = member.subtype;
            if (member.min_value) {
              value.min = *member.min_value;
            }
            if (member.max_value) {
              value.max = *member.max_value;
            }
          }
          if (member.socket_type == SOCK_INT) {
            auto &value = *input->default_value_typed<bNodeSocketValueInt>();
            value.subtype = member.subtype;
            if (member.int_min_value) {
              value.min = *member.int_min_value;
            }
            if (member.int_max_value) {
              value.max = *member.int_max_value;
            }
          }
          if (member.socket_type == SOCK_VECTOR) {
            auto &value = *input->default_value_typed<bNodeSocketValueVector>();
            value.subtype = member.subtype;
            if (member.min_value) {
              value.min = *member.min_value;
            }
            if (member.max_value) {
              value.max = *member.max_value;
            }
          }
        }
      }
      BKE_ntree_update_tag_node_property(&tree, combine);
      return *combine;
    };
    bNode &combine = create(
        existing, schema->field, schema->field.name, node.location[0] - 260.0f, node.location[1]);
    if (!target->is_directly_linked()) {
      bke::node_add_link(tree, combine, combine.output_socket(0), node, *target);
    }
    BKE_ntree_update_tag_node_property(&tree, &node);
    BKE_main_ensure_invariants(bmain, tree.id);
    return true;
  }

  }  // namespace nodes

  bool node_shader_image_to_closure_bind(GPUMaterial *mat,
                                         const bNode &source,
                                         GPUNodeStack &stack,
                                         std::string &r_error)
  {
    namespace file_ns = nodes::node_shader_glsl_function_cc;
    Image *image = id_cast<Image *>(source.id);
    if (image == nullptr || image->source == IMA_SRC_TILED) {
      r_error = image ? "Image closures do not support UDIM tiled images" :
                        "Choose an image on the Image to Closure node";
      return false;
    }
    const GPUSamplerState sampler_state = file_ns::sampler_state_from_image_to_closure_node(source);
    switch (file_ns::image_to_closure_texture_type(source)) {
      case IMA_IMAGE_TO_CLOSURE_TEXTURE_2D:
        stack.type = GPU_TEX2D;
        stack.link = GPU_image(mat, image, nullptr, sampler_state);
        break;
      case IMA_IMAGE_TO_CLOSURE_TEXTURE_3D_LUT_STRIP: {
        ImageVolumeInfo dimensions;
        if (!BKE_image_volume_info(image, *file_ns::image_to_closure_storage(source), dimensions, r_error)) {
          return false;
        }
        stack.type = GPU_TEX3D;
        stack.link = GPU_image_3d_lut_strip(mat, image, nullptr, dimensions.width,
                                          dimensions.height, dimensions.depth, sampler_state, dimensions.options);
        break;
      }
      case IMA_IMAGE_TO_CLOSURE_TEXTURE_CUBE_STRIP:
        stack.type = GPU_TEXCUBE;
        stack.link = GPU_image_cube_strip(mat, image, nullptr, sampler_state);
        break;
      default:
        r_error = "Unsupported image closure texture type";
        return false;
    }
    return stack.link != nullptr;
  }

  bool node_shader_glsl_function_source_get(const bNode& node,
                                            std::string& r_source,
                                            std::string& r_error)
  {
    return nodes::node_shader_glsl_function_cc::load_glsl_source(node, r_source, r_error);
  }

  bool node_shader_glsl_function_is_shadow_independent(const bNode& node)
  {
    if (!node.is_type("ShaderNodeGLSLFunction"_ustr)) {
      return true;
    }
    const auto parsed = nodes::node_shader_glsl_function_cc::parse_glsl_for_node(node);
    return parsed.ok && parsed.analysis != nullptr && parsed.analysis->shadow_independent;
  }

  bool node_shader_glsl_function_code_source_ensure(Main& bmain,
                                                    bNode& node,
                                                    bool& r_changed,
                                                    std::string& r_error)
  {
    static constexpr char default_source[] =
      "/* @glsl_meta v1\n"
      "color: label=\"Color\" default=vec4(1.0) subtype=color\n"
      "*/\n"
      "vec4 glsl_function(vec4 color)\n"
      "{\n"
      "  return color;\n"
      "}\n";

    r_changed = false;
    NodeShaderGLSLFunction* storage = static_cast<NodeShaderGLSLFunction*>(node.storage);
    if (storage == nullptr || storage->source_mode != SHD_GLSL_FUNCTION_SOURCE_INTERNAL)
    {
      r_error.clear();
      return true;
    }

    Text* text = reinterpret_cast<Text*>(node.id);
    if (text == nullptr)
    {
      text = BKE_text_add(&bmain, "GLSL Function.glsl");
      node.id = &text->id;
      id_us_plus(&text->id);
      r_changed = true;
    }

    if (storage->edit_source != nullptr)
    {
      if (!ID_IS_EDITABLE(&text->id))
      {
        r_error = "The GLSL Text data-block is not editable";
        return false;
      }
      BKE_text_clear(text);
      BKE_text_write(text, storage->edit_source, int(strlen(storage->edit_source)));
      MEM_SAFE_DELETE(storage->edit_source);
      storage->edit_source_session_uid = 0;
      storage->edit_source_hash = 0;
      storage->parse_status = SHD_GLSL_FUNCTION_PARSE_DIRTY;
      storage->signature_hash = 0;
      node_shader_glsl_function_tag_text_users_dirty(bmain, node);
      r_changed = true;
      r_error.clear();
      return true;
    }

    size_t source_len = 0;
    char* source = txt_to_buf(text, &source_len);
    BLI_SCOPED_DEFER([&]() { MEM_delete(source); });
    if (source_len != 0)
    {
      r_error.clear();
      return true;
    }
    if (!ID_IS_EDITABLE(&text->id))
    {
      r_error.clear();
      return true;
    }

    BKE_text_write(text, default_source, int(sizeof(default_source) - 1));
    storage->parse_status = SHD_GLSL_FUNCTION_PARSE_DIRTY;
    storage->signature_hash = 0;
    node_shader_glsl_function_tag_text_users_dirty(bmain, node);
    r_changed = true;
    r_error.clear();
    return true;
  }

  bool node_shader_glsl_function_edit_source_get(const bNode& node,
                                                 std::string& r_source,
                                                 std::string& r_error)
  {
    const NodeShaderGLSLFunction* storage = static_cast<const NodeShaderGLSLFunction*>(
      node.storage);
    if (storage != nullptr && storage->edit_source != nullptr)
    {
      r_source = storage->edit_source;
      r_error.clear();
      return true;
    }
    return node_shader_glsl_function_source_get(node, r_source, r_error);
  }

  void node_shader_glsl_function_edit_source_set(bNode& node, const char* source)
  {
    NodeShaderGLSLFunction* storage = static_cast<NodeShaderGLSLFunction*>(node.storage);
    if (storage == nullptr || source == nullptr ||
        storage->source_mode != SHD_GLSL_FUNCTION_SOURCE_INTERNAL || node.id == nullptr)
    {
      return;
    }

    std::string current_source;
    std::string error;
    if (!node_shader_glsl_function_edit_source_get(node, current_source, error) ||
        current_source == source || !ID_IS_EDITABLE(node.id))
    {
      return;
    }

    Text& text = *reinterpret_cast<Text*>(node.id);
    BKE_text_clear(&text);
    BKE_text_write(&text, source, int(strlen(source)));
    MEM_SAFE_DELETE(storage->edit_source);
    storage->edit_source_session_uid = 0;
    storage->edit_source_hash = 0;
    storage->parse_status = SHD_GLSL_FUNCTION_PARSE_DIRTY;
    storage->signature_hash = 0;
  }

  struct GLSLTextUser
  {
    ID* owner_id;
    bNodeTree* tree;
    bNode* node;
  };

  static Vector<GLSLTextUser> node_shader_glsl_function_text_users(Main& bmain,
                                                                   const bNode& node)
  {
    Vector<GLSLTextUser> users;
    if (node.id == nullptr)
    {
      return users;
    }

    FOREACH_NODETREE_BEGIN (&bmain, user_tree, owner_id)
    {
      for (bNode& user_node : user_tree->nodes)
      {
        if (user_node.type_legacy == SH_NODE_GLSL_FUNCTION && user_node.storage != nullptr &&
            user_node.id == node.id)
        {
          users.append({owner_id, user_tree, &user_node});
        }
      }
    }
    FOREACH_NODETREE_END;
    return users;
  }

  void node_shader_glsl_function_tag_text_users_dirty(Main& bmain, const bNode& node)
  {
    for (const GLSLTextUser& user : node_shader_glsl_function_text_users(bmain, node))
    {
      NodeShaderGLSLFunction& user_storage =
        *static_cast<NodeShaderGLSLFunction*>(user.node->storage);
      user_storage.parse_status = SHD_GLSL_FUNCTION_PARSE_DIRTY;
      user_storage.signature_hash = 0;
    }
  }

  bool node_shader_glsl_function_refresh_text_users(Main& bmain,
                                                     bNodeTree& ntree,
                                                     bNode& node,
                                                     std::string& r_error)
  {
    namespace file_ns = nodes::node_shader_glsl_function_cc;
    NodeShaderGLSLFunction* storage = static_cast<NodeShaderGLSLFunction*>(node.storage);
    if (storage == nullptr)
    {
      r_error = "Invalid GLSL Function node storage";
      return false;
    }

    std::string source;
    if (!node_shader_glsl_function_source_get(node, source, r_error))
    {
      return false;
    }

    Vector<GLSLTextUser> users;
    if (storage->source_mode == SHD_GLSL_FUNCTION_SOURCE_INTERNAL && node.id != nullptr)
    {
      users = node_shader_glsl_function_text_users(bmain, node);
    }
    if (users.is_empty())
    {
      users.append({&ntree.id, &ntree, &node});
    }

    std::string current_error;
    Set<bNodeTree*> changed_trees;
    for (const GLSLTextUser& user : users)
    {
      NodeShaderGLSLFunction& user_storage =
        *static_cast<NodeShaderGLSLFunction*>(user.node->storage);
      const file_ns::GLSLParseResult parse_result = file_ns::parse_glsl_source_for_node(
        *user.node, source, user_storage.function_name);
      file_ns::cache_parse_status(*user.node, parse_result);
      std::string error = parse_result.error;
      if (parse_result.ok && !file_ns::validate_glsl_candidate_with_gpu(*user.node, parse_result, error))
      {
        user_storage.parse_status = SHD_GLSL_FUNCTION_PARSE_ERROR;
        user_storage.signature_hash = 0;
      }
      if (!parse_result.ok || !error.empty())
      {
        if (user.node == &node)
        {
          current_error = error.empty() ? "GLSL Function did not parse" : std::move(error);
        }
        continue;
      }
      if (!ID_IS_EDITABLE(user.owner_id))
      {
        continue;
      }

      user_storage.parse_status = SHD_GLSL_FUNCTION_PARSE_DIRTY;
      user_storage.signature_hash = 0;
      BKE_ntree_update_tag_node_property(user.tree, user.node);
      nodes::update_node_declaration_and_sockets(*user.tree, *user.node);
      changed_trees.add(user.tree);
    }
    for (bNodeTree* changed_tree : changed_trees)
    {
      if (GS(changed_tree->id.name) == ID_NT)
      {
        changed_tree->tree_interface.tag_items_changed_generic();
      }
    }
    BKE_main_ensure_invariants(bmain);
    if (!current_error.empty())
    {
      const Text* text = node.id != nullptr ? reinterpret_cast<const Text*>(node.id) : nullptr;
      r_error = "Cannot refresh GLSL Function \"" + std::string(storage->function_name) + "\"";
      if (text != nullptr)
      {
        r_error += " from Text \"" + std::string(text->id.name + 2) + "\"";
      }
      r_error += ": " + current_error;
      return false;
    }
    r_error.clear();
    return true;
  }

  bool node_shader_glsl_function_reset_defaults(bNode& node, std::string& r_error)
  {
    namespace file_ns = nodes::node_shader_glsl_function_cc;
    if (node.type_legacy != SH_NODE_GLSL_FUNCTION)
    {
      r_error = "Active node is not a GLSL Function";
      return false;
    }

    const file_ns::GLSLParseResult parse_result = file_ns::parse_glsl_for_node(node);
    file_ns::cache_parse_status(node, parse_result);
    if (!parse_result.ok)
    {
      r_error = parse_result.error.empty() ? "GLSL Function did not parse" : parse_result.error;
      return false;
    }

    file_ns::sync_glsl_meta_defaults(node, parse_result);
    file_ns::reset_glsl_input_defaults_to_meta(node, parse_result);
    file_ns::reset_glsl_define_values_to_defaults(node, parse_result);
    r_error.clear();
    return true;
  }

  void register_node_type_sh_glsl_function()
  {
    namespace file_ns = nodes::node_shader_glsl_function_cc;

    static bke::bNodeType ntype;

    sh_node_type_base(&ntype, "ShaderNodeGLSLFunction"_ustr, SH_NODE_GLSL_FUNCTION);
    ntype.ui_name = "GLSL Function";
    ntype.ui_description =
      "Call a user-authored GLSL function from a Text datablock or external GLSL file";
    ntype.enum_name_legacy = "GLSL_FUNCTION";
    ntype.nclass = NODE_CLASS_SCRIPT;
    ntype.declare = file_ns::node_declare;
    ntype.draw_buttons = file_ns::node_layout;
    ntype.draw_buttons_ex = file_ns::node_layout_ex;
    ntype.initfunc = file_ns::node_init;
    ntype.updatefunc = file_ns::node_update;
    ntype.insert_link = file_ns::node_insert_link;
    ntype.gpu_fn = file_ns::gpu_shader_glsl_function;
    ntype.add_ui_poll = object_filter_or_npr_eevee_shader_nodes_poll;
    ntype.blend_write_storage_content = file_ns::node_storage_blend_write;
    ntype.blend_data_read_storage_content = file_ns::node_storage_blend_read;

    bke::node_type_storage(
      ntype, "NodeShaderGLSLFunction", file_ns::node_storage_free, file_ns::node_storage_copy);

    bke::node_register_type(ntype);
  }

}  // namespace blender
