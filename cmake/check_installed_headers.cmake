# cmake -DBUILD_DIR=<build> -DPREFIX=<scratch> -P check_installed_headers.cmake
#
# Installs the devel component into PREFIX and fails when an installed header
# includes a header of this package that was not installed with it. The build
# itself cannot tell: it reads the source tree and its own generated headers. An
# include belongs to this package when its directory was installed; one from
# core, crypto or audio has no such directory here.
set(ENV{DESTDIR} "")
file(REMOVE_RECURSE "${PREFIX}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --component devel --prefix
          "${PREFIX}"
  RESULT_VARIABLE _rc
  OUTPUT_QUIET)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "the devel component does not install: ${_rc}")
endif()

set(_root "${PREFIX}/include")
file(
  GLOB_RECURSE _headers
  RELATIVE "${_root}"
  "${_root}/statusbar/*.hpp" "${_root}/statusbar/*.h")
list(LENGTH _headers _count)
if(_count EQUAL 0)
  message(FATAL_ERROR "no header was installed under ${_root}")
endif()

set(_missing 0)
foreach(_header IN LISTS _headers)
  file(STRINGS "${_root}/${_header}" _lines
       REGEX "^[ \t]*#[ \t]*include[ \t]*[\"<]statusbar/")
  foreach(_line IN LISTS _lines)
    string(REGEX REPLACE "^[^\"<]*[\"<]([^\">]+)[\">].*$" "\\1" _wanted
                         "${_line}")
    get_filename_component(_dir "${_wanted}" DIRECTORY)
    if(IS_DIRECTORY "${_root}/${_dir}" AND NOT EXISTS "${_root}/${_wanted}")
      message(SEND_ERROR "${_header} includes ${_wanted}: not installed")
      math(EXPR _missing "${_missing} + 1")
    endif()
  endforeach()
endforeach()
file(REMOVE_RECURSE "${PREFIX}")
message(STATUS "${_count} installed headers, ${_missing} includes missing")
