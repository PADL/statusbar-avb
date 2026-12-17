# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT

# Where the entity's gPTP facts come from (cmake/avb_platform_choices.cmake).
statusbar_choice_source(avb_entity_host_gptp_source avb_entity_host_gptp
                        STATUSBAR_GPTP_SOURCE)
statusbar_choice_source(avb_entity_kit_gptp_source avb_entity_kit_gptp
                        STATUSBAR_GPTP_SOURCE)
# Where it keeps what it saves across a restart.
statusbar_choice_source(avb_entity_maap_store_source avb_entity_maap_store
                        STATUSBAR_STATE_STORE)
statusbar_choice_source(avb_entity_state_store_source avb_entity_state_store
                        STATUSBAR_STATE_STORE)
# Where the host's sensor readings come from.
statusbar_choice_source(avb_entity_kit_sensors_source avb_entity_kit_sensors
                        STATUSBAR_HOST_SENSORS)

statusbar_add_module(
  NAME
  avb_entity
  SOURCES
  avb_entity_stereo_io.cpp
  avb_entity_am824_io.cpp
  avb_entity_audio_io.cpp
  avb_entity_audio_plan.cpp
  avb_entity_channel_fold.cpp
  avb_entity_channel_spread.cpp
  avb_entity_memory_map.cpp
  avb_entity_tones.cpp
  avb_entity_tone_generator.cpp
  avb_entity_tone_set.cpp
  avb_entity_input_mix.cpp
  avb_entity_am824_aaf_bridge.cpp
  avb_entity_host.cpp
  ${avb_entity_host_gptp_source}
  avb_entity_gptp_facts.cpp
  avb_entity_avb_info_mirror.cpp
  avb_entity_ptp4l_grandmaster.cpp
  avb_entity_talker_transit_times.cpp
  avb_entity_kit.cpp
  ${avb_entity_kit_gptp_source}
  ${avb_entity_maap_store_source}
  ${avb_entity_state_store_source}
  ${avb_entity_kit_sensors_source}
  avb_entity_upkeep.cpp
  avb_entity_stream_counters.cpp
  avb_entity_stream_spec.cpp
  avb_entity_listener_streams.cpp
  avb_entity_listener_vlan.cpp
  avb_entity_talker_streams.cpp
  avb_entity_talker_gate.cpp
  avb_entity_shaper.cpp
  avb_entity_udptun_bridge.cpp
  avb_entity_udptun_transport.cpp
  avb_entity_udptun_ingest_path.cpp
  avb_entity_udptun_egress_path.cpp
  DEPS
  statusbar::atdecc
  statusbar::audio
  statusbar::avtp
  statusbar::buffer
  statusbar::crypto
  statusbar::dsp
  statusbar::gptp
  statusbar::ieee
  statusbar::nanoavb
  statusbar::net
  statusbar::pcap
  statusbar::ptpclient
  statusbar::realtime
  statusbar::safe_arith
  statusbar::sm
  statusbar::stats
  statusbar::status
  statusbar::stun
  statusbar::tsn
  statusbar::udptun
  TESTS
  avb_entity_audio_mappings_file_test.cpp
  avb_entity_avb_info_mirror_test.cpp
  avb_entity_ptp4l_grandmaster_test.cpp
  avb_entity_talker_transit_times_test.cpp
  avb_entity_clock_sources_test.cpp
  avb_entity_descriptor_helpers_test.cpp
  avb_entity_entity_counters_test.cpp
  avb_entity_entity_name_file_test.cpp
  avb_entity_gptp_offset_test.cpp
  avb_entity_media_timer_test.cpp
  avb_entity_held_frames_test.cpp
  avb_entity_service_timer_test.cpp
  avb_entity_presentation_queue_test.cpp
  avb_entity_host_test.cpp
  avb_entity_identify_led_test.cpp
  avb_entity_interface_watch_test.cpp
  avb_entity_input_routes_test.cpp
  avb_entity_kit_test.cpp
  avb_entity_talker_advertises_test.cpp
  avb_entity_talker_latency_test.cpp
  avb_entity_tone_controls_test.cpp
  avb_entity_talker_gate_test.cpp
  avb_entity_start_gate_test.cpp
  avb_entity_state_carry_test.cpp
  avb_entity_state_dir_test.cpp
  avb_entity_talker_streams_test.cpp
  avb_entity_udptun_bridge_test.cpp
  avb_entity_udptun_clock_test.cpp
  avb_entity_udptun_hold_test.cpp
  avb_entity_udptun_told_tai_test.cpp
  avb_entity_user_names_file_test.cpp
  avb_entity_wake_time_test.cpp
  avb_entity_required_test.cpp
  avb_entity_stereo_io_test.cpp
  avb_entity_am824_io_test.cpp
  avb_entity_host_addresses_test.cpp
  avb_entity_audio_io_test.cpp
  avb_entity_tones_test.cpp
  avb_entity_channel_fold_test.cpp
  avb_entity_channel_spread_test.cpp
  avb_entity_memory_map_test.cpp
  avb_entity_tone_generator_test.cpp
  avb_entity_am824_aaf_bridge_test.cpp
  avb_entity_sampling_rates_file_test.cpp
  avb_entity_control_values_file_test.cpp
  avb_entity_host_sensors_test.cpp
  avb_entity_reactor_time_test.cpp
  avb_entity_save_pacer_test.cpp
  avb_entity_stream_counters_test.cpp
  avb_entity_stream_formats_file_test.cpp
  avb_entity_stream_info_test.cpp
  avb_entity_stream_spec_test.cpp
  avb_entity_stream_port_test.cpp
  avb_entity_listener_streams_test.cpp
  avb_entity_max_transit_times_file_test.cpp
  avb_entity_milan_settings_file_test.cpp
  avb_entity_listener_bindings_test.cpp
  avb_entity_listener_vlan_test.cpp
  avb_entity_crf_clock_recovery_test.cpp
  avb_entity_sequence_place_test.cpp
  avb_entity_timeline_move_test.cpp
  avb_entity_bridge_lane_test.cpp
  avb_entity_input_mix_test.cpp
  avb_entity_media_rate_test.cpp
  avb_entity_udptun_egress_test.cpp
  avb_entity_udptun_ingest_test.cpp
  avb_entity_option_range_test.cpp
  avb_entity_udptun_watch_test.cpp
  avb_entity_stream_rx_sink_test.cpp
  avb_entity_aaf_reframe_test.cpp
  avb_entity_shaper_test.cpp
  tx_pcap_recorder_test.cpp
  log_sweep_generator_test.cpp
  FUNCTIONAL_TESTS
  avb_entity_kit_functional_test.cpp
  avb_entity_io_gate_functional_test.cpp
  avb_entity_talker_streams_functional_test.cpp
  avb_entity_tones_equivalence_functional_test.cpp
  avb_entity_input_mix_functional_test.cpp
  avb_entity_udptun_egress_functional_test.cpp
  avb_entity_udptun_transport_functional_test.cpp
  avb_entity_udptun_sweep_functional_test.cpp
  avb_entity_adp_recheck_functional_test.cpp
  FUNCTIONAL_TEST_DATA
  testdata/entity_tone.bin
  testdata/entity_audio.bin
  testdata/simple2.bin
  testdata/entity_audio_tones_aaf.bin)

