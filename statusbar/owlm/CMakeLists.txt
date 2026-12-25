# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT

# The tool's configuration is made of modules that exist on Linux only, so its
# test is built there only.
set(OWLM_LINUX_TESTS "")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND OWLM_LINUX_TESTS owlm_tool_config_test.cpp)
endif()

statusbar_add_module(
  NAME
  owlm
  SOURCES
  owlm_error.cpp
  owlm_packet.cpp
  DEPS
  statusbar::buffer
  statusbar::gptp
  statusbar::ieee
  statusbar::net
  statusbar::stats
  statusbar::status
  statusbar::stun
  statusbar::udptun
  TESTS
  owlm_codec_test.cpp
  owlm_error_test.cpp
  owlm_eui64_test.cpp
  owlm_packet_test.cpp
  owlm_session_told_test.cpp
  ${OWLM_LINUX_TESTS}
  FUNCTIONAL_TESTS
  owlm_session_drain_functional_test.cpp)

# Fuzz harnesses (built only when -DENABLE_FUZZING=ON; defaults ON for Clang).
# OWLM measurement packets arrive over UDP from an untrusted source.
add_avb_fuzzer(${CMAKE_CURRENT_LIST_DIR}/owlm_packet_fuzzer.cpp)

# owlm_tool (and its loopback smoke test) live in ../tools/ — the package's
# shared tools directory — not next to the library module.
