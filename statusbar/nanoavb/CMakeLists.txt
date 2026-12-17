# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT

statusbar_add_module(
  NAME
  nanoavb
  SOURCES
  nanoavb_base.cpp
  nanoavb_acmp.cpp
  nanoavb_aem_blob_writer.cpp
  nanoavb_aem_fingerprint.cpp
  nanoavb_aem_model_store.cpp
  nanoavb_aem_symbols.cpp
  nanoavb_acmp_listener_sm.cpp
  nanoavb_acmp_talker_sm.cpp
  nanoavb_adp.cpp
  nanoavb_milan_acmp.cpp
  nanoavb_aem_entity_model.cpp
  nanoavb_entity.cpp
  nanoavb_entity_model.cpp
  nanoavb_gptp_sm.cpp
  nanoavb_msrp_talker_sm.cpp
  nanoavb_mvrp_sm.cpp
  nanoavb_srp.cpp
  nanoavb_srp_port.cpp
  nanoavb_supervisor_sm.cpp
  nanoavb_components.cpp
  nanoavb_controller.cpp
  nanoavb_local_port.cpp
  DEPS
  statusbar::atdecc
  statusbar::avtp
  statusbar::buffer
  statusbar::crypto
  statusbar::container
  statusbar::gptp
  statusbar::ieee
  statusbar::net
  statusbar::safe_arith
  statusbar::sm
  statusbar::srp
  statusbar::status
  statusbar::itc
  statusbar::tsn
  TESTS
  nanoavb_acmp_test.cpp
  nanoavb_adp_test.cpp
  nanoavb_milan_acmp_test.cpp
  nanoavb_model_table_test.cpp
  nanoavb_aem_handler_room_test.cpp
  nanoavb_aem_model_bounds_test.cpp
  nanoavb_aem_blob_writer_test.cpp
  nanoavb_aem_fingerprint_test.cpp
  nanoavb_aem_model_store_test.cpp
  nanoavb_aem_symbols_test.cpp
  nanoavb_audio_map_test.cpp
  nanoavb_aem_entity_model_test.cpp
  nanoavb_base_test.cpp
  nanoavb_components_test.cpp
  nanoavb_dynamic_audio_maps_test.cpp
  nanoavb_entity_model_test.cpp
  nanoavb_entity_test.cpp
  nanoavb_gptp_sm_test.cpp
  nanoavb_msrp_sm_test.cpp
  nanoavb_sm_test.cpp
  nanoavb_srp_test.cpp
  nanoavb_srp_port_test.cpp
  nanoavb_controller_test.cpp
  nanoavb_integration_test.cpp
  nanoavb_local_port_test.cpp
  FUNCTIONAL_TESTS
  nanoavb_components_functional_test.cpp)

add_avb_fuzzer(${CMAKE_CURRENT_LIST_DIR}/nanoavb_audio_mappings_fuzzer.cpp)
add_avb_fuzzer(${CMAKE_CURRENT_LIST_DIR}/nanoavb_aem_fuzzer.cpp)
add_avb_fuzzer(${CMAKE_CURRENT_LIST_DIR}/nanoavb_local_port_fuzzer.cpp)

add_executable(nanoavb_example nanoavb_example.cpp)
target_link_libraries(nanoavb_example PRIVATE statusbar)
set_target_properties(nanoavb_example PROPERTIES OUTPUT_NAME statusbar-nanoavb)
# Starts the program and stops it, with no network.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(
  NAME statusbar/avb/nanoavb_example_start_and_stop
  COMMAND
    ${Python3_EXECUTABLE}
    ${PROJECT_SOURCE_DIR}/scripts/nanoavb/start_and_stop.py
    $<TARGET_FILE:nanoavb_example>)
set_tests_properties(statusbar/avb/nanoavb_example_start_and_stop
                     PROPERTIES LABELS functional TIMEOUT 200)

add_executable(nanoavb_supervisor_sm_tool nanoavb_supervisor_sm_tool.cpp)
# Register for the docs-sm target (statusbar_register_sm_doc in
# cmake/module.cmake); the docs directory is package-relative.
statusbar_register_sm_doc(nanoavb_supervisor_sm_tool
                          ${PROJECT_SOURCE_DIR}/docs/sm/nanoavb)
target_link_libraries(nanoavb_supervisor_sm_tool PRIVATE statusbar)
set_target_properties(nanoavb_supervisor_sm_tool
                      PROPERTIES OUTPUT_NAME statusbar-nanoavb-sm)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS nanoavb_example
                                    nanoavb_supervisor_sm_tool)
