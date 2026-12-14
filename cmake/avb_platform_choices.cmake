# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT
#
# avb's platform choices, made the way core's are (core's
# cmake/platform_choices.cmake, which must be included first): each is named for
# the capability, the default's files have the plain name and another choice's
# carry its name, and no source tests an operating system's macro. Included by
# avb's statusbar/CMakeLists.txt, and by a build that compiles avb's sources
# itself, as the statusbar zephyr repository's examples do.

# Where an entity's gPTP facts come from (its grandmaster, its port's link delay
# and asCapable, its PTP instance): ptp4l asks each interface's ptp4l over its
# management socket (avb_entity_gptp_source.hpp, avb_entity_host_gptp.cpp,
# avb_entity_kit_gptp.cpp); told takes them from the gPTP stack the entity runs
# beside, which calls AvbEntityHost::tell_gptp (the _told files).
statusbar_platform_choice(STATUSBAR_GPTP_SOURCE ptp4l "ptp4l;told"
                          "Where an entity's gPTP facts come from")

# Where an entity keeps what it saves across a restart: files in its state
# directory (avb_entity_maap_store.cpp for the MAAP range,
# avb_entity_state_store.cpp for every other kind and the directory itself), or
# none, where a start remembers nothing and the build links no file system for
# it (the _none files).
statusbar_platform_choice(
  STATUSBAR_STATE_STORE files "files;none"
  "Where an entity keeps what it saves across a restart")

# Where the host's readings come from, for the model's temperature and CPU usage
# CONTROLs: procfs reads the kernel's hardware monitors and /proc/stat
# (avb_entity_kit_sensors.cpp); none reads nothing and marks the CONTROLs
# unknown (avb_entity_kit_sensors_none.cpp), for a board with neither.
statusbar_platform_choice(STATUSBAR_HOST_SENSORS procfs "procfs;none"
                          "Where the host's sensor readings come from")

# How an entity shows its IDENTIFY control (Milan v1.3 5.3.12): sysfs blinks a
# kernel LED class LED through its files (avb_entity_identify_led.hpp); none
# keeps the state and shows it nowhere (avb_entity_identify_led_none.hpp), for a
# board with no such LED, which then links no file streams for it.
statusbar_platform_choice(STATUSBAR_IDENTIFY_LED sysfs "sysfs;none"
                          "How an entity shows its IDENTIFY control")

# What a listener keeps of each received AVTPDU's presentation margin (its
# avtp_timestamp less gPTP now): stats keeps the LATE_TIMESTAMP and
# EARLY_TIMESTAMP counters and, for the exit report and the margin CSV, the
# margin's statistics, the lateness's, and a 128-bin histogram
# (avb_entity_stream_margin.hpp); counts keeps the two counters alone
# (avb_entity_stream_margin_counts.hpp), for a board where the statistics'
# 64-bit atomics take a lock each, and nothing prints them.
statusbar_platform_choice(STATUSBAR_STREAM_MARGIN stats "stats;counts"
                          "What a listener keeps of each AVTPDU's margin")

# The headers avb's choices pick, written under DIR, the build's generated
# include root.
function(statusbar_avb_platform_headers dir)
  statusbar_choice_header(${dir} avb_entity avb_entity_gptp_source
                          STATUSBAR_GPTP_SOURCE)
  statusbar_choice_header(${dir} avb_entity avb_entity_identify_led
                          STATUSBAR_IDENTIFY_LED)
  statusbar_choice_header(${dir} avb_entity avb_entity_stream_margin
                          STATUSBAR_STREAM_MARGIN)
endfunction()

# avb's chosen platform files, as absolute paths under AVB_ROOT/statusbar, for a
# build that compiles avb's sources itself. avb's modules list the same files by
# the same choices.
function(statusbar_avb_platform_sources avb_root out_var)
  set(dir "${avb_root}/statusbar")
  statusbar_choice_source(host_gptp avb_entity_host_gptp STATUSBAR_GPTP_SOURCE)
  statusbar_choice_source(kit_gptp avb_entity_kit_gptp STATUSBAR_GPTP_SOURCE)
  statusbar_choice_source(maap_store avb_entity_maap_store
                          STATUSBAR_STATE_STORE)
  statusbar_choice_source(state_store avb_entity_state_store
                          STATUSBAR_STATE_STORE)
  statusbar_choice_source(kit_sensors avb_entity_kit_sensors
                          STATUSBAR_HOST_SENSORS)
  set(${out_var}
      "${dir}/avb_entity/${host_gptp}" "${dir}/avb_entity/${kit_gptp}"
      "${dir}/avb_entity/${maap_store}" "${dir}/avb_entity/${state_store}"
      "${dir}/avb_entity/${kit_sensors}"
      PARENT_SCOPE)
endfunction()
