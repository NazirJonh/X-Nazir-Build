# SPDX-FileCopyrightText: 2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

set(INC
  ../include
  ../../makesrna
  # RNA_prototypes.hh
  ${CMAKE_BINARY_DIR}/source/blender/makesrna
)

set(INC_SYS
)

set(SRC
  brush_layer_source_bake.cc
  paint_material_combined_effect_pass.cc
  paint_material_combined_effects.cc
  paint_material_combined_gather.cc
  paint_material_combined_mask_gpu.cc
  paint_material_combined_owned_gpu.cc
  render_internal.cc
  render_layered_channels.cc
  render_layered_convert.cc
  render_material_bake.cc
  render_material_bake_ops.cc
  render_material_bake_surface.cc
  render_opengl.cc
  render_ops.cc
  render_paint_layers_bake.cc
  render_paint_layers_freeze.cc
  paint_layers_shader_bake_backend.cc
  paint_layers_shader_bake_backend_intern.hh
  render_paint_layers_export.cc
  render_preview.cc
  render_shading.cc
  render_texture_cache.cc
  render_update.cc
  render_view.cc

  paint_material_combined_effects.hh
  paint_material_combined_owned_gpu.hh
  render_intern.hh
  render_material_bake_intern.hh
)

set(LIB
  PRIVATE bf::blenkernel
  PRIVATE bf::blenlib
  PRIVATE bf::blenloader
  PRIVATE bf::blentranslation
  PRIVATE bf::bmesh
  PRIVATE bf::depsgraph
  PRIVATE bf::dna
  PRIVATE bf::draw
  PRIVATE bf::gpu
  PRIVATE bf::imbuf
  PRIVATE bf::imbuf::movie
  PRIVATE bf::intern::atomic
  PRIVATE bf::intern::clog
  PRIVATE bf::intern::guardedalloc
  PRIVATE bf::animrig
  PRIVATE bf::nodes
  PRIVATE bf::render
  PRIVATE bf::sequencer
  PRIVATE bf::windowmanager
)

if(WITH_HEADLESS)
  add_definitions(-DWITH_HEADLESS)
else()
  list(APPEND LIB
    bf_editor_datafiles
  )
endif()


if(WITH_FREESTYLE)
  list(APPEND INC
    ../../freestyle
  )
  add_definitions(-DWITH_FREESTYLE)
endif()

if(WITH_CYCLES)
  add_definitions(-DWITH_CYCLES)
  list(APPEND INC ../../../../intern/cycles/blender)
endif()

blender_add_lib(bf_editor_render "${SRC}" "${INC}" "${INC_SYS}" "${LIB}")

# RNA_prototypes.hh
add_dependencies(bf_editor_render bf_rna)

if(WITH_GTESTS)
  set(TEST_SRC
    render_material_bake_test.cc
  )
  set(TEST_INC
  )
  set(TEST_LIB
    ${LIB}
    bf_rna  # RNA_prototypes.hh
  )
  blender_add_test_suite_lib(editor_render "${TEST_SRC}" "${INC};${TEST_INC}" "${INC_SYS}" "${TEST_LIB}")
endif()
