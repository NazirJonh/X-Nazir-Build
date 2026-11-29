# SPDX-FileCopyrightText: 2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

set(INC
  ../..

  ../asset
  ../include
  ../mesh
  ../uvedit
  ../../blenlib
  ../../makesrna
  ../../../../intern/eigen
  # RNA_prototypes.hh
  ${CMAKE_BINARY_DIR}/source/blender/makesrna
)

set(INC_SYS
)

set(SRC
  brush_asset_ops.cc
  paint_clone.cc
  paint_clone_2d.cc
  paint_clone_cursor.cc
  paint_clone_mesh_source.cc
  paint_clone_source.cc
  paint_clone_stroke.cc
  paint_control_points.cc
  paint_cursor.cc
  paint_cursor_preview.cc
  paint_curve.cc
  paint_curve_convert.cc
  paint_curve_geometry.cc
  paint_image_curve_patch.cc
  paint_image_curve_patch_anchor.cc
  paint_image_curve_patch_apply.cc
  paint_image_curve_patch_raster.cc
  paint_image_curve_patch_edit.cc
  paint_curve_patch_apply.cc
  paint_curve_patch_edit.cc
  paint_curve_patch_actions.cc
  paint_curve_patch_document.cc
  paint_curve_patch_editor.cc
  paint_curve_patch_edit_keymap.cc
  paint_curve_patch_edit_sync.cc
  paint_curve_patch_edit_undo.cc
  paint_curve_patch_effect_color.cc
  paint_curve_patch_effect_image.cc
  paint_curve_patch_effect_mask.cc
  paint_curve_patch_effect_relief.cc
  paint_curve_patch_bend.cc
  paint_curve_patch_layer.cc
  paint_curve_patch_layer_object_restamp.cc
  paint_curve_patch_layer_object_source.cc
  paint_curve_patch_layer_object_writeback.cc
  paint_curve_patch_live.cc
  paint_curve_patch_params.cc
  paint_curve_patch_sampler.cc
  paint_curve_patch_session.cc
  paint_curve_patch_space_convert.cc
  paint_curve_patch_targets.cc
  paint_curve_topology.cc
  paint_curve_draw.cc
  paint_curve_slide.cc
  paint_curve_sync.cc
  paint_curve_undo.cc
  paint_gradient_core.cc
  paint_gradient_curve.cc
  paint_gradient_gizmo.cc
  paint_gradient_tool_ops.cc
  paint_layers_gradient.cc
  paint_layers_gradient_gizmo.cc
  paint_layers_sync.cc
  paint_ops.cc
  paint_scene_light.cc
  shapes/paint_bezier_input.cc
  shapes/paint_shape_blend.cc
  shapes/paint_shape_create.cc
  shapes/paint_shape_edit.cc
  shapes/paint_shape_geom.cc
  shapes/paint_shape_op_props.cc
  shapes/paint_shape_pattern.cc
  shapes/paint_shape_raster.cc
  shapes/paint_shape_shade.cc
  shapes/paint_shape_space.cc
  shapes/paint_shape_texture.cc
  shapes/paint_shape_uv_trace.cc
  paint_texture_ops.cc
  shapes/paint_vector_document.cc
  shapes/paint_vector_editor.cc
  paint_sample_color.cc
  paint_session_confirm.cc
  paint_stroke.cc
  paint_stroke_roll.cc
  paint_utils.cc
  paint_view_pass.cc
  palette.cc
  sculpt_uv.cc

  curves/sculpt_add.cc
  curves/sculpt_brush.cc
  curves/sculpt_comb.cc
  curves/sculpt_delete.cc
  curves/sculpt_density.cc
  curves/sculpt_grow_shrink.cc
  curves/sculpt_hover_preview.cc
  curves/sculpt_influence_viz.cc
  curves/sculpt_multi_object.cc
  curves/sculpt_ops.cc
  curves/sculpt_pinch.cc
  curves/sculpt_puff.cc
  curves/sculpt_selection.cc
  curves/sculpt_selection_paint.cc
  curves/sculpt_slide.cc
  curves/sculpt_smooth.cc
  curves/sculpt_snake_hook.cc

  grease_pencil/draw_ops.cc
  grease_pencil/erase.cc
  grease_pencil/fill.cc
  grease_pencil/interpolate.cc
  grease_pencil/paint.cc
  grease_pencil/paint_common.cc
  grease_pencil/paint_cursor.cc
  grease_pencil/sculpt_clone.cc
  grease_pencil/sculpt_grab.cc
  grease_pencil/sculpt_pinch.cc
  grease_pencil/sculpt_push.cc
  grease_pencil/sculpt_randomize.cc
  grease_pencil/sculpt_smooth.cc
  grease_pencil/sculpt_strength.cc
  grease_pencil/sculpt_thickness.cc
  grease_pencil/sculpt_twist.cc
  grease_pencil/tint.cc
  grease_pencil/trace.cc
  grease_pencil/trace_util.cc
  grease_pencil/vertex_average.cc
  grease_pencil/vertex_blur.cc
  grease_pencil/vertex_paint.cc
  grease_pencil/vertex_replace.cc
  grease_pencil/vertex_smear.cc
  grease_pencil/weight_average.cc
  grease_pencil/weight_blur.cc
  grease_pencil/weight_draw.cc
  grease_pencil/weight_smear.cc

  mesh/interface_template_sculpt_layer_tree.cc
  mesh/paint_canvas.cc
  mesh/paint_cursor.cc
  selection/paint_face_selection_mask.cc
  mesh/paint_hide.cc
  mesh/paint_image.cc
  mesh/paint_image_2d.cc
  mesh/paint_image_2d_mask_coverage.cc
  mesh/paint_image_fill_faces.cc
  mesh/paint_image_mask_filters.cc
  mesh/paint_image_normal_to_mask.cc
  mesh/paint_image_paint_mask_island.cc
  mesh/paint_image_uv_geom.cc
  mesh/paint_image_uv_symmetry.cc
  selection/paint_image_select_mask.cc
  selection/paint_image_select_gesture.cc
  selection/paint_image_select_curve.cc
  selection/paint_image_select_delete.cc
  selection/paint_image_select_island_preview.cc
  mesh/paint_image_shape_symmetry.cc
  mesh/paint_image_shape_composite.cc
  mesh/paint_image_shape_ops.cc
  mesh/paint_image_shape_vector.cc
  mesh/paint_image_shape_gizmo.cc
  projection/projection_gizmo.cc
  projection/projection_gizmo_axes.cc
  projection/projection_gizmo_intern.hh
  projection/projection_gizmo_planar.cc
  projection/projection_gizmo_volume.cc
  projection/projection_ops.cc
  projection/projection_ops.hh
  projection/projection_place_op.cc
  projection/projection_target.cc
  projection/projection_target.hh
  decal/decal_ops.cc
  decal/decal_target.cc
  decal/decal_target.hh
  uv_mapping/paint_layer_mapping_gizmo.cc
  uv_mapping/paint_layer_mapping_gizmo_3d.cc
  uv_mapping/paint_layer_mapping_ops.cc
  uv_mapping/paint_layer_mapping_pick_3d.cc
  uv_mapping/uv_mapping_math.cc
  uv_mapping/uv_mapping_target.cc
  selection/paint_image_select_fragment.cc
  selection/paint_image_select_source.cc
  selection/paint_image_select_region.cc
  selection/paint_image_select_wand.cc
  selection/paint_image_select_quick.cc
  selection/paint_image_select_floating.cc
  selection/paint_image_select_move.cc
  selection/paint_image_select_transform.cc
  selection/paint_image_select_gradient.cc
  selection/paint_image_select_warp.cc
  selection/paint_image_select_gizmo.cc
  selection/paint_image_select_view3d.cc
  selection/paint_image_select_view3d_fragments.cc
  selection/paint_image_select_view3d_gesture.cc
  selection/paint_image_select_view3d_surface_overlay.cc
  selection/paint_image_select_transform_view3d_draw.cc
  selection/paint_image_select_transform_view3d_drag.cc
  selection/paint_image_select_transform_view3d_intern.hh
  selection/paint_image_select_view3d.hh
  selection/paint_image_select_move_view3d.cc
  selection/paint_image_select_paste_layer.cc
  selection/paint_image_select_paste_layer.hh
  selection/paint_image_select_transform_view3d.cc
  selection/paint_image_select_transform_view3d_decal.cc
  selection/paint_image_select_surface_decal.cc
  selection/paint_image_select_surface_decal.hh
  selection/paint_image_select_preview_view3d.cc
  selection/paint_image_select_preview_view3d.hh
  selection/paint_image_select_preview_view3d_intern.hh
  selection/paint_image_select_editor_decal.cc
  selection/paint_image_select_editor_decal.hh
  selection/paint_image_select_decal_log.hh
  selection/paint_image_select_mode_switch.cc
  selection/paint_image_select_warp_view3d.cc
  mesh/paint_image_canvas_symmetry.cc
  mesh/paint_image_symmetry_line.cc
  mesh/paint_image_2d_curve_mask.cc
  mesh/paint_area_plane_2d.cc
  mesh/paint_image_ops_paint.cc
  mesh/paint_image_proj.cc
  mesh/paint_material_attribute.cc
  mesh/paint_material_correction_cache.cc
  mesh/paint_material_source.cc
  mesh/paint_mask.cc
  mesh/paint_mask_coverage_cache.cc
  mesh/paint_vertex.cc
  mesh/paint_vertex_color_ops.cc
  mesh/paint_vertex_weight_ops.cc
  mesh/paint_vertex_weight_utils.cc
  mesh/paint_weight.cc
  mesh/sculpt.cc
  mesh/sculpt_asset_drop.cc
  mesh/sculpt_automasking.cc
  mesh/sculpt_boundary.cc
  mesh/sculpt_cloth.cc
  mesh/sculpt_color_gradient.cc
  mesh/sculpt_cursor.cc
  mesh/sculpt_detail.cc
  mesh/sculpt_dyntopo.cc
  mesh/sculpt_expand.cc
  mesh/sculpt_expand_multi.cc
  mesh/sculpt_face_set.cc
  mesh/sculpt_filter_color.cc
  mesh/sculpt_filter_mask.cc
  mesh/sculpt_filter_mesh.cc
  mesh/sculpt_flood_fill.cc
  mesh/sculpt_geodesic.cc
  mesh/sculpt_gesture.cc
  mesh/sculpt_history.cc
  mesh/sculpt_hide.cc
  mesh/sculpt_layer_mask_edit.cc
  mesh/sculpt_layer_mirror.cc
  mesh/sculpt_layer_mirror_map.cc
  mesh/sculpt_layers.cc
  mesh/sculpt_mask_extract.cc
  mesh/sculpt_mask_init.cc
  mesh/sculpt_multi_object.cc
  mesh/sculpt_ops.cc
  mesh/sculpt_paint_color.cc
  mesh/sculpt_paint_image.cc
  mesh/sculpt_paint_material.cc
  mesh/sculpt_paint_shape.cc
  mesh/sculpt_paint_shape_attr.cc
  mesh/sculpt_paint_shape_ops.cc
  mesh/sculpt_paint_shape_pixels.cc
  mesh/sculpt_paint_shape_sample.cc
  mesh/paint_shape_session_confirm.cc
  mesh/paint_shape_vector_3d.cc
  mesh/paint_shape_gizmo.cc
  mesh/paint_shape_texture_preview.cc
  mesh/paint_shape_gizmo_view3d.cc
  mesh/paint_shape_image_3d.cc
  mesh/sculpt_pose.cc
  mesh/sculpt_project.cc
  mesh/sculpt_smooth.cc
  mesh/sculpt_transform.cc
  mesh/sculpt_trim.cc
  mesh/sculpt_vdm_insert_mesh.cc
  mesh/sculpt_undo.cc

  paint_clone.hh
  paint_clone_2d.hh
  paint_clone_cursor.hh
  paint_clone_mesh_source.hh
  paint_clone_source.hh
  paint_clone_stroke.hh
  paint_cursor.hh
  paint_curve_geometry.hh
  paint_curve_intern.hh
  paint_curve_ops.hh
  paint_curve_screen.hh
  paint_curve_patch_apply.hh
  paint_curve_patch_actions.hh
  paint_curve_patch_document.hh
  paint_curve_patch_editor.hh
  paint_curve_patch_host.hh
  paint_curve_patch_edit_intern.hh
  paint_curve_patch_effect.hh
  paint_curve_patch_effect_common.hh
  paint_curve_patch_live.hh
  paint_curve_patch_profile.hh
  paint_curve_patch_sampler.hh
  paint_curve_patch_session.hh
  paint_curve_patch_targets.hh
  paint_intern.hh
  paint_gradient_core.hh
  paint_gradient_curve.hh
  paint_gradient_gizmo.hh
  paint_image_curve_patch.hh
  paint_image_curve_patch_anchor.hh
  paint_image_stroke_hook.hh
  paint_image_curve_patch_raster.hh
  paint_image_curve_patch_edit.hh

  shapes/paint_bezier_input.hh
  shapes/paint_shape.hh
  shapes/paint_shape_create.hh
  shapes/paint_shape_edit.hh
  shapes/paint_shape_op_props.hh
  shapes/paint_shape_pattern.hh
  shapes/paint_shape_render.hh
  shapes/paint_shape_space.hh
  shapes/paint_shape_texture.hh
  shapes/paint_shape_uv_trace.hh
  shapes/paint_shape_target.hh
  shapes/paint_vector_document.hh
  shapes/paint_vector_editor.hh
  paint_session_confirm.hh

  curves/sculpt_intern.hh
  curves/sculpt_multi_object.hh

  grease_pencil/grease_pencil_intern.hh
  grease_pencil/trace_util.hh
  grease_pencil/weight_paint.hh

  mesh/mesh_brush_common.hh
  selection/paint_face_selection_mask.hh
  mesh/paint_dab_timing.hh
  mesh/paint_hide.hh
  mesh/paint_material_attribute.hh
  mesh/paint_material_blend.hh
  mesh/paint_material_correction_cache.hh
  mesh/paint_material_source.hh
  mesh/paint_material_stroke_accum.hh
  mesh/paint_image_shape_composite.hh
  mesh/paint_image_uv_geom.hh
  mesh/paint_image_uv_symmetry.hh
  mesh/paint_image_2d_mask_coverage.hh
  mesh/paint_identity_hash.hh
  mesh/paint_mask.hh
  mesh/paint_mask_coverage_cache.hh
  mesh/paint_vertex_channel_mask.hh
  mesh/sculpt_automask.hh
  mesh/sculpt_boundary.hh
  mesh/sculpt_cloth.hh
  mesh/sculpt_color.hh
  mesh/sculpt_dyntopo.hh
  mesh/sculpt_expand.hh
  mesh/sculpt_expand_multi.hh
  mesh/sculpt_face_set.hh
  mesh/sculpt_filter.hh
  mesh/sculpt_flood_fill.hh
  mesh/sculpt_geodesic.hh
  mesh/sculpt_gesture.hh
  mesh/sculpt_hide.hh
  mesh/sculpt_intern.hh
  mesh/sculpt_islands.hh
  mesh/sculpt_layer_mirror.hh
  mesh/sculpt_layer_mirror_map.hh
  mesh/sculpt_multi_object.hh
  mesh/sculpt_paint_material.hh
  mesh/sculpt_paint_shape.hh
  mesh/sculpt_paint_shape_intern.hh
  mesh/paint_shape_vector_3d.hh
  mesh/paint_shape_gizmo.hh
  mesh/paint_shape_texture_preview.hh
  mesh/sculpt_pose.hh
  mesh/sculpt_smooth.hh
  mesh/sculpt_undo.hh
  mesh/sculpt_undo_history.cc
  mesh/sculpt_undo_intern.hh
  mesh/vw_paint_intern.hh

  mesh/brushes/bmesh_topology_rake.cc
  mesh/brushes/clay.cc
  mesh/brushes/clay_strips.cc
  mesh/brushes/clay_thumb.cc
  mesh/brushes/clone_stamp.cc
  mesh/brushes/crease.cc
  mesh/brushes/draw.cc
  mesh/brushes/draw_face_sets.cc
  mesh/brushes/draw_sharp.cc
  mesh/brushes/draw_vector_displacement.cc
  mesh/brushes/elastic_deform.cc
  mesh/brushes/enhance_details.cc
  mesh/brushes/grab.cc
  mesh/brushes/inflate.cc
  mesh/brushes/layer.cc
  mesh/brushes/layer_eraser.cc
  mesh/brushes/mask.cc
  mesh/brushes/multiplane_scrape.cc
  mesh/brushes/multires_displacement_eraser.cc
  mesh/brushes/multires_displacement_smear.cc
  mesh/brushes/pinch.cc
  mesh/brushes/plane.cc
  mesh/brushes/relax.cc
  mesh/brushes/rotate.cc
  mesh/brushes/scene_project.cc
  mesh/brushes/smooth.cc
  mesh/brushes/smooth_mask.cc
  mesh/brushes/snake_hook.cc
  mesh/brushes/surface_smooth.cc
  mesh/brushes/thumb.cc
  mesh/brushes/topology_slide.cc

  mesh/brushes/brushes.hh
)