# The memory map of an entity (avb/docs/MEMORY_BUDGET.md): built on every
# platform, as it opens no network. Its tests make the tones model's tones
# entity, and the audio entity of the same model, and fail when the map's total
# and the heap the tool counts differ by more than its tolerance, or a part
# holds more than its budget for this build (skipped for another build).
statusbar_choice_source(_allocation_count avb_entity_allocation_count
                        STATUSBAR_ALLOCATION_COUNT)
add_executable(avb_entity_memory_map_tool avb_entity_memory_map_tool.cpp
                                          ${_allocation_count})
target_link_libraries(avb_entity_memory_map_tool PRIVATE statusbar)
set_target_properties(avb_entity_memory_map_tool
                      PROPERTIES OUTPUT_NAME statusbar-avb-memory-map)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                    avb_entity_memory_map_tool)
# A budget is for one platform: the map's code is told which this build is for.
set_source_files_properties(
  avb_entity_memory_map.cpp
  PROPERTIES COMPILE_DEFINITIONS
             STATUSBAR_MEMORY_MAP_PLATFORM="${CMAKE_SYSTEM_NAME}")
set(_tones_blob ${CMAKE_CURRENT_SOURCE_DIR}/testdata/entity_audio_tones_aaf.bin)
foreach(_entity tones audio-io)
  add_test(NAME statusbar/avb/memory_map_${_entity}_counted
           COMMAND avb_entity_memory_map_tool ${_tones_blob}
                   --entity=${_entity} --check)
  set_tests_properties(statusbar/avb/memory_map_${_entity}_counted
                       PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
foreach(_budget tones-if2 tones-if1 audio-io-if2)
  string(REGEX REPLACE "-if[0-9]$" "" _entity ${_budget})
  set(_file
      ${CMAKE_CURRENT_SOURCE_DIR}/testdata/memory_budget_${_budget}-${CMAKE_SYSTEM_NAME}.csv
  )
  if(EXISTS ${_file})
    add_test(NAME statusbar/avb/memory_budget_${_budget}
             COMMAND avb_entity_memory_map_tool ${_tones_blob}
                     --entity=${_entity} --budget=${_file})
    set_tests_properties(statusbar/avb/memory_budget_${_budget}
                         PROPERTIES SKIP_RETURN_CODE 77)
  endif()
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(avb_entity_stereo_io_tool avb_entity_stereo_io_tool.cpp)
  target_link_libraries(avb_entity_stereo_io_tool PRIVATE statusbar)
  set_target_properties(avb_entity_stereo_io_tool
                        PROPERTIES OUTPUT_NAME statusbar-avb-stereo-io)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      avb_entity_stereo_io_tool)

  add_executable(avb_entity_am824_io_tool avb_entity_am824_io_tool.cpp)
  target_link_libraries(avb_entity_am824_io_tool PRIVATE statusbar)
  set_target_properties(avb_entity_am824_io_tool
                        PROPERTIES OUTPUT_NAME statusbar-avb-am824-io)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      avb_entity_am824_io_tool)

  add_executable(avb_entity_audio_io_tool avb_entity_audio_io_tool.cpp)
  target_link_libraries(avb_entity_audio_io_tool PRIVATE statusbar)
  # Default --descriptor-storage to the blob shipped by the package (generated
  # in statusbar/tools/CMakeLists.txt), so the entity runs with no extra setup.
  target_compile_definitions(
    avb_entity_audio_io_tool
    PRIVATE
      STATUSBAR_AVB_DEFAULT_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_audio.bin"
  )
  set_target_properties(avb_entity_audio_io_tool
                        PROPERTIES OUTPUT_NAME statusbar-avb-audio-io)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      avb_entity_audio_io_tool)

  add_executable(avb_entity_tone_generator_tool
                 avb_entity_tone_generator_tool.cpp)
  target_link_libraries(avb_entity_tone_generator_tool PRIVATE statusbar)
  # Default --descriptor-storage to the tone blob shipped by the package
  # (generated in statusbar/tools/CMakeLists.txt).
  target_compile_definitions(
    avb_entity_tone_generator_tool
    PRIVATE
      STATUSBAR_AVB_DEFAULT_TONE_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_tone.bin"
      STATUSBAR_AVB_DEFAULT_TONE_AAF_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_tone_aaf.bin"
      STATUSBAR_AVB_DEFAULT_TONE_AAF_CRF_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_tone_aaf_crf.bin"
  )
  set_target_properties(avb_entity_tone_generator_tool
                        PROPERTIES OUTPUT_NAME statusbar-avb-tone-generator)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      avb_entity_tone_generator_tool)

  add_executable(avb_entity_tones_tool avb_entity_tones_tool.cpp
                                       avb_entity_tones_local_audio_none.cpp)
  target_link_libraries(avb_entity_tones_tool PRIVATE statusbar)
  # Default --descriptor-storage to the tones model shipped by the package
  # (generated in statusbar/tools/CMakeLists.txt).
  target_compile_definitions(
    avb_entity_tones_tool
    PRIVATE
      STATUSBAR_AVB_DEFAULT_TONES_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_audio_tones_aaf.bin"
  )
  set_target_properties(avb_entity_tones_tool PROPERTIES OUTPUT_NAME
                                                         statusbar-avb-tones)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      avb_entity_tones_tool)

  # The tones program again, playing what its outputs carry to a PipeWire sink
  # as well (avb_entity_tones_local_audio.hpp). Its model is the 48 kHz one
  # unless another is named. It is installed by the pipewire component, the
  # statusbar-avb-pipewire package (see the top CMakeLists.txt).
  if(STATUSBAR_AVB_ENABLE_PIPEWIRE)
    add_executable(
      avb_entity_tones_pipewire_tool avb_entity_tones_tool.cpp
                                     avb_entity_tones_local_audio_pipewire.cpp)
    target_link_libraries(avb_entity_tones_pipewire_tool
                          PRIVATE statusbar statusbar::audio_pipewire)
    target_compile_definitions(
      avb_entity_tones_pipewire_tool
      PRIVATE
        STATUSBAR_AVB_DEFAULT_TONES_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_audio_tones_aaf_48k.bin"
    )
    set_target_properties(avb_entity_tones_pipewire_tool
                          PROPERTIES OUTPUT_NAME statusbar-avb-tones-pipewire)
  endif()

  add_executable(avb_entity_am824_aaf_bridge_tool
                 avb_entity_am824_aaf_bridge_tool.cpp)
  target_link_libraries(avb_entity_am824_aaf_bridge_tool PRIVATE statusbar)
  # Default --descriptor-storage to the bridge blob shipped by the package
  # (generated in statusbar/tools/CMakeLists.txt).
  target_compile_definitions(
    avb_entity_am824_aaf_bridge_tool
    PRIVATE
      STATUSBAR_AVB_DEFAULT_AM824_AAF_BRIDGE_BLOB="${CMAKE_INSTALL_FULL_DATADIR}/statusbar-avb/entity_am824_aaf_bridge.bin"
  )
  set_target_properties(avb_entity_am824_aaf_bridge_tool
                        PROPERTIES OUTPUT_NAME statusbar-avb-am824-aaf-bridge)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      avb_entity_am824_aaf_bridge_tool)
endif()
