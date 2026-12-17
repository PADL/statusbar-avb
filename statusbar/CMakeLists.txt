# How many streams per direction an entity may have (srp/srp_capacity.hpp): 34
# has room for 16 redundant pairs and a CRF pair (Milan v1.3 8.2). The value
# reaches every target and every program built against the package through a
# generated header, avb's own generated include root beside the source root
# (statusbar_generated_includes), installed beside the other headers.
set(STATUSBAR_MAX_ENTITY_STREAMS
    34
    CACHE STRING "Streams per direction an entity may have")
# How many AVB interfaces an entity may run (nanoavb/nanoavb_capacity.hpp): 2 is
# Milan redundancy's primary and secondary; a device with one network port
# builds with 1 and keeps no room for a second. Carried the same way.
set(STATUSBAR_MAX_AVB_INTERFACES
    2
    CACHE STRING "AVB interfaces an entity may run, 1 or 2")
set(STATUSBAR_GENERATED_INCLUDE_DIR ${PROJECT_BINARY_DIR}/generated)
configure_file(
  srp/srp_capacity_config.hpp.in
  ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/srp/srp_capacity_config.hpp
  @ONLY)
configure_file(
  nanoavb/nanoavb_capacity_config.hpp.in
  ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/nanoavb/nanoavb_capacity_config.hpp
  @ONLY)
install(
  FILES ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/srp/srp_capacity_config.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/statusbar/srp
  COMPONENT devel)
install(
  FILES
    ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/nanoavb/nanoavb_capacity_config.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/statusbar/nanoavb
  COMPONENT devel)
# The headers avb's platform choices pick (cmake/avb_platform_choices.cmake).
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/avb_platform_choices.cmake)
statusbar_avb_platform_headers(${STATUSBAR_GENERATED_INCLUDE_DIR})
install(
  FILES
    ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/avb_entity/avb_entity_gptp_source_chosen.hpp
    ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/avb_entity/avb_entity_identify_led_chosen.hpp
    ${STATUSBAR_GENERATED_INCLUDE_DIR}/statusbar/avb_entity/avb_entity_stream_margin_chosen.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/statusbar/avb_entity
  COMPONENT devel)

# Package INTERFACE library, include path and the global accumulation properties
# (statusbar_package_module_init in cmake/module.cmake).
statusbar_package_module_init()

# Helper: build a libFuzzer harness (Linux) or standalone driver (macOS) for avb
# parsers. Mirrors crypto's add_crypto_fuzzer.
function(add_avb_fuzzer source_file)
  if(NOT ENABLE_FUZZING)
    return()
  endif()
  get_filename_component(FUZZ_NAME ${source_file} NAME_WE)
  if(APPLE)
    add_executable(${FUZZ_NAME} ${source_file})
    target_link_libraries(${FUZZ_NAME} PRIVATE statusbar)
    target_compile_options(${FUZZ_NAME} PRIVATE -fsanitize=address,undefined
                                                -fno-omit-frame-pointer)
    target_link_options(${FUZZ_NAME} PRIVATE -fsanitize=address,undefined)
  else()
    add_executable(${FUZZ_NAME} ${source_file})
    target_link_libraries(${FUZZ_NAME} PRIVATE statusbar)
    target_compile_options(
      ${FUZZ_NAME} PRIVATE -fsanitize=fuzzer,address,undefined
                           -fno-omit-frame-pointer)
    target_link_options(
      ${FUZZ_NAME} PRIVATE -fsanitize=fuzzer,address,undefined
      ${FUZZER_EXTRA_LINK_OPTIONS})
  endif()
endfunction()

# Module subdirectories — dependency order.
add_subdirectory(srp)
add_subdirectory(avtp)
add_subdirectory(gptp)
add_subdirectory(atdecc)
add_subdirectory(avtp_crypto)
add_subdirectory(nanoavb)
add_subdirectory(ptpclient)
add_subdirectory(avb_entity)
add_subdirectory(atdecc_tools)
add_subdirectory(avtp_tools)

# Networking and measurement modules. udptun and stun come before owlm (owlm
# links both). tools/ is last — its executables link the package `statusbar`
# umbrella.
add_subdirectory(udptun)
add_subdirectory(stun)
add_subdirectory(owlm)
add_subdirectory(netdump)
add_subdirectory(tools)

# Populate the package INTERFACE library — skipped under the outer aggregate
# build, which populates a single shared `statusbar` itself.
if(NOT STATUSBAR_AGGREGATE_BUILD)
  target_link_libraries(
    statusbar
    INTERFACE statusbar-srp
              statusbar-avtp
              statusbar-gptp
              statusbar-atdecc
              statusbar-avtp_crypto
              statusbar-nanoavb
              statusbar-ptpclient
              statusbar-avb_entity
              statusbar-atdecc_tools
              statusbar-avtp_tools
              statusbar-udptun
              statusbar-stun
              statusbar-owlm
              statusbar-netdump
              statusbar::args
              statusbar::audio
              statusbar::benchmark
              statusbar::bpf
              statusbar::buffer
              statusbar::colbin
              statusbar::config
              statusbar::container
              statusbar::crypto
              statusbar::csv
              statusbar::dsp
              statusbar::engine
              statusbar::ieee
              statusbar::ip
              statusbar::itc
              statusbar::ltc
              statusbar::midi
              statusbar::net
              statusbar::osc
              statusbar::pcap
              statusbar::realtime
              statusbar::sm
              statusbar::stats
              statusbar::status
              statusbar::test
              statusbar::toml
              statusbar::tsn
              statusbar::tui)
endif()

# Standalone per-package test binary (statusbar_package_test_binary in
# cmake/module.cmake); the outer aggregate build builds one combined
# statusbar_test from every aggregated package instead.
statusbar_package_test_binary()
