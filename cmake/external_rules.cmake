# Copyright 2018 Google
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Returns a positive logical core count for CMake --parallel builds.
function(firebase_get_parallel_job_count OUT_VAR)
  cmake_host_system_information(
    RESULT _firebase_cpu_count QUERY NUMBER_OF_LOGICAL_CORES)
  if(NOT _firebase_cpu_count OR _firebase_cpu_count LESS 1)
    set(_firebase_cpu_count 4)
  endif()
  set(${OUT_VAR} "${_firebase_cpu_count}" PARENT_SCOPE)
endfunction()

# Redacts HTTP Authorization headers and any GITHUB_TOKEN value before printing
# subproject logs in fatal error diagnostics.
function(firebase_redact_secrets IN_TEXT OUT_VAR)
  set(_redacted "${IN_TEXT}")
  if(DEFINED ENV{GITHUB_TOKEN} AND NOT "$ENV{GITHUB_TOKEN}" STREQUAL "")
    string(REPLACE "$ENV{GITHUB_TOKEN}" "<REDACTED>" _redacted "${_redacted}")
  endif()
  string(REGEX REPLACE
    "[Aa][Uu][Tt][Hh][Oo][Rr][Ii][Zz][Aa][Tt][Ii][Oo][Nn]:[^\r\n]*"
    "Authorization: <REDACTED>"
    _redacted "${_redacted}")
  set(${OUT_VAR} "${_redacted}" PARENT_SCOPE)
endfunction()

