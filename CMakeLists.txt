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
                          src/output.c src/req_view.c src/host_httpd.c
                          src/app_proc.c src/app_conn.c src/wire.c
                          src/wire_sock.c src/wire.h src/wire_sock.h src/watch.h
                          src/mod_rb.h src/modrb_core.h src/version.h
                          src/rb_vm.c src/rb_rack.c src/rb_internal.h
                          ${MODRB_RC})
# Per-vhost apps, finding 6: the supervisor, on Linux and Windows.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(mod_rb PRIVATE src/app_sup.c src/app_sup_linux.c src/app_sup.h
                                src/watch.h)
elseif(WIN32)
  target_sources(mod_rb PRIVATE src/app_sup.c src/app_sup_win.c src/app_sup.h
                                src/watch.h src/win_join.h)
endif()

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
      libhttpd.lib libapr-1.lib libaprutil-1.lib advapi32.lib ws2_32.lib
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
  # APR-util may have a prefix of its own.
  execute_process(COMMAND ${APXS_EXECUTABLE} -q APU_INCLUDEDIR
                  OUTPUT_VARIABLE APU_INCLUDEDIR
                  OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(COMMAND ${APXS_EXECUTABLE} -q LIBEXECDIR
                  OUTPUT_VARIABLE HTTPD_LIBEXECDIR
                  OUTPUT_STRIP_TRAILING_WHITESPACE)

  ruby_config(RUBY_LIBARG LIBRUBYARG_SHARED)
  separate_arguments(RUBY_LIBARG NATIVE_COMMAND "${RUBY_LIBARG}")

  target_include_directories(mod_rb PRIVATE
      "${HTTPD_INCLUDEDIR}" "${APR_INCLUDEDIR}" "${APU_INCLUDEDIR}")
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

# Per-vhost apps, findings 5a and 5b: a test build of the module that prints
# each server's settings and a hash of each variable's value
# (test/config/mod_rb_test.c, which includes mod_rb.c). Not installed. The
# release check's passenv and vhostapp steps run it.
add_library(mod_rb_test MODULE test/config/mod_rb_test.c)
get_target_property(MODRB_SOURCES mod_rb SOURCES)
list(REMOVE_ITEM MODRB_SOURCES src/mod_rb.c)
target_sources(mod_rb_test PRIVATE ${MODRB_SOURCES})
foreach(prop INCLUDE_DIRECTORIES LINK_DIRECTORIES LINK_LIBRARIES)
  get_target_property(value mod_rb ${prop})
  if(value)
    set_property(TARGET mod_rb_test PROPERTY ${prop} "${value}")
  endif()
endforeach()
if(NOT WIN32)
  target_link_options(mod_rb_test PRIVATE ${RUBY_LIBARG})
endif()
set_target_properties(mod_rb_test PROPERTIES PREFIX "" SUFFIX ".so")
add_dependencies(mod_rb_test modrb_revision)
# Its supervisor's clock can be made faster (app_sup_linux.c), and a watcher's
# pipe smaller (app_sup_win.c).
target_compile_definitions(mod_rb_test PRIVATE MODRB_SUP_TEST)
# A watcher that hangs, for the supervisor's tests (test/supervisor/windows.rb).
if(WIN32)
  add_executable(modrb_watch_stand_in test/supervisor/stand_in.c)
endif()

# Per-vhost apps, finding 3: the wire codec's tests. Plain C, wire.c only;
# not installed. The release check's wire step runs it.
add_executable(modrb_wire_test test/wire/wire_test.c src/wire.c src/wire.h)
target_include_directories(modrb_wire_test PRIVATE "${CMAKE_SOURCE_DIR}/src")

# Per-vhost apps, finding 4b: the app process. One Ruby process per vhost app.
# It links the core (req_queue.c, rb_vm.c, rb_rack.c) and the wire codec
# unchanged, plus the host's own files. app_abort.c, output.c, req_view.c and
# host_httpd.c are NOT linked: host_proc.c and host_view.c supply what the core
# asks of its host. No httpd. Installed beside mod_rb.so, where mod_rb looks for
# it (app_proc.c).
add_executable(modrb_host
    src/host_main.c src/host_conn.c src/host_proc.c src/host_view.c
    src/host_input.c src/log_entry.c src/wire_sock.c src/wire.c src/req_queue.c
    src/rb_vm.c src/rb_rack.c src/host.h src/log_entry.h src/modrb_core.h src/wire.h src/wire_sock.h
    src/rb_internal.h src/version.h)

add_dependencies(modrb_host modrb_revision)
target_include_directories(modrb_host PRIVATE
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_BINARY_DIR}"
    "${RUBY_HDR_DIR}" "${RUBY_ARCH_HDR_DIR}")

