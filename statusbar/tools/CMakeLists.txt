# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT
#
# Tool executables that link the package `statusbar` INTERFACE library, which
# transitively provides every module in this package and its dependency
# packages. Collected here (rather than next to each library module) so the
# build-target paths are uniform.

# --- packet-capture / dump tools (consume core's bpf + pcap) ---

# bpf_dump_tool consumes core's bpf module directly, so it is built whenever
# that module is there: statusbar::bpf is core's in-tree alias under the
# aggregate build and its imported target under find_package(statusbar-core).
# STATUSBAR_ENABLE_BPF is core's own configure option and is not defined in a
# standalone avb configure, so gating on it here built the tool only under the
# aggregate.
if(TARGET statusbar::bpf)
  add_executable(bpf_dump_tool bpf_dump_tool.cpp)
  target_link_libraries(bpf_dump_tool PRIVATE statusbar)
  set_target_properties(bpf_dump_tool PROPERTIES OUTPUT_NAME statusbar-bpf-dump)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS bpf_dump_tool)
endif()

add_executable(pcap_dump_tool pcap_dump_tool.cpp)
target_link_libraries(pcap_dump_tool PRIVATE statusbar)
set_target_properties(pcap_dump_tool PROPERTIES OUTPUT_NAME statusbar-pcap-dump)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS pcap_dump_tool)

# --- STUN tools (link the stun module via the package umbrella) ---

add_executable(stun_server_tool stun_server_tool.cpp)
target_link_libraries(stun_server_tool PRIVATE statusbar)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS stun_server_tool)

add_executable(stun_client_tool stun_client_tool.cpp)
target_link_libraries(stun_client_tool PRIVATE statusbar)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS stun_client_tool)

add_executable(stun_sm_tool stun_sm_tool.cpp)
# Register for the docs-sm target (statusbar_register_sm_doc in
# cmake/module.cmake); the docs directory is package-relative.
statusbar_register_sm_doc(stun_sm_tool ${PROJECT_SOURCE_DIR}/docs/sm/stun)
target_link_libraries(stun_sm_tool PRIVATE statusbar)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS stun_sm_tool)

