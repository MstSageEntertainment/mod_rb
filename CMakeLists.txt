# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

cmake_minimum_required(VERSION 3.20)
project(mod_rb C)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not allowed. Configure with - B build.")
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(RUBY_ROOT "C:/opt/ruby/current" CACHE PATH "Ruby install prefix")

if(WIN32)
  find_program(RUBY_EXECUTABLE NAMES ruby
               HINTS "${RUBY_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)
else()
  find_program(RUBY_EXECUTABLE NAMES ruby REQUIRED)
endif()

function(ruby_config var key)
  execute_process(
    COMMAND ${RUBY_EXECUTABLE} -rrbconfig -e "print RbConfig::CONFIG['${key}']"
    OUTPUT_VARIABLE _out
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  set(${var} "${_out}" PARENT_SCOPE)
endfunction()

ruby_config(RUBY_HDR_DIR      rubyhdrdir)
ruby_config(RUBY_ARCH_HDR_DIR rubyarchhdrdir)
ruby_config(RUBY_LIB_DIR      libdir)
ruby_config(RUBY_VERSION_STR  ruby_version)

message(STATUS "Ruby ${RUBY_VERSION_STR} headers: ${RUBY_HDR_DIR}")

if(WIN32)
  enable_language(RC)
  set(MODRB_RC src/mod_rb.rc)
endif()

add_library(mod_rb MODULE src/mod_rb.c src/req_queue.c src/app_abort.c
                          src/output.c src/mod_rb.h src/version.h
                          src/rb_vm.c src/rb_rack.c src/rb_internal.h
                          ${MODRB_RC})

# Item 12: the Subversion revision, read at every build (not only at
# configure time) into build/modrb_build.h; rewritten only when it changes.
add_custom_target(modrb_revision
    COMMAND "${CMAKE_COMMAND}" "-DSRC=${CMAKE_SOURCE_DIR}"
            "-DOUT=${CMAKE_BINARY_DIR}/modrb_build.h"
            -P "${CMAKE_SOURCE_DIR}/cmake/revision.cmake"
    BYPRODUCTS "${CMAKE_BINARY_DIR}/modrb_build.h"
    COMMENT "mod_rb revision"
    VERBATIM)
add_dependencies(mod_rb modrb_revision)
target_include_directories(mod_rb PRIVATE "${CMAKE_BINARY_DIR}")

set_target_properties(mod_rb PROPERTIES
    PREFIX      ""
    OUTPUT_NAME "mod_rb"
    SUFFIX      ".so")

target_include_directories(mod_rb PRIVATE
    "${RUBY_HDR_DIR}" "${RUBY_ARCH_HDR_DIR}")

if(WIN32)
  set(HTTPD_ROOT "C:/opt/httpd/current" CACHE PATH "Apache httpd install prefix")

  ruby_config(RUBY_IMPLIB LIBRUBY)

  target_include_directories(mod_rb PRIVATE "${HTTPD_ROOT}/include")
  target_link_directories(mod_rb PRIVATE "${HTTPD_ROOT}/lib")
  target_link_libraries(mod_rb PRIVATE
      libhttpd.lib libapr-1.lib libaprutil-1.lib advapi32.lib
      "${RUBY_LIB_DIR}/${RUBY_IMPLIB}")

  install(TARGETS mod_rb LIBRARY DESTINATION "${HTTPD_ROOT}/modules")
else()
  find_program(APXS_EXECUTABLE NAMES apxs apxs2 REQUIRED)

  execute_process(COMMAND ${APXS_EXECUTABLE} -q INCLUDEDIR
                  OUTPUT_VARIABLE HTTPD_INCLUDEDIR
                  OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(COMMAND ${APXS_EXECUTABLE} -q APR_INCLUDEDIR
                  OUTPUT_VARIABLE APR_INCLUDEDIR
                  OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(COMMAND ${APXS_EXECUTABLE} -q LIBEXECDIR
                  OUTPUT_VARIABLE HTTPD_LIBEXECDIR
                  OUTPUT_STRIP_TRAILING_WHITESPACE)

  ruby_config(RUBY_LIBARG LIBRUBYARG_SHARED)
  separate_arguments(RUBY_LIBARG NATIVE_COMMAND "${RUBY_LIBARG}")

  target_include_directories(mod_rb PRIVATE
      "${HTTPD_INCLUDEDIR}" "${APR_INCLUDEDIR}")
  target_link_options(mod_rb PRIVATE ${RUBY_LIBARG})

  # Export rb_module only, as libtool does for httpd's own modules
  # (finding 24). AP_MODULE_DECLARE_DATA is empty on Unix, so without this
  # every cross-file modrb_* function would be exported too.
  set(MODRB_VERSION_SCRIPT "${CMAKE_BINARY_DIR}/mod_rb.map")
  file(WRITE "${MODRB_VERSION_SCRIPT}" "{ global: rb_module; local: *; };\n")
  target_link_options(mod_rb PRIVATE
      "LINKER:--version-script=${MODRB_VERSION_SCRIPT}")
  set_property(TARGET mod_rb APPEND PROPERTY
      LINK_DEPENDS "${MODRB_VERSION_SCRIPT}")

  install(TARGETS mod_rb LIBRARY DESTINATION "${HTTPD_LIBEXECDIR}")
endif()
