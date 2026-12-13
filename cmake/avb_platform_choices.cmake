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

# The headers avb's choices pick, written under DIR, the build's generated
# include root.
function(statusbar_avb_platform_headers dir)
  statusbar_choice_header(${dir} avb_entity avb_entity_gptp_source
                          STATUSBAR_GPTP_SOURCE)
endfunction()

# avb's chosen platform files, as absolute paths under AVB_ROOT/statusbar, for a
# build that compiles avb's sources itself. avb's modules list the same files by
# the same choices.
function(statusbar_avb_platform_sources avb_root out_var)
  set(dir "${avb_root}/statusbar")
  statusbar_choice_source(host_gptp avb_entity_host_gptp STATUSBAR_GPTP_SOURCE)
  statusbar_choice_source(kit_gptp avb_entity_kit_gptp STATUSBAR_GPTP_SOURCE)
  set(${out_var}
      "${dir}/avb_entity/${host_gptp}" "${dir}/avb_entity/${kit_gptp}"
      PARENT_SCOPE)
endfunction()