# --- Runtime entity blobs: the declarative JSON models are the source of truth
#
# The runtime entity_*.bin descriptor-storage blobs the entities load at startup
# are generated at build time from the declarative avb/examples/*.json models by
# the pure-stdlib Python aemxml tool (`aemxml_tool.py json2bin`). The JSON is
# the single source of truth — editable without recompiling — and, because the
# generator is host Python rather than a compiled tool, cross builds need no
# build-host-runnable binary. The C++ DescriptorStorage parser
# (statusbar/atdecc) remains the runtime consumer.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(_aem_examples "${CMAKE_CURRENT_LIST_DIR}/../../examples")
set(_aemxml_tool "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/aemxml_tool.py")
# The blobs depend on the whole aemxml package (flatten.py writes the
# descriptors), not the CLI alone.
file(GLOB _aemxml_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/*.py")

# _statusbar_avb_entity_blob(<out-abspath> <json-model> <label>) Emit an
# add_custom_command producing <out> from json2bin <json-model>.json. --set
# version stamps the models' "firmware": "${version}" with the build version so
# the blob's ENTITY descriptor matches the package.
function(_statusbar_avb_entity_blob out json_model label)
  add_custom_command(
    OUTPUT "${out}"
    COMMAND
      ${Python3_EXECUTABLE} "${_aemxml_tool}" json2bin
      "${_aem_examples}/${json_model}.json" "${out}" --set
      "version=${PROJECT_VERSION}"
    DEPENDS "${_aem_examples}/${json_model}.json" ${_aemxml_sources}
    COMMENT "Generating ${label} from examples/${json_model}.json (json2bin)"
    VERBATIM)
endfunction()

# Dual-format audio-io blob (2 in + 3 out). Installed to
# <datadir>/statusbar-avb/entity_audio.bin; the audio-io tool defaults to it.
set(STATUSBAR_AVB_DESCRIPTOR_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_audio.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_DESCRIPTOR_BLOB}" "dual"
                           "entity_audio.bin")
add_custom_target(statusbar_avb_descriptor_blob ALL
                  DEPENDS "${STATUSBAR_AVB_DESCRIPTOR_BLOB}")
install(
  FILES "${STATUSBAR_AVB_DESCRIPTOR_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# AAF and CRF audio-io blob (the audio entity with no AM824 stream: an AAF and a
# CRF stream each way). entity_audio_aaf.bin; run the audio-io tool with
# --descriptor-storage naming it.
set(STATUSBAR_AVB_AUDIO_AAF_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_audio_aaf.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_AUDIO_AAF_BLOB}" "audio-aaf"
                           "entity_audio_aaf.bin")
add_custom_target(statusbar_avb_audio_aaf_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AUDIO_AAF_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AUDIO_AAF_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# The same entity with a frequency, a gain and a mute CONTROL for each tone of
# its AAF output (examples/audio-tones-aaf.json). entity_audio_tones_aaf.bin;
# the audio-tones-aaf kind of statusbar-avb-entity runs it.
set(STATUSBAR_AVB_AUDIO_TONES_AAF_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_audio_tones_aaf.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_AUDIO_TONES_AAF_BLOB}"
                           "audio-tones-aaf" "entity_audio_tones_aaf.bin")
add_custom_target(statusbar_avb_audio_tones_aaf_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AUDIO_TONES_AAF_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AUDIO_TONES_AAF_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# The tones model at 48 kHz only (examples/audio-tones-aaf-48k.json), with its
# own model ID: what a board that has the time for 48 kHz and not for 96 kHz
# serves. entity_audio_tones_aaf_48k.bin.
set(STATUSBAR_AVB_AUDIO_TONES_AAF_48K_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_audio_tones_aaf_48k.bin")
_statusbar_avb_entity_blob(
  "${STATUSBAR_AVB_AUDIO_TONES_AAF_48K_BLOB}" "audio-tones-aaf-48k"
  "entity_audio_tones_aaf_48k.bin")
add_custom_target(statusbar_avb_audio_tones_aaf_48k_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AUDIO_TONES_AAF_48K_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AUDIO_TONES_AAF_48K_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# Talker-only tone-generator blob (3 stream outputs, no inputs).
# entity_tone.bin.
set(STATUSBAR_AVB_TONE_BLOB "${CMAKE_CURRENT_BINARY_DIR}/entity_tone.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_TONE_BLOB}" "tone"
                           "entity_tone.bin")
add_custom_target(statusbar_avb_tone_blob ALL
                  DEPENDS "${STATUSBAR_AVB_TONE_BLOB}")
install(
  FILES "${STATUSBAR_AVB_TONE_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# AAF-only tone-generator blob (single 8-ch AAF output, and the CRF clock
# input). entity_tone_aaf.bin.
set(STATUSBAR_AVB_TONE_AAF_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_tone_aaf.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_TONE_AAF_BLOB}" "tone-aaf"
                           "entity_tone_aaf.bin")
add_custom_target(statusbar_avb_tone_aaf_blob ALL
                  DEPENDS "${STATUSBAR_AVB_TONE_AAF_BLOB}")
install(
  FILES "${STATUSBAR_AVB_TONE_AAF_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# AAF + CRF tone-generator blob (AAF audio + CRF media clock).
# entity_tone_aaf_crf.bin.
set(STATUSBAR_AVB_TONE_AAF_CRF_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_tone_aaf_crf.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_TONE_AAF_CRF_BLOB}" "tone-aaf-crf"
                           "entity_tone_aaf_crf.bin")
add_custom_target(statusbar_avb_tone_aaf_crf_blob ALL
                  DEPENDS "${STATUSBAR_AVB_TONE_AAF_CRF_BLOB}")
install(
  FILES "${STATUSBAR_AVB_TONE_AAF_CRF_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# AM824 <-> AAF bridge blob (AM824, AAF and CRF in; AM824, AAF and CRF out; the
# local clock, the AM824 input or the CRF input as the media clock).
# entity_am824_aaf_bridge.bin.
set(STATUSBAR_AVB_AM824_AAF_BRIDGE_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_am824_aaf_bridge.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_AM824_AAF_BRIDGE_BLOB}"
                           "am824-aaf-bridge" "entity_am824_aaf_bridge.bin")
add_custom_target(statusbar_avb_am824_aaf_bridge_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AM824_AAF_BRIDGE_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AM824_AAF_BRIDGE_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# The Mac-compatible variant of the bridge: a static AUDIO_MAP on its AM824
# input port, which a Mac reads (it reads no dynamic mappings), and the AAF
# input's mappings dynamic as Milan has them. am824-aaf-bridge.toml selects it.
# entity_am824_aaf_bridge_mac.bin.
set(STATUSBAR_AVB_AM824_AAF_BRIDGE_MAC_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_am824_aaf_bridge_mac.bin")
_statusbar_avb_entity_blob(
  "${STATUSBAR_AVB_AM824_AAF_BRIDGE_MAC_BLOB}" "am824-aaf-bridge-mac"
  "entity_am824_aaf_bridge_mac.bin")
add_custom_target(statusbar_avb_am824_aaf_bridge_mac_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AM824_AAF_BRIDGE_MAC_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AM824_AAF_BRIDGE_MAC_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# The redundant variant of the bridge (Milan v1.3 Section 8): a second AVB
# interface, and the AAF and CRF outputs each with a copy on it, the two of a
# pair naming each other (redundant_streams). Run with interface_1.
# entity_am824_aaf_bridge_redundant.bin.
set(STATUSBAR_AVB_AM824_AAF_BRIDGE_REDUNDANT_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_am824_aaf_bridge_redundant.bin")
_statusbar_avb_entity_blob(
  "${STATUSBAR_AVB_AM824_AAF_BRIDGE_REDUNDANT_BLOB}"
  "am824-aaf-bridge-redundant" "entity_am824_aaf_bridge_redundant.bin")
add_custom_target(statusbar_avb_am824_aaf_bridge_redundant_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AM824_AAF_BRIDGE_REDUNDANT_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AM824_AAF_BRIDGE_REDUNDANT_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# The 48 kHz bridge from AM824 to AAF: two AM824 inputs, each out on an AAF
# output, with CRF in and out. Its AM824 input ports have static AUDIO_MAPs, as
# the Mac-compatible bridge's has. am824-to-aaf-48k.toml names it.
# entity_am824_to_aaf_48k.bin.
set(STATUSBAR_AVB_AM824_TO_AAF_48K_BLOB
    "${CMAKE_CURRENT_BINARY_DIR}/entity_am824_to_aaf_48k.bin")
_statusbar_avb_entity_blob("${STATUSBAR_AVB_AM824_TO_AAF_48K_BLOB}"
                           "am824-to-aaf-48k" "entity_am824_to_aaf_48k.bin")
add_custom_target(statusbar_avb_am824_to_aaf_48k_blob ALL
                  DEPENDS "${STATUSBAR_AVB_AM824_TO_AAF_48K_BLOB}")
install(
  FILES "${STATUSBAR_AVB_AM824_TO_AAF_48K_BLOB}"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/statusbar-avb"
  COMPONENT runtime)

# --- AEM model JSON -> blob build-proof + validation tests ---
# Compile every declarative model to a build-tree blob (build-time proof the
# json2bin pipeline runs for all shapes, including the ones with no runtime
# blob). The regression net: every model must compile + parse (verify_models.py)
# and match the authoring schema (validate_schema.py), the C++ DescriptorStorage
# parser must read what the Python writer emits
# (descriptor_storage_cross_check.py), and the aemxml + control-values Python
# unit suites must pass.
set(_aem_json_blobs)
foreach(
  _m
  am824-aaf-bridge
  am824-aaf-bridge-mac
  am824-aaf-bridge-redundant
  am824-to-aaf-48k
  audio-aaf
  audio-tones-aaf
  audio-tones-aaf-48k
  audio-tones-aaf-48k-mac
  bridge
  crf-generator
  dual
  tone
  tone-aaf
  tone-aaf-crf
  simple_stereo)
  add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/aem/${_m}.aem"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/aem"
    COMMAND
      ${Python3_EXECUTABLE} "${_aemxml_tool}" json2bin
      "${_aem_examples}/${_m}.json" "${CMAKE_CURRENT_BINARY_DIR}/aem/${_m}.aem"
      --set "version=${PROJECT_VERSION}"
    DEPENDS "${_aem_examples}/${_m}.json" ${_aemxml_sources}
    COMMENT "AEM blob (json2bin): ${_m}.aem <- examples/${_m}.json"
    VERBATIM)
  list(APPEND _aem_json_blobs "${CMAKE_CURRENT_BINARY_DIR}/aem/${_m}.aem")
endforeach()
add_custom_target(statusbar_avb_json_blobs ALL DEPENDS ${_aem_json_blobs})

# Every declarative model must compile (json2bin) and parse back (blob_reader).
add_test(NAME statusbar/avb/aem_json_models_compile
         COMMAND ${Python3_EXECUTABLE} "${_aem_examples}/verify_models.py")

# Every model must match the authoring schema the editors use (the models'
# "$schema" key). Skips (77) when python3-jsonschema is not installed — the
# aemxml pipeline itself stays pure-stdlib.
add_test(NAME statusbar/avb/aem_json_models_schema
         COMMAND ${Python3_EXECUTABLE} "${_aem_examples}/validate_schema.py")
set_tests_properties(statusbar/avb/aem_json_models_schema
                     PROPERTIES SKIP_RETURN_CODE 77)

# Cross-language net: the C++ DescriptorStorage parser (the runtime consumer)
# must read a Python-written blob and see the same descriptor/symbol tables.
add_test(
  NAME statusbar/avb/aem_descriptor_storage_cross_check
  COMMAND
    ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/descriptor_storage_cross_check.py"
    --tool $<TARGET_FILE:descriptor_storage_tool>)

# The same check on a second model, the 48 kHz tones model: two AAF inputs, CRF
# each way, a control block, and a ${version} reference set as json2bin sets it.
add_test(
  NAME statusbar/avb/aem_descriptor_storage_cross_check_tones_48k
  COMMAND
    ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/descriptor_storage_cross_check.py"
    --tool $<TARGET_FILE:descriptor_storage_tool> --set
    "version=${PROJECT_VERSION}" "${_aem_examples}/audio-tones-aaf-48k.json")

# A model whose symbols skip an index: CLOCK_SOURCE 1 has a symbol and
# CLOCK_SOURCE 0 has none.
add_test(
  NAME statusbar/avb/aem_descriptor_storage_cross_check_tone_aaf_crf
  COMMAND
    ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/descriptor_storage_cross_check.py"
    --tool $<TARGET_FILE:descriptor_storage_tool> --set
    "version=${PROJECT_VERSION}" "${_aem_examples}/tone-aaf-crf.json")

# Unit suite for the aemxml pipeline (model / flatten / blob / AEMXML / JSON).
add_test(NAME statusbar/avb/aemxml_python_unit
         COMMAND ${Python3_EXECUTABLE}
                 "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/aemxml_test.py")

# Unit suite for the typed control-values codec (LINEAR/SELECTOR/UTF8 payloads).
add_test(
  NAME statusbar/avb/aemxml_control_values_unit
  COMMAND ${Python3_EXECUTABLE}
          "${CMAKE_CURRENT_LIST_DIR}/../../python/aemxml/control_values_test.py"
)

# The entity selector (packaging/bin/statusbar-avb-entity) against a scratch
# /etc and a stand-in systemctl; also checks entities.list names only shipped
# configurations and built programs.
add_test(
  NAME statusbar/avb/entity_selector
  COMMAND
    sh "${CMAKE_CURRENT_LIST_DIR}/../../packaging/test/entity_selector_test.sh"
    "${CMAKE_CURRENT_LIST_DIR}/../..")

# statusbar-gps-ntp (packaging/bin) against a scratch chrony directory and a
# stand-in chronyc.
add_test(
  NAME statusbar/avb/gps_ntp
  COMMAND sh "${CMAKE_CURRENT_LIST_DIR}/../../packaging/test/gps_ntp_test.sh"
          "${CMAKE_CURRENT_LIST_DIR}/../..")

# --- L2 ADPDU send probe (Linux: AF_PACKET, diagnoses PACKET_QDISC_BYPASS) ---

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(adp_l2send_probe_tool adp_l2send_probe_tool.cpp)
  target_link_libraries(adp_l2send_probe_tool PRIVATE statusbar)
  set_target_properties(adp_l2send_probe_tool
                        PROPERTIES OUTPUT_NAME statusbar-adp-l2send-probe)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      adp_l2send_probe_tool)
endif()

# --- owlm one-way latency measurement tool (Linux: raw sockets) ---

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(owlm_tool owlm_tool.cpp)
  target_link_libraries(owlm_tool PRIVATE statusbar)
  set_target_properties(owlm_tool PROPERTIES OUTPUT_NAME owlm_tool)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS owlm_tool)

  # Smoke test — skipped (exit 77) unless OWLM_TEST_IFACE is set in the
  # environment. Hand-run with: OWLM_TEST_IFACE=eth0 ctest -R owlm_loopback
  add_test(NAME owlm_loopback_smoke
           COMMAND ${PROJECT_SOURCE_DIR}/scripts/owlm/loopback_smoke.sh
                   $<TARGET_FILE:owlm_tool>)
  set_tests_properties(
    owlm_loopback_smoke PROPERTIES SKIP_RETURN_CODE 77 LABELS
                                   "smoke;needs-network;functional")
endif()

# --- real-time AVTP latency tester (Linux: PACKET_MMAP) ---

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(rttest_send_avtp_tool rttest_send_avtp_tool.cpp)
  target_link_libraries(rttest_send_avtp_tool PRIVATE statusbar)
  set_target_properties(rttest_send_avtp_tool
                        PROPERTIES OUTPUT_NAME statusbar-rttest-send-avtp-tool)
  target_link_options(rttest_send_avtp_tool PRIVATE -static-libgcc
                      -static-libstdc++)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      rttest_send_avtp_tool)
endif()

# --- PHC<->GPS frequency-ratio tracker (Linux: /dev/ptp0 + CLOCK_REALTIME) ---

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(gps_ratio_tracker gps_ratio_tracker.cpp)
  target_link_libraries(gps_ratio_tracker PRIVATE statusbar)
  set_target_properties(gps_ratio_tracker
                        PROPERTIES OUTPUT_NAME statusbar-gps-ratio-tracker)
  set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                      gps_ratio_tracker)
endif()

# ---- Wireshark dissectors (wireshark/, MIT; schema in python/wireshark_schema,
# MIT) ---- The golden tool writes a capture of builder-produced AVTPDUs (built,
# never installed); the golden test runs tshark with the Lua loader over it and
# compares every avb.* field with the schema's reference decoder. Skips (77)
# when tshark is not installed. The drift test regenerates the Lua modules from
# the schema and fails when the committed ones differ; the pcap drift test
# compares the freshly written capture with the committed copy in
# wireshark/golden/ (the sample capture the GitHub release ships).
add_executable(
  wireshark_golden_tool wireshark_golden_tool.cpp wireshark_golden_acf.cpp
                        wireshark_golden_atdecc.cpp)
target_link_libraries(wireshark_golden_tool PRIVATE statusbar)
set_target_properties(
  wireshark_golden_tool PROPERTIES OUTPUT_NAME
                                   statusbar_avb_wireshark_golden_tool)
set(_wireshark_dir "${PROJECT_SOURCE_DIR}/wireshark")
set(_wireshark_schema_dir "${PROJECT_SOURCE_DIR}/python")
set(_wireshark_golden_pcap "${CMAKE_CURRENT_BINARY_DIR}/wireshark_golden.pcap")
add_test(NAME statusbar/avb/wireshark_golden_capture
         COMMAND wireshark_golden_tool "${_wireshark_golden_pcap}")
set_tests_properties(statusbar/avb/wireshark_golden_capture
                     PROPERTIES FIXTURES_SETUP wireshark_golden_capture)
add_test(
  NAME statusbar/avb/wireshark_golden
  COMMAND
    ${Python3_EXECUTABLE}
    "${_wireshark_schema_dir}/wireshark_schema/golden_test.py" --loader
    "${_wireshark_dir}/statusbar_avb.lua" --pcap "${_wireshark_golden_pcap}")
set_tests_properties(
  statusbar/avb/wireshark_golden
  PROPERTIES FIXTURES_REQUIRED wireshark_golden_capture SKIP_RETURN_CODE 77)
add_test(NAME statusbar/avb/wireshark_golden_pcap_drift
         COMMAND ${CMAKE_COMMAND} -E compare_files "${_wireshark_golden_pcap}"
                 "${_wireshark_dir}/golden/statusbar-avb-golden.pcap")
set_tests_properties(statusbar/avb/wireshark_golden_pcap_drift
                     PROPERTIES FIXTURES_REQUIRED wireshark_golden_capture)
add_test(
  NAME statusbar/avb/wireshark_schema_drift
  COMMAND ${Python3_EXECUTABLE} -m wireshark_schema check "${_wireshark_dir}"
  WORKING_DIRECTORY "${_wireshark_schema_dir}")