set(LIB
  PRIVATE bf::asset_system
  PRIVATE bf_editor_uvedit
  PRIVATE bf::blenkernel
  PRIVATE bf::blenfont
  PRIVATE bf::animrig
  PRIVATE bf::blenlib
  PRIVATE bf::blenloader
  PRIVATE bf::blentranslation
  PRIVATE bf::bmesh
  PRIVATE bf::depsgraph
  PRIVATE bf::dna
  PRIVATE bf::draw
  PRIVATE bf::functions
  PRIVATE bf::geometry
  PRIVATE bf::gpu
  PRIVATE bf::imbuf
  PRIVATE bf::intern::atomic
  PRIVATE bf::intern::clog
  PRIVATE bf::intern::guardedalloc
  PRIVATE bf::nodes
  PRIVATE bf::render
  PRIVATE bf::windowmanager
  PRIVATE bf::dependencies::zstd
  PRIVATE bf::dependencies::optional::potrace
  bf_editor_curves
  bf_editor_render
)

if(WITH_GTESTS)
  set(TEST_SRC
    curves/sculpt_multi_object_test.cc
    mesh/mesh_brush_common_tests.cc
    mesh/paint_gradient_core_tests.cc
    mesh/paint_mask_coverage_cache_test.cc
    paint_gradient_curve_test.cc
    mesh/paint_test.cc
    tests/paint_image_select_warp_tests.cc
    tests/paint_image_select_region_tests.cc
    tests/paint_image_select_tile_bound_tests.cc
    tests/paint_material_source_correction_test.cc
    tests/paint_image_written_bounds_test.cc
    mesh/paint_image_uv_geom_tests.cc
    mesh/paint_image_uv_symmetry_tests.cc
    mesh/sculpt_boundary_tests.cc
    mesh/sculpt_color_test.cc
    mesh/sculpt_detail_test.cc
    mesh/sculpt_expand_multi_test.cc
    mesh/sculpt_face_set_test.cc
    mesh/sculpt_layer_mask_test.cc
    mesh/sculpt_undo_test.cc
    paint_curve_geometry_test.cc
    paint_curve_patch_mask_test.cc
    paint_curve_patch_sampler_test.cc
    paint_image_curve_patch_raster_test.cc
    paint_curve_patch_session_test.cc
    tests/decal_target_test.cc
    tests/paint_control_points_test.cc
    tests/paint_shape_blend_test.cc
    tests/paint_shape_edit_test.cc
    tests/paint_shape_pattern_test.cc
    tests/paint_shape_raster_test.cc
    tests/paint_shape_shade_test.cc
    tests/paint_shape_texture_test.cc
    tests/paint_shape_uv_trace_test.cc
    tests/paint_vector_editor_test.cc
    tests/paint_curve_patch_layer_convert_test.cc
    tests/paint_curve_patch_params_revision_test.cc
    tests/paint_vector_serialize_test.cc
    tests/roll_spline_test.cc
    tests/paint_curve_point_insert_test.cc
  )
  set(TEST_INC
  )
  set(TEST_LIB
    ${LIB}
    bf_rna  # RNA_prototypes.hh
  )
  blender_add_test_suite_lib(editor_sculpt_paint "${TEST_SRC}" "${INC};${TEST_INC}" "${INC_SYS}" "${TEST_LIB}")
endif()

# If compiling with MSVC clang we need to add the `D_LIBCPP_VERSION` define
# so we don't run into TBB errors when compiling with lib.
if(WITH_TBB AND MSVC_CLANG)
  string(APPEND CMAKE_CXX_FLAGS " /D_LIBCPP_VERSION")
endif()

blender_add_lib(bf_editor_sculpt_paint "${SRC}" "${INC}" "${INC_SYS}" "${LIB}")
# RNA_prototypes.hh
add_dependencies(bf_editor_sculpt_paint bf_rna)