if(WIN32)
  # httpd bundles APR on Windows, so modrb_core.h's APR headers are in the
  # httpd include dir; the host includes no httpd header from it (the boundary
  # step checks that).
  target_include_directories(modrb_host PRIVATE "${HTTPD_ROOT}/include")
  target_link_directories(modrb_host PRIVATE "${HTTPD_ROOT}/lib")
  target_link_libraries(modrb_host PRIVATE
      libapr-1.lib libaprutil-1.lib ws2_32.lib
      "${RUBY_LIB_DIR}/${RUBY_IMPLIB}")
  install(TARGETS modrb_host RUNTIME DESTINATION "${HTTPD_ROOT}/modules")
else()
  # The APR and APR-util this httpd was built with, which need not be the
  # system's: the files its own config scripts name, and a run path to them
  # unless the loader looks there anyway. The run path is given as Ruby's is
  # (RUBY_LIBARG) and before it, and CMake adds none that install would remove.
  set(MODRB_APR_LIBS)
  set(MODRB_APR_RPATH)
  set(MODRB_SYSTEM_DIRS)
  foreach(dir ${CMAKE_C_IMPLICIT_LINK_DIRECTORIES})
    get_filename_component(dir "${dir}" REALPATH)
    list(APPEND MODRB_SYSTEM_DIRS "${dir}")
  endforeach()
  foreach(lib APR APU)
    execute_process(COMMAND ${APXS_EXECUTABLE} -q ${lib}_CONFIG
                    OUTPUT_VARIABLE config
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    execute_process(COMMAND "${config}" --link-ld
                    OUTPUT_VARIABLE flags
                    RESULT_VARIABLE failed
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(failed)
      message(FATAL_ERROR "apxs -q ${lib}_CONFIG gives \"${config}\", which "
                          "doesn't run (${failed}). Install the development "
                          "files of the APR and APR-util httpd was built with.")
    endif()
    separate_arguments(flags UNIX_COMMAND "${flags}")
    set(names ${flags})
    set(dirs ${flags})
    list(FILTER names INCLUDE REGEX "^-l")
    list(FILTER dirs INCLUDE REGEX "^-L")
    list(TRANSFORM names REPLACE "^-l" "")
    list(TRANSFORM dirs REPLACE "^-L" "")
    set(only)
    if(dirs)
      set(only NO_DEFAULT_PATH)
    endif()
    unset(MODRB_${lib}_LIBRARY CACHE) # another httpd may have been given
    find_library(MODRB_${lib}_LIBRARY NAMES ${names} PATHS ${dirs} ${only})
    if(NOT MODRB_${lib}_LIBRARY)
      message(FATAL_ERROR "${config} --link-ld names ${names} in ${dirs}, and "
                          "there is no such library.")
    endif()
    message(STATUS "httpd's ${lib}: ${MODRB_${lib}_LIBRARY}")
    list(APPEND MODRB_APR_LIBS "${MODRB_${lib}_LIBRARY}")
    get_filename_component(dir "${MODRB_${lib}_LIBRARY}" DIRECTORY)
    get_filename_component(real "${dir}" REALPATH)
    if(NOT real IN_LIST MODRB_SYSTEM_DIRS)
      list(APPEND MODRB_APR_RPATH "LINKER:-rpath,${dir}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES MODRB_APR_RPATH)

  target_include_directories(modrb_host PRIVATE
      "${APR_INCLUDEDIR}" "${APU_INCLUDEDIR}")
  target_link_options(modrb_host PRIVATE ${MODRB_APR_RPATH} ${RUBY_LIBARG})
  target_link_libraries(modrb_host PRIVATE ${MODRB_APR_LIBS})
  set_target_properties(modrb_host PROPERTIES SKIP_BUILD_RPATH TRUE)
  install(TARGETS modrb_host RUNTIME DESTINATION "${HTTPD_LIBEXECDIR}")
endif()

# Per-vhost apps, finding 6: modrb_watch, the small program that starts a vhost
# app's modrb_host and starts it again, and writes its log lines; plain C, no
# Ruby, httpd or APR: the rules in watch.c, the platform's part beside it. Linux and Windows. Installed beside
# mod_rb.so too. modrb_watch_test is the same with a faster clock, for its tests
# (test/watch/rows.rb); not installed.
if(WIN32)
  set(MODRB_WATCH_OS src/watch_win.c)
  set(MODRB_WATCH_DIR "${HTTPD_ROOT}/modules")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(MODRB_WATCH_OS src/watch_linux.c)
  set(MODRB_WATCH_DIR "${HTTPD_LIBEXECDIR}")
endif()
if(MODRB_WATCH_OS)
  foreach(target modrb_watch modrb_watch_test)
    add_executable(${target} src/watch.c src/watch_out.c src/log_entry.c
                             ${MODRB_WATCH_OS} src/watch.h src/watch_os.h
                             src/log_entry.h)
    if(WIN32)
      target_link_libraries(${target} PRIVATE ws2_32.lib)
    endif()
  endforeach()
  target_compile_definitions(modrb_watch_test PRIVATE MODRB_WATCH_TEST)
  install(TARGETS modrb_watch RUNTIME DESTINATION "${MODRB_WATCH_DIR}")
endif()

# Finding 52: modrb_host with thread creations and allocations that fail on
# request (test/host/host_fail.c, which includes host_main.c and host_conn.c).
# Not installed. The release check's host step runs it.
get_target_property(MODRB_HOST_SOURCES modrb_host SOURCES)
list(REMOVE_ITEM MODRB_HOST_SOURCES src/host_main.c src/host_conn.c)
add_executable(modrb_host_fail test/host/host_fail.c ${MODRB_HOST_SOURCES})
add_dependencies(modrb_host_fail modrb_revision)
foreach(prop INCLUDE_DIRECTORIES LINK_DIRECTORIES LINK_OPTIONS LINK_LIBRARIES)
  get_target_property(val modrb_host ${prop})
  if(val)
    set_target_properties(modrb_host_fail PROPERTIES ${prop} "${val}")
  endif()
endforeach()

# Per-vhost apps, finding 4b: the modrb_host tests' client. It speaks the wire
# protocol over AF_UNIX (wire_sock.c) and reads the codec's frames (wire.c);
# plain C plus modrb_core.h's constants - no Ruby, no httpd, and no APR link
# (it calls no APR function, it only needs the headers). Not installed. The
# release check's host step runs it.
add_executable(modrb_host_test
    test/host/host_test.c src/wire_sock.c src/wire.c
    src/host.h src/modrb_core.h src/wire.h src/wire_sock.h src/version.h)
add_dependencies(modrb_host_test modrb_revision)
target_include_directories(modrb_host_test PRIVATE
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_BINARY_DIR}")
if(WIN32)
  target_include_directories(modrb_host_test PRIVATE "${HTTPD_ROOT}/include")
  target_link_libraries(modrb_host_test PRIVATE ws2_32.lib)
else()
  target_include_directories(modrb_host_test PRIVATE
      "${APR_INCLUDEDIR}" "${APU_INCLUDEDIR}")
endif()
