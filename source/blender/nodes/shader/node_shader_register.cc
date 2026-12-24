/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup nodes
 */

#include "NOD_register.hh"
#include "NOD_npr_line.hh"

#include "node_shader_register.hh"

namespace blender {

void register_shader_nodes()
{
  register_node_tree_type_sh();
  register_node_tree_type_eevee_filter_graph();
  nodes::register_npr_line_nodes();

  register_node_type_sh_group();

  register_node_type_sh_add_shader();
  register_node_type_sh_ambient_occlusion();
  register_node_type_sh_attribute();
  register_node_type_sh_background();
  register_node_type_sh_bevel();
  register_node_type_sh_blackbody();
  register_node_type_sh_brightcontrast();
  register_node_type_sh_bsdf_diffuse();
  register_node_type_sh_bsdf_glass();
  register_node_type_sh_bsdf_glossy();
  register_node_type_sh_bsdf_hair_principled();
  register_node_type_sh_bsdf_hair();
  register_node_type_sh_bsdf_metallic();
  register_node_type_sh_bsdf_principled();
  register_node_type_sh_principled_npr();
  register_node_type_sh_npr_surface_diffusion();
  register_node_type_sh_npr_rim();
  register_node_type_sh_custom_npr_surface();
  register_node_type_sh_bsdf_ray_portal();
  register_node_type_sh_bsdf_refraction();
  register_node_type_sh_bsdf_toon();
  register_node_type_sh_bsdf_translucent();
  register_node_type_sh_bsdf_transparent();
  register_node_type_sh_bsdf_sheen();
  register_node_type_sh_bump();
  register_node_type_sh_camera();
  register_node_type_sh_clamp();
  register_node_type_sh_combcolor();
  register_node_type_sh_combxyz();
  register_node_type_sh_curve_float();
  register_node_type_sh_curve_rgb();
  register_node_type_sh_curve_vec();
  register_node_type_sh_curvature();
  register_node_type_sh_displacement();
  register_node_type_sh_eevee_light_shader_info();
  register_node_type_sh_eevee_light_shader_output();
  register_node_type_sh_eevee_specular();
  register_node_type_sh_emission();
  register_node_type_sh_fresnel();
  register_node_type_sh_foreach_light();
  register_node_type_sh_filter_graph_input();
  register_node_type_sh_filter_object_mask();
  register_node_type_sh_filter_object_info();
  register_node_type_sh_gamma();
  register_node_type_sh_geometry();
  register_node_type_sh_glsl_function();
  register_node_type_sh_image_to_closure();
  register_node_type_sh_hair_info();
  register_node_type_sh_holdout();
  register_node_type_sh_hue_sat();
  register_node_type_sh_input_aov();
  register_node_type_sh_invert();
  register_node_type_sh_layer_weight();
  register_node_type_sh_npr_light_info();
  register_node_type_sh_light_accumulation();
  register_node_type_sh_light_evaluation();
  register_node_type_sh_light_falloff();
  register_node_type_sh_light_info();
  register_node_type_sh_light_iter_internal_input();
  register_node_type_sh_light_iter_internal_output();
  register_node_type_sh_light_path();
  register_node_type_sh_map_range();
  register_node_type_sh_mapping();
  register_node_type_sh_math();
  register_node_type_sh_mix_rgb();
  register_node_type_sh_mix_shader();
  register_node_type_sh_mix();
  register_node_type_sh_normal_map();
  register_node_type_sh_numeric();
  register_node_type_sh_normal();
  register_node_type_sh_npr_image_sample();
  register_node_type_sh_npr_input();
  register_node_type_sh_npr_output();
  register_node_types_npr_capture();
  register_node_type_sh_npr_screen_displace();
  register_node_type_sh_npr_refraction();
  register_node_type_sh_outline_control();
  register_node_type_sh_tessellation_control();
  register_node_type_sh_output_filter();
  register_node_type_sh_portal_in();
  register_node_type_sh_portal_out();
  register_node_type_sh_render_texture();
  register_node_type_sh_render_info();
  register_node_type_sh_draw_info();
  register_node_type_sh_stencil_value();
  register_node_type_sh_world_environment();
  register_node_type_sh_light_probe_color();
  register_node_type_sh_planar_probe();
  register_node_type_sh_world_to_tangent();
  register_node_type_sh_basis_transform();
  register_node_type_sh_sdf_primitive();
  register_node_type_sh_sdf_op();
  register_node_type_sh_sdf_vector_op();
  register_node_type_sh_shader_info();
  register_node_type_sh_screenspace_info();
  register_node_type_sh_scene_color();
  register_node_type_sh_decal_info();
  register_node_type_sh_object_info();
  register_node_type_sh_object_transform();
  register_node_type_sh_output_outline_shell();
  register_node_type_sh_output_ray_surface();
  register_node_type_sh_output_aov();
  register_node_type_sh_output_gbuffer();
  register_node_type_sh_output_light();
  register_node_type_sh_output_linestyle();
  register_node_type_sh_output_material();
  register_node_type_sh_output_world();
  register_node_type_sh_parallax();
  register_node_type_sh_particle_info();
  register_node_type_sh_point_info();
  register_node_type_sh_radial_tiling();
  register_node_type_sh_raycast();
  register_node_type_sh_rgb();
  register_node_type_sh_rgbtobw();
  register_node_type_sh_screen_derivative();
  register_node_type_sh_script();
  register_node_type_sh_script_expression();
  register_node_type_sh_sepcolor();
  register_node_type_sh_set_alpha();
  register_node_type_sh_sepxyz();
  register_node_type_sh_shadertorgb();
  register_node_type_sh_shadow_raycast();
  register_node_type_sh_squeeze();
  register_node_type_sh_subsurface_scattering();
  register_node_type_sh_tangent();
  register_node_type_sh_twirl();
  register_node_type_sh_water_ripples();
  register_node_type_sh_tex_brick();
  register_node_type_sh_tex_checker();
  register_node_type_sh_tex_coord();
  register_node_type_sh_tex_environment();
  register_node_type_sh_tex_gabor();
  register_node_type_sh_tex_gradient();
  register_node_type_sh_tex_hexagon();
  register_node_type_sh_tex_ies();
  register_node_type_sh_tex_image();
  register_node_type_sh_tex_magic();
  register_node_type_sh_tex_noise();
  register_node_type_sh_tex_sky();
  register_node_type_sh_tex_voronoi();
  register_node_type_sh_tex_wave();
  register_node_type_sh_tex_white_noise();
  register_node_type_sh_uvalongstroke();
  register_node_type_sh_uvmap();
  register_node_type_sh_valtorgb();
  register_node_type_sh_oklab_color_ramp();
  register_node_type_sh_value();
  register_node_type_sh_vect_math();
  register_node_type_sh_vect_transform();
  register_node_type_sh_vector_displacement();
  register_node_type_sh_vector_rotate();
  register_node_type_sh_vertex_color();
  register_node_type_sh_volume_absorption();
  register_node_type_sh_volume_info();
  register_node_type_sh_volume_principled();
  register_node_type_sh_volume_scatter();
  register_node_type_sh_volume_coefficients();
  register_node_type_sh_wavelength();
  register_node_type_sh_wireframe();

  register_node_type_eevee_filter_graph_images();
  register_node_type_eevee_filter_graph_dimensions();
  register_node_type_eevee_filter_graph_scene_color();
  register_node_type_eevee_filter_graph_aov_input();
  register_node_type_eevee_filter_graph_filter_material();
  register_node_type_eevee_filter_graph_stage_output();
  register_node_type_eevee_filter_graph_aov_output();
}

}  // namespace blender