# Builds a sanitized environment prefix for host-only nested CMake invocations
# (external source downloads and cross-compile host flatc) so target compiler
# variables do not leak into host steps while preserving essential host paths,
# macOS developer tools, ccache paths, policy floor, and optional network vars.
#
# Usage:
#   firebase_build_clean_env_command(<OUT_VAR> [FORWARD_NETWORK])
function(firebase_build_clean_env_command OUT_VAR)
  cmake_parse_arguments(_env "FORWARD_NETWORK" "" "" ${ARGN})

  set(_policy_version_minimum "")
  if(DEFINED CMAKE_POLICY_VERSION_MINIMUM AND
     NOT "${CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    set(_policy_version_minimum "${CMAKE_POLICY_VERSION_MINIMUM}")
  elseif(DEFINED ENV{CMAKE_POLICY_VERSION_MINIMUM} AND
         NOT "$ENV{CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    set(_policy_version_minimum "$ENV{CMAKE_POLICY_VERSION_MINIMUM}")
  endif()

  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
    set(_env_cmd
      "${CMAKE_COMMAND}" -E env
      --unset=CC
      --unset=CXX
      --unset=CFLAGS
      --unset=CXXFLAGS
      --unset=LDFLAGS
      --unset=ANDROID_NDK
      --unset=CMAKE_GENERATOR
      --unset=CMAKE_TOOLCHAIN_FILE
      --unset=CMAKE_GENERATOR_PLATFORM
      --unset=CMAKE_GENERATOR_TOOLSET
      --unset=CMAKE_GENERATOR_INSTANCE)
    if(NOT "${_policy_version_minimum}" STREQUAL "")
      list(APPEND _env_cmd
        "CMAKE_POLICY_VERSION_MINIMUM=${_policy_version_minimum}")
    endif()
    set(${OUT_VAR} "${_env_cmd}" PARENT_SCOPE)
    return()
  endif()

  set(_env_cmd env -i "PATH=$ENV{PATH}")
  set(_passthrough_vars HOME TMPDIR DEVELOPER_DIR CCACHE_DIR)
  if(_env_FORWARD_NETWORK)
    list(APPEND _passthrough_vars
      http_proxy https_proxy HTTP_PROXY HTTPS_PROXY
      no_proxy NO_PROXY ALL_PROXY all_proxy
      SSL_CERT_FILE SSL_CERT_DIR CURL_CA_BUNDLE
      GIT_SSL_CAINFO XDG_CONFIG_HOME)
  endif()

  foreach(_var IN LISTS _passthrough_vars)
    if(DEFINED ENV{${_var}} AND NOT "$ENV{${_var}}" STREQUAL "")
      list(APPEND _env_cmd "${_var}=$ENV{${_var}}")
    endif()
  endforeach()

  if(NOT "${_policy_version_minimum}" STREQUAL "")
    list(APPEND _env_cmd
      "CMAKE_POLICY_VERSION_MINIMUM=${_policy_version_minimum}")
  endif()

  set(${OUT_VAR} "${_env_cmd}" PARENT_SCOPE)
endfunction()

# Executes a CMake build of the external dependencies, which will pull them
# as ExternalProjects, under an "external" subdirectory.
function(download_external_sources)
  file(MAKE_DIRECTORY ${PROJECT_BINARY_DIR}/external)

  # Run the download-only subbuild in a clean host environment that preserves
  # PATH, HOME, TMPDIR, DEVELOPER_DIR, CCACHE_DIR, policy floor, and network
  # proxy / TLS certificate variables.
  firebase_build_clean_env_command(ENV_COMMAND FORWARD_NETWORK)

  if(IOS)
    set(external_platform "IOS")
  elseif(ANDROID)
    set(external_platform "ANDROID")
  else()
    set(external_platform "DESKTOP")
  endif()

  # Set variables to indicate if local versions of third party libraries should
  # be used instead of downloading them.
  function(check_use_local_directory NAME)
    if (EXISTS ${${NAME}_SOURCE_DIR})
      set(DOWNLOAD_${NAME} OFF PARENT_SCOPE)
    else()
      set(DOWNLOAD_${NAME} ON PARENT_SCOPE)
    endif()
  endfunction()
  check_use_local_directory(BORINGSSL)
  check_use_local_directory(CURL)
  check_use_local_directory(FLATBUFFERS)
  check_use_local_directory(ZLIB)
  check_use_local_directory(FIREBASE_IOS_SDK)

  if(FIREBASE_CPP_BUILD_TESTS OR FIREBASE_CPP_BUILD_STUB_TESTS)
    set(FIREBASE_DOWNLOAD_GTEST ON)
  else()
    set(FIREBASE_DOWNLOAD_GTEST OFF)
  endif()

  # If a GITHUB_TOKEN is present, use it for all external project downloads.
  # This will prevent GitHub runners from being throttled by GitHub.
  if(DEFINED ENV{GITHUB_TOKEN})
    set(EXTERNAL_PROJECT_HTTP_HEADER "Authorization: token $ENV{GITHUB_TOKEN}")
    message("Adding GITHUB_TOKEN header to ExternalProject downloads.")
  else()
    set(EXTERNAL_PROJECT_HTTP_HEADER "")
  endif()

  firebase_get_parallel_job_count(_firebase_cpu_count)

  set(_download_configure_args
    -G "${CMAKE_GENERATOR}"
    "-DCMAKE_INSTALL_PREFIX=${FIREBASE_INSTALL_DIR}"
    "-DFIREBASE_DOWNLOAD_DIR=${FIREBASE_DOWNLOAD_DIR}"
    "-DFIREBASE_EXTERNAL_PLATFORM=${external_platform}"
    "-DFIREBASE_TARGET_WINDOWS=${WIN32}"
    "-DDOWNLOAD_BORINGSSL=${DOWNLOAD_BORINGSSL}"
    "-DDOWNLOAD_CURL=${DOWNLOAD_CURL}"
    "-DDOWNLOAD_FLATBUFFERS=${DOWNLOAD_FLATBUFFERS}"
    "-DDOWNLOAD_GOOGLETEST=${FIREBASE_DOWNLOAD_GTEST}"
    "-DDOWNLOAD_ZLIB=${DOWNLOAD_ZLIB}"
    "-DDOWNLOAD_FIREBASE_IOS_SDK=${DOWNLOAD_FIREBASE_IOS_SDK}"
    "-DEXTERNAL_PROJECT_HTTP_HEADER=${EXTERNAL_PROJECT_HTTP_HEADER}"
    "-DFIREBASE_CPP_BUILD_TESTS=${FIREBASE_CPP_BUILD_TESTS}"
    "-DFIREBASE_CPP_BUILD_STUB_TESTS=${FIREBASE_CPP_BUILD_STUB_TESTS}"
    "-DFIRESTORE_DEP_SOURCE=${FIRESTORE_DEP_SOURCE}")
  if(CMAKE_MAKE_PROGRAM)
    list(APPEND _download_configure_args
      "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}")
  endif()

  execute_process(
    COMMAND
      ${ENV_COMMAND} "${CMAKE_COMMAND}"
      ${_download_configure_args}
      "${PROJECT_SOURCE_DIR}/cmake/external"
    OUTPUT_FILE "${PROJECT_BINARY_DIR}/external/output_cmake_config.txt"
    ERROR_VARIABLE _ext_cfg_err
    RESULT_VARIABLE _ext_cfg_rc
    WORKING_DIRECTORY "${PROJECT_BINARY_DIR}/external"
  )
  if(NOT _ext_cfg_rc EQUAL 0)
    set(_ext_cfg_out "")
    if(EXISTS "${PROJECT_BINARY_DIR}/external/output_cmake_config.txt")
      file(READ "${PROJECT_BINARY_DIR}/external/output_cmake_config.txt" _ext_cfg_out)
    endif()
    firebase_redact_secrets("${_ext_cfg_out}" _ext_cfg_out)
    firebase_redact_secrets("${_ext_cfg_err}" _ext_cfg_err)
    message(FATAL_ERROR
      "External dependency configure failed (${_ext_cfg_rc}):\n${_ext_cfg_out}\n${_ext_cfg_err}")
  endif()

  execute_process(
    COMMAND
      ${ENV_COMMAND} "${CMAKE_COMMAND}" --build .
      --parallel "${_firebase_cpu_count}"
    OUTPUT_FILE "${PROJECT_BINARY_DIR}/external/output_cmake_build.txt"
    ERROR_VARIABLE _ext_bld_err
    RESULT_VARIABLE _ext_bld_rc
    WORKING_DIRECTORY "${PROJECT_BINARY_DIR}/external"
  )
  if(NOT _ext_bld_rc EQUAL 0)
    set(_ext_bld_out "")
    if(EXISTS "${PROJECT_BINARY_DIR}/external/output_cmake_build.txt")
      file(READ "${PROJECT_BINARY_DIR}/external/output_cmake_build.txt" _ext_bld_out)
    endif()
    firebase_redact_secrets("${_ext_bld_out}" _ext_bld_out)
    firebase_redact_secrets("${_ext_bld_err}" _ext_bld_err)
    message(FATAL_ERROR
      "External dependency download failed (${_ext_bld_rc}):\n${_ext_bld_out}\n${_ext_bld_err}")
  endif()

  # On desktop, make a few tweaks to the downloaded files.
  if(NOT ANDROID AND NOT IOS)
    if (FIREBASE_USE_BORINGSSL)
      # CMake's find_package(OpenSSL) doesn't quite work right with BoringSSL
      # unless the header file contains OPENSSL_VERSION_NUMBER.
      file(READ ${PROJECT_BINARY_DIR}/external/src/boringssl/src/include/openssl/opensslv.h TMP_HEADER_CONTENTS)
      if (NOT TMP_HEADER_CONTENTS MATCHES OPENSSL_VERSION_NUMBER)
        file(APPEND ${PROJECT_BINARY_DIR}/external/src/boringssl/src/include/openssl/opensslv.h
        "\n#ifndef OPENSSL_VERSION_NUMBER\n# define OPENSSL_VERSION_NUMBER  0x10010107L\n#endif\n")
      endif()
      # Also add an #include <stdlib.h> since openssl has it and boringssl
      # doesn't, and some of our code depends on the transitive dependency (this
      # is a bug).
      file(READ ${PROJECT_BINARY_DIR}/external/src/boringssl/src/include/openssl/rand.h TMP_HEADER2_CONTENTS)
      if (NOT TMP_HEADER2_CONTENTS MATCHES "<stdlib.h>")
        file(APPEND ${PROJECT_BINARY_DIR}/external/src/boringssl/src/include/openssl/rand.h
        "\n#include <stdlib.h>\n")
      endif()
    endif()
  endif()
endfunction()

# Builds external dependencies that must exist before downstream find_package()
# calls (currently BoringSSL on desktop). Runs in the active target environment
# so sysroot, DEVELOPER_DIR, sanitizer, and ccache settings remain intact.
function(build_external_dependencies)
  message(STATUS "CMake generator: ${CMAKE_GENERATOR}")
  message(STATUS "CMake generator platform: ${CMAKE_GENERATOR_PLATFORM}")
  message(STATUS "CMake toolchain file: ${CMAKE_TOOLCHAIN_FILE}")

  set(CMAKE_SUB_CONFIGURE_OPTIONS -G "${CMAKE_GENERATOR}")
  set(CMAKE_SUB_BUILD_OPTIONS)

  if(CMAKE_GENERATOR_PLATFORM)
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS -A "${CMAKE_GENERATOR_PLATFORM}")
  endif()
  if(CMAKE_GENERATOR_TOOLSET)
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS -T "${CMAKE_GENERATOR_TOOLSET}")
  endif()

  if(CMAKE_BUILD_TYPE)
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
      "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")
  endif()

  if(CMAKE_VERBOSE_MAKEFILE)
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
      "-DCMAKE_VERBOSE_MAKEFILE=${CMAKE_VERBOSE_MAKEFILE}")
  endif()

  if(DEFINED CMAKE_POLICY_VERSION_MINIMUM AND
     NOT "${CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
      "-DCMAKE_POLICY_VERSION_MINIMUM=${CMAKE_POLICY_VERSION_MINIMUM}")
  endif()

  if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
      "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
  endif()

  if(CMAKE_CROSSCOMPILING)
    if(CMAKE_SYSTEM_NAME)
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_SYSTEM_NAME=${CMAKE_SYSTEM_NAME}")
    endif()
    if(CMAKE_SYSTEM_PROCESSOR)
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}")
    endif()
  endif()

  if(NOT CMAKE_GENERATOR MATCHES "^Visual Studio")
    foreach(_tool_var IN ITEMS
        CMAKE_C_COMPILER
        CMAKE_C_COMPILER_ARG1
        CMAKE_CXX_COMPILER
        CMAKE_CXX_COMPILER_ARG1
        CMAKE_ASM_COMPILER
        CMAKE_C_COMPILER_TARGET
        CMAKE_CXX_COMPILER_TARGET
        CMAKE_SYSROOT
        CMAKE_AR
        CMAKE_RANLIB
        CMAKE_MAKE_PROGRAM)
      if(${_tool_var})
        list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
          "-D${_tool_var}=${${_tool_var}}")
      endif()
    endforeach()
  endif()

  foreach(_launcher_var IN ITEMS
      CMAKE_C_COMPILER_LAUNCHER
      CMAKE_CXX_COMPILER_LAUNCHER)
    if(${_launcher_var})
      string(REPLACE ";" "\\;" _launcher_esc "${${_launcher_var}}")
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-D${_launcher_var}=${_launcher_esc}")
    endif()
  endforeach()

  get_property(_firebase_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(_firebase_is_multi_config)
    if(CMAKE_BUILD_TYPE)
      list(APPEND CMAKE_SUB_BUILD_OPTIONS --config "${CMAKE_BUILD_TYPE}")
    else()
      list(APPEND CMAKE_SUB_BUILD_OPTIONS --config Release)
    endif()
  endif()

  if(NOT ANDROID AND NOT IOS AND FIREBASE_USE_BORINGSSL)
    file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/external/src/boringssl-build")
  endif()

  if(APPLE)
    if(CMAKE_OSX_ARCHITECTURES)
      string(REPLACE ";" "\\;" _osx_archs_esc "${CMAKE_OSX_ARCHITECTURES}")
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_OSX_ARCHITECTURES=${_osx_archs_esc}")
    endif()
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
    endif()
    if(CMAKE_OSX_SYSROOT)
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT}")
    endif()
  elseif(MSVC)
    if(MSVC_RUNTIME_LIBRARY_STATIC)
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_C_FLAGS_RELEASE=/MT"
        "-DCMAKE_CXX_FLAGS_RELEASE=/MT"
        "-DCMAKE_C_FLAGS_DEBUG=/MTd"
        "-DCMAKE_CXX_FLAGS_DEBUG=/MTd")
      if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
          "-DCMAKE_C_FLAGS=/MTd"
          "-DCMAKE_CXX_FLAGS=/MTd"
          "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDebug")
      else()
        list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
          "-DCMAKE_C_FLAGS=/MT"
          "-DCMAKE_CXX_FLAGS=/MT"
          "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded")
      endif()
    else()
      list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
        "-DCMAKE_C_FLAGS_RELEASE=/MD"
        "-DCMAKE_CXX_FLAGS_RELEASE=/MD"
        "-DCMAKE_C_FLAGS_DEBUG=/MDd"
        "-DCMAKE_CXX_FLAGS_DEBUG=/MDd")
      if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
          "-DCMAKE_C_FLAGS=/MDd"
          "-DCMAKE_CXX_FLAGS=/MDd"
          "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDebugDLL")
      else()
        list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
          "-DCMAKE_C_FLAGS=/MD"
          "-DCMAKE_CXX_FLAGS=/MD"
          "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL")
      endif()
    endif()
  elseif(UNIX AND NOT APPLE AND NOT ANDROID AND FIREBASE_USE_BORINGSSL)
    # Keep BoringSSL ABI-consistent with the Linux SDK build without passing
    # -DCMAKE_C_FLAGS / -DCMAKE_CXX_FLAGS CLI overrides that discard
    # CMAKE_TOOLCHAIN_FILE's CMAKE_<LANG>_FLAGS_INIT.
    get_directory_property(CURR_DIRECTORY_DEFS COMPILE_DEFINITIONS)
    if("${CURR_DIRECTORY_DEFS}" MATCHES "_GLIBCXX_USE_CXX11_ABI=0" OR
       "${CMAKE_CXX_FLAGS}" MATCHES "-D_GLIBCXX_USE_CXX11_ABI=0")
      set(SUBBUILD_USE_CXX11_ABI 0)
    else()
      set(SUBBUILD_USE_CXX11_ABI 1)
    endif()
    set(_boringssl_abi_include
      "${PROJECT_BINARY_DIR}/external/src/boringssl-build/firebase_linux_abi.cmake")
    file(WRITE "${_boringssl_abi_include}"
      "add_compile_definitions(_GLIBCXX_USE_CXX11_ABI=${SUBBUILD_USE_CXX11_ABI})\n")
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
      "-DCMAKE_PROJECT_BoringSSL_INCLUDE=${_boringssl_abi_include}")
  endif()

  if(DEFINED CMAKE_POSITION_INDEPENDENT_CODE)
    list(APPEND CMAKE_SUB_CONFIGURE_OPTIONS
      "-DCMAKE_POSITION_INDEPENDENT_CODE=${CMAKE_POSITION_INDEPENDENT_CODE}")
  endif()

  message(STATUS "Sub-configure options: ${CMAKE_SUB_CONFIGURE_OPTIONS}")
  message(STATUS "Sub-build options: ${CMAKE_SUB_BUILD_OPTIONS}")

  if(NOT ANDROID AND NOT IOS)
    if(FIREBASE_USE_BORINGSSL)
      firebase_get_parallel_job_count(_firebase_cpu_count)

      execute_process(
        COMMAND
          "${CMAKE_COMMAND}" -DOPENSSL_NO_ASM=TRUE
          ${CMAKE_SUB_CONFIGURE_OPTIONS}
          ../boringssl
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}/external/src/boringssl-build"
        RESULT_VARIABLE boringssl_configure_status
      )
      if(boringssl_configure_status AND NOT boringssl_configure_status EQUAL 0)
        message(FATAL_ERROR "BoringSSL configure failed: ${boringssl_configure_status}")
      endif()

      execute_process(
        COMMAND
          "${CMAKE_COMMAND}" --build . ${CMAKE_SUB_BUILD_OPTIONS}
          --parallel "${_firebase_cpu_count}"
          --target ssl crypto
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}/external/src/boringssl-build"
        RESULT_VARIABLE boringssl_build_status
      )
      if(boringssl_build_status AND NOT boringssl_build_status EQUAL 0)
        message(FATAL_ERROR "BoringSSL build failed: ${boringssl_build_status}")
      endif()

      file(INSTALL "${OPENSSL_CRYPTO_LIBRARY}" DESTINATION "${OPENSSL_ROOT_DIR}")
      file(INSTALL "${OPENSSL_SSL_LIBRARY}" DESTINATION "${OPENSSL_ROOT_DIR}")
    endif()
  endif()
