# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT

# The time references that need a platform's library. Each option says whether
# this build offers the reference; off, a source that offers nothing is built in
# its place, so a program asks for it the same way either way. Both are on where
# the gPTP slave and the PHC client exist.
set(_udptun_has_ptp_libraries OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_udptun_has_ptp_libraries ON)
endif()
option(STATUSBAR_AVB_UDPTUN_GPTP_SLAVE_REFERENCE
       "udptun offers its own gPTP slave as a time reference"
       ${_udptun_has_ptp_libraries})
option(STATUSBAR_AVB_UDPTUN_PHC_REFERENCE
       "udptun offers a PHC kept by ptp4l as a time reference"
       ${_udptun_has_ptp_libraries})

set(_udptun_gptp_slave_reference udptun_gptp_slave_reference_none.cpp)
if(STATUSBAR_AVB_UDPTUN_GPTP_SLAVE_REFERENCE)
  set(_udptun_gptp_slave_reference udptun_gptp_slave_reference.cpp)
endif()
set(_udptun_ptp4l_reference udptun_ptp4l_reference_none.cpp)
if(STATUSBAR_AVB_UDPTUN_PHC_REFERENCE)
  set(_udptun_ptp4l_reference udptun_ptp4l_reference.cpp)
endif()

statusbar_add_module(
  NAME
  udptun
  SOURCES
  udptun_clock_gate.cpp
  udptun_gps_tai_reference.cpp
  ${_udptun_gptp_slave_reference}
  udptun_identity.cpp
  ${_udptun_ptp4l_reference}
  udptun_system_clock.cpp
  udptun_system_clock_mapping.cpp
  udptun_system_clock_reference.cpp
  udptun_time_reference.cpp
  udptun_per_source_tracker.cpp
  udptun_redundant_rx.cpp
  udptun_report.cpp
  udptun_session_helpers.cpp
  udptun_stats.cpp
  udptun_version.cpp
  udptun_wire_clock.cpp
  udptun_csv_record.cpp
  DEPS
  statusbar::avtp
  statusbar::csv
  statusbar::colbin
  statusbar::buffer
  statusbar::container
  statusbar::gptp
  statusbar::ieee
  statusbar::net
  statusbar::ptpclient
  statusbar::realtime
  statusbar::stats
  statusbar::status
  statusbar::itc
  statusbar::tsn
  TESTS
  udptun_clock_gate_test.cpp
  udptun_deadline_timer_test.cpp
  udptun_gps_tai_reference_test.cpp
  udptun_monotonic_ring_test.cpp
  udptun_per_source_tracker_test.cpp
  udptun_redundant_rx_test.cpp
  udptun_redundant_tx_test.cpp
  udptun_reflect_test.cpp
  udptun_report_test.cpp
  udptun_self_timeline_test.cpp
  udptun_stats_test.cpp
  udptun_system_clock_mapping_test.cpp
  udptun_time_reference_test.cpp
  udptun_time_setting_test.cpp
  udptun_tx_cursor_test.cpp
  udptun_tx_history_test.cpp
  udptun_wire_clock_test.cpp
  udptun_csv_record_test.cpp
  udptun_record_sink_test.cpp
  udptun_aaf_v1_codec_test.cpp
  udptun_audio_reframe_test.cpp
  udptun_audio_ingest_test.cpp
  udptun_audio_egress_test.cpp
  udptun_session_helpers_test.cpp
  udptun_loss_snapshot_test.cpp
  FUNCTIONAL_TESTS
  udptun_reflect_functional_test.cpp)

# Fuzz harnesses (built only when -DENABLE_FUZZING=ON; defaults ON for Clang).
# The AAF-v1/AnnexJ codec parses WAN-untrusted inter-site tunnel datagrams.
add_avb_fuzzer(${CMAKE_CURRENT_LIST_DIR}/udptun_aaf_v1_codec_fuzzer.cpp)
