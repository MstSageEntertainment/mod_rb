# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# mod_rb (v1 gate item 12): writes modrb_build.h with the Subversion revision
# of the source tree, at every build (cmake -P, from the modrb_revision
# target). The file is rewritten only when its contents change, so builds
# stay incremental. Inputs: -DSRC=<source dir> -DOUT=<header path>.
#   MODRB_REVISION      "63", "63M" (local changes), "62:63" (mixed), or
#                       "unknown" (an export, or no svnversion)
#   MODRB_REVISION_NUM  the last revision number, 0 if unknown (VERSIONINFO)
#   MODRB_VERSION_FULL  "0.13.0-dev r72" / "0.13.0-dev revision unknown"
#   MODRB_VERSION_FLAGS 0, or VS_FF_PRERELEASE|VS_FF_PRIVATEBUILD bits
find_program(SVNVERSION svnversion)
set(rev "unknown")
if(SVNVERSION)
  execute_process(COMMAND "${SVNVERSION}" -n "${SRC}"
                  OUTPUT_VARIABLE out RESULT_VARIABLE rc ERROR_QUIET)
  if(rc EQUAL 0 AND out MATCHES "^[0-9]+(:[0-9]+)?[MSP]*$")
    set(rev "${out}")
  endif()
endif()

set(num 0)
if(rev MATCHES "([0-9]+)[MSP]*$")
  set(num "${CMAKE_MATCH_1}")
endif()

file(STRINGS "${SRC}/src/version.h" vh REGEX "^#define MODRB_VERSION_(MAJOR|MINOR|PATCH|SUFFIX) ")
foreach(line IN LISTS vh)
  if(line MATCHES "^#define MODRB_VERSION_([A-Z]+) +\"?([^\"]*)\"?")
    set(v_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
  endif()
endforeach()
set(version "${v_MAJOR}.${v_MINOR}.${v_PATCH}${v_SUFFIX}")
if(rev STREQUAL "unknown")
  set(full "${version} revision unknown")
else()
  set(full "${version} r${rev}")
endif()
# VS_FF_PRERELEASE (0x2) for a -dev version; VS_FF_PRIVATEBUILD (0x8) for a
# build from a modified, mixed or unknown tree.
set(flags 0)
if(NOT v_SUFFIX STREQUAL "")
  math(EXPR flags "${flags} | 2")
endif()
if(NOT rev MATCHES "^[0-9]+$")
  math(EXPR flags "${flags} | 8")
endif()

set(content "/* Written by cmake/revision.cmake at build time; do not edit. */
#define MODRB_REVISION \"${rev}\"
#define MODRB_REVISION_NUM ${num}
#define MODRB_VERSION_FULL \"${full}\"
#define MODRB_VERSION_FLAGS ${flags}
")
set(old "")
if(EXISTS "${OUT}")
  file(READ "${OUT}" old)
endif()
if(NOT old STREQUAL content)
  file(WRITE "${OUT}" "${content}")
endif()