endfunction()

# Populates directory variables for the given name to the location that name
# would be in after a call to download_external_sources, if the variable is
# not already a valid directory.
# Adds the source directory as a subdirectory if a CMakeLists file is found.
function(add_external_library NAME)
  cmake_parse_arguments(optional "" "BINARY_DIR" "" ${ARGN})

  if(optional_BINARY_DIR)
      set(BINARY_DIR "${optional_BINARY_DIR}")
  else()
      set(BINARY_DIR "${FIREBASE_BINARY_DIR}")
  endif()

  string(TOUPPER ${NAME} UPPER_NAME)
  if (NOT EXISTS ${${UPPER_NAME}_SOURCE_DIR})
    set(${UPPER_NAME}_SOURCE_DIR "${BINARY_DIR}/external/src/${NAME}")
    set(${UPPER_NAME}_SOURCE_DIR "${${UPPER_NAME}_SOURCE_DIR}" PARENT_SCOPE)
  endif()

  if (NOT EXISTS ${${UPPER_NAME}_BINARY_DIR})
    set(${UPPER_NAME}_BINARY_DIR "${${UPPER_NAME}_SOURCE_DIR}-build")
    set(${UPPER_NAME}_BINARY_DIR "${${UPPER_NAME}_BINARY_DIR}" PARENT_SCOPE)
  endif()

  message(STATUS "add_ext... ${UPPER_NAME}_SOURCE_DIR: ${${UPPER_NAME}_SOURCE_DIR}")
  message(STATUS "add_ext... ${UPPER_NAME}_BINARY_DIR: ${${UPPER_NAME}_BINARY_DIR}")

  if (EXISTS "${${UPPER_NAME}_SOURCE_DIR}/CMakeLists.txt")
    add_subdirectory(${${UPPER_NAME}_SOURCE_DIR} ${${UPPER_NAME}_BINARY_DIR}
            EXCLUDE_FROM_ALL)
  elseif (EXISTS "${${UPPER_NAME}_SOURCE_DIR}/src/CMakeLists.txt")
    add_subdirectory(${${UPPER_NAME}_SOURCE_DIR}/src ${${UPPER_NAME}_BINARY_DIR}
            EXCLUDE_FROM_ALL)
  endif()
endfunction()

# Copies a variable definition from a subdirectory into the parent scope
macro(copy_subdirectory_definition DIRECTORY VARIABLE)
  get_directory_property(
    ${VARIABLE}
    DIRECTORY ${DIRECTORY}
    DEFINITION ${VARIABLE}
  )
endmacro()
