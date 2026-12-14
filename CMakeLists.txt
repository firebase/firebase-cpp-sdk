# Copyright 2018 Google LLC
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

# Top level CMake file that defines the entire Firebase C++ SDK build.

cmake_minimum_required(VERSION 3.22)

# CMake 4.0 removed compatibility with cmake_minimum_required(VERSION < 3.5).
# Transitive Firestore dependencies (c-ares, snappy, nanopb) still declare
# versions below 3.5. Default the directory-scoped compatibility floor to 3.5
# on CMake 4+ unless the caller supplied an explicit value (safe range:
# 3.5..3.26; >= 3.27 activates CMP0148 NEW and removes FindPythonInterp).
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0)
  if(DEFINED CMAKE_POLICY_VERSION_MINIMUM AND
     NOT "${CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    set(_firebase_policy_version_minimum "${CMAKE_POLICY_VERSION_MINIMUM}")
  elseif(DEFINED ENV{CMAKE_POLICY_VERSION_MINIMUM} AND
         NOT "$ENV{CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    set(_firebase_policy_version_minimum "$ENV{CMAKE_POLICY_VERSION_MINIMUM}")
  else()
    set(_firebase_policy_version_minimum "3.5")
  endif()
  set(CMAKE_POLICY_VERSION_MINIMUM "${_firebase_policy_version_minimum}")
  unset(_firebase_policy_version_minimum)
endif()

set (CMAKE_CXX_STANDARD 17)
set (CMAKE_CXX_STANDARD_REQUIRED YES)  # Don't fall back to an earlier version.

# Turn on virtual folders for visual studio
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# Top level option that determines the default behavior of the include options
# below. Useful for turning off all at once, and then turning on a specific one.
option(FIREBASE_INCLUDE_LIBRARY_DEFAULT
       "Should each library be included by default." ON)
# Different options to enable/disable each library being included during
# configuration.
option(FIREBASE_INCLUDE_ANALYTICS
       "Include the Google Analytics for Firebase library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_APP_CHECK
       "Include the Firebase App Check library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_AUTH "Include the Firebase Authentication library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_DATABASE
       "Include the Firebase Realtime Database library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_FIRESTORE
       "Include the Cloud Firestore library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_FUNCTIONS
       "Include the Cloud Functions for Firebase library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_UMP "Include the UMP library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_INSTALLATIONS
       "Include the Firebase Installations library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_MESSAGING
       "Include the Firebase Cloud Messaging library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_REMOTE_CONFIG
       "Include the Firebase Remote Config library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})
option(FIREBASE_INCLUDE_STORAGE
       "Include the Cloud Storage for Firebase library."
       ${FIREBASE_INCLUDE_LIBRARY_DEFAULT})

option(FIREBASE_CPP_BUILD_TESTS
       "Enable the Firebase C++ Build Tests." OFF)
option(FIREBASE_CPP_BUILD_STUB_TESTS
       "Enable the Firebase C++ Build Stub Tests." OFF)
option(FIREBASE_FORCE_FAKE_SECURE_STORAGE
       "Disable use of platform secret store and use fake impl." OFF)
option(FIREBASE_CPP_BUILD_PACKAGE
       "Bundle the Firebase C++ libraries into a zip file." OFF)
option(FIREBASE_CPP_USE_PRIOR_GRADLE_BUILD
       "When building with Gradle, use the previously built libraries." OFF)
option(FIREBASE_USE_BORINGSSL
       "Build against BoringSSL instead of using your system's OpenSSL." OFF)
option(FIREBASE_USE_LINUX_CXX11_ABI
       "Build Linux SDK using the C++11 ABI instead of the legacy ABI." OFF)

# This should only be enabled by the GitHub Action build script.
option(FIREBASE_GITHUB_ACTION_BUILD
       "Indicates that this build was created from a GitHub Action" OFF)

# Defaults to the environment variable of the same name, which the CI
# workflows set, so the check reaches CMake however it is launched (build
# scripts, Gradle, Xcode). See cmake/exit_time_destructors.cmake.
set(firebase_werror_exit_time_destructors_default OFF)
if("$ENV{FIREBASE_CPP_WERROR_EXIT_TIME_DESTRUCTORS}")
  set(firebase_werror_exit_time_destructors_default ON)
endif()
option(FIREBASE_CPP_WERROR_EXIT_TIME_DESTRUCTORS
       "Treat exit-time destructors in SDK libraries as errors (Clang only)."
       ${firebase_werror_exit_time_destructors_default})

option(FIREBASE_QUICK_TEST
       "Enable quick tests will skip tests which requires access to the SECRET" OFF)

find_program(FIREBASE_PYTHON_EXECUTABLE
  NAMES python3 python
  DOC "The Python interpreter to use, such as one from a venv"
  REQUIRED
)

set(FIREBASE_XCODE_TARGET_FORMAT "frameworks" CACHE STRING
                                 "Format to output, 'frameworks' or 'libraries'")

# Define this directory to be the root of the C++ SDK, which the libraries can
# then refer to.
set(FIREBASE_CPP_SDK_ROOT_DIR ${CMAKE_CURRENT_LIST_DIR})

project (firebase NONE)

set(CMAKE_Swift_LANGUAGE_VERSION 6.2)

enable_language(C)
enable_language(CXX)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR CMAKE_SYSTEM_NAME STREQUAL "tvOS")
  enable_language(Swift)
endif()

if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
  find_program(CCACHE_PROGRAM ccache)
  if (CCACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}" CACHE STRING "Compiler launcher for C")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}" CACHE STRING "Compiler launcher for CXX")
  endif()
endif()

list(INSERT CMAKE_MODULE_PATH 0 ${CMAKE_CURRENT_LIST_DIR}/cmake)
include(external_rules)
include(cpp_pack)
include(exit_time_destructors)

if(FIREBASE_CPP_BUILD_TESTS OR FIREBASE_CPP_BUILD_STUB_TESTS)
  enable_testing()
  include(test_rules)
  # Copy the custom CTest file into the binary directory, so that it is used.
  configure_file(${CMAKE_CURRENT_LIST_DIR}/cmake/CTestCustom.cmake
               ${CMAKE_BINARY_DIR})
endif()

if(PLATFORM STREQUAL TVOS OR PLATFORM STREQUAL SIMULATOR_TVOS OR CMAKE_SYSTEM_NAME STREQUAL "tvOS")
  #  UMP is not supported on tvOS.
  set(FIREBASE_INCLUDE_UMP OFF)
endif()

# CMake 3.14+ native iOS support sets CMAKE_SYSTEM_NAME to iOS, 3.21+ for tvOS
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR CMAKE_SYSTEM_NAME STREQUAL "tvOS")
  if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "Minimum OS X deployment version")
  endif()
  set(IOS ON CACHE BOOL "")
  set(FIREBASE_IOS_BUILD ON CACHE BOOL "")
endif()

# Occasionally ANDROID is not being set correctly when invoked by gradle, so
# set it manually if ANDROID_NDK has been defined.
if(DEFINED ANDROID_NDK)
  set(ANDROID ON)
endif()

if(NOT ANDROID AND NOT IOS)
  set(DESKTOP ON)
else()
  set(DESKTOP OFF)
endif()

# For OSX, if the architectures we are building for do not match the current
# host, treat it as cross-compiling.
if(DESKTOP AND APPLE)
  if(CMAKE_OSX_ARCHITECTURES AND
     NOT "${CMAKE_OSX_ARCHITECTURES}" MATCHES "${CMAKE_HOST_SYSTEM_PROCESSOR}")
    message("Cross-compiling ENABLED")
    set(CMAKE_CROSSCOMPILING ON CACHE BOOL "" FORCE)
  endif()
endif()

if(APPLE)
  # For iOS and macOS, disable nullability completeness warning, as it makes the
  # build output for our Objective-C++ files much too verbose.
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-nullability-completeness")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-nullability-completeness")
  # On Apple platforms, disable the target os macros, as they cause problems with zlib
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-define-target-os-macros")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-define-target-os-macros")
  if(DESKTOP)
    # Mac desktop Firestore build requires -Wno-deprecated-declarations
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-deprecated-declarations")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-deprecated-declarations")
  endif()
endif()

if(DESKTOP AND NOT MSVC AND NOT APPLE)
  # -Wno-maybe-uninitialized is GCC-only; Clang treats it as
  # -Wunknown-warning-option, which becomes a hard error under dependencies
  # that enable -Werror (leveldb, snappy, and Firestore/core).
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-maybe-uninitialized")
  endif()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-maybe-uninitialized")
  endif()
  if (FIREBASE_LINUX_USE_CXX11_ABI)
    add_definitions(-D_GLIBCXX_USE_CXX11_ABI=1)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -D_GLIBCXX_USE_CXX11_ABI=1")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -D_GLIBCXX_USE_CXX11_ABI=1")
  else()
    add_definitions(-D_GLIBCXX_USE_CXX11_ABI=0)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -D_GLIBCXX_USE_CXX11_ABI=0")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -D_GLIBCXX_USE_CXX11_ABI=0")
  endif()
endif()

if(FIREBASE_GITHUB_ACTION_BUILD)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DFIREBASE_GITHUB_ACTION_BUILD=1")
else()
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DFIREBASE_GITHUB_ACTION_BUILD=0")
endif()

# Set directories needed by the Firebase subprojects
# Directory to store generated files.
set(FIREBASE_GEN_FILE_DIR ${CMAKE_BINARY_DIR}/generated)

# Directory for any shared scripts.
set(FIREBASE_SCRIPT_DIR ${CMAKE_CURRENT_LIST_DIR})

if (MSVC)
  if (MSVC_RUNTIME_LIBRARY_STATIC)
    add_compile_options(
      $<$<CONFIG:>:/MT>
      $<$<CONFIG:Debug>:/MTd>
      $<$<CONFIG:Release>:/MT>
  )
  else()
    add_compile_options(
      $<$<CONFIG:>:/MD>
      $<$<CONFIG:Debug>:/MDd>
      $<$<CONFIG:Release>:/MD>
  )
  endif()
  # Disable constexpr mutex constructor to fix crashes on older vcruntimes.
  # See: https://github.com/microsoft/STL/issues/4730
  add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
endif()

# Set variables that are used by download_external_sources.
set(FIREBASE_SOURCE_DIR ${PROJECT_SOURCE_DIR})
set(FIREBASE_BINARY_DIR ${PROJECT_BINARY_DIR})
set(FIREBASE_INSTALL_DIR ${PROJECT_BINARY_DIR}/opt)
set(FIREBASE_DOWNLOAD_DIR ${PROJECT_BINARY_DIR}/downloads)

# Firestore is split into a public C++ component and the Firestore core, a
# non-public C++ API used for building other language bindings. Desktop
# platforms get the Firestore core from the CMake build in firebase-ios-sdk.
#
# Mobile platforms do not:
#
#   * Android uses the Android SDK via JNI and does not use the Firestore
#     core.
#   * iOS gets the Firestore core from the FirebaseFirestore CocoaPod and
#     does not build the core via CMake.
if(FIREBASE_INCLUDE_FIRESTORE AND DESKTOP)
  set(FIRESTORE_USE_EXTERNAL_CMAKE_BUILD ON)
endif()

# Disable compiling the Objective-C (and Swift) stuff from the
# firebase-ios-sdk since it's not needed and can sometimes fail to build.
set(FIRESTORE_INCLUDE_OBJC OFF CACHE BOOL "Disabled for the CPP SDK")

# Disable re2 build tests
set(RE2_BUILD_TESTING OFF CACHE BOOL "")

if(FIREBASE_CPP_USE_PRIOR_GRADLE_BUILD)
  # Gradle now adds a random hash to each separate NDK cmake build.
  # Scan the previously built directories to find the one containing app's header.
  set(header_to_scan_for "generated/app/src/include/firebase/version.h")
  set(prev_build_path "${CMAKE_BINARY_DIR}/../../../../../app/.cxx/${CMAKE_BUILD_TYPE}/*/${CMAKE_ANDROID_ARCH_ABI}")
  file(GLOB possible_prev_build_dirs "${prev_build_path}")
  # In case there are multiple matches, take the one with the newest timestamp.
  set(newest_timestamp 0)
  foreach(possible_prev_build_dir IN LISTS possible_prev_build_dirs)
    if(IS_DIRECTORY ${possible_prev_build_dir})
      if(EXISTS "${possible_prev_build_dir}/${header_to_scan_for}")
        # Check if it's newer than any other files.
        file(TIMESTAMP "${possible_prev_build_dir}/${header_to_scan_for}" timestamp "%s")
        if(${timestamp} GREATER ${newest_timestamp})
          set(APP_BINARY_DIR ${possible_prev_build_dir})
          set(newest_timestamp ${timestamp})
        endif()
      endif()
    endif()
  endforeach()
  if (IS_DIRECTORY "${APP_BINARY_DIR}")
    message(STATUS "Found previous Firebase App build in ${APP_BINARY_DIR}")
  else()
    message(FATAL_ERROR "Could not find previous Firebase App build under ${prev_build_path}")
  endif()
  set(FIRESTORE_SOURCE_DIR ${APP_BINARY_DIR}/external/src/firestore)
else()
  # Run the CMake build logic that will download all the external dependencies.
  message(STATUS "Downloading external project dependencies...")
  download_external_sources()
  message(STATUS "Download complete.")

  set(FIRESTORE_SOURCE_DIR ${FIREBASE_BINARY_DIR}/external/src/firestore)
endif()

if(DESKTOP)
  # Use the static versions of the OpenSSL libraries.
  set(OPENSSL_USE_STATIC_LIBS TRUE)
  if (MSVC)
    # Get the correct version of the OpenSSL libraries based on building for MT.
    if ("${CMAKE_CXX_FLAGS_DEBUG}" MATCHES "/MTd" OR
        "${CMAKE_CXX_FLAGS_RELEASE}" MATCHES "/MT")
      set(OPENSSL_MSVC_STATIC_RT TRUE)
    else()
      set(OPENSSL_MSVC_STATIC_RT FALSE)
    endif()
  endif()

  if(FIREBASE_USE_BORINGSSL)
    # Use BoringSSL instead of OpenSSL.
    set(BORINGSSL_ROOT_DIR ${PROJECT_BINARY_DIR}/external/src/boringssl CACHE STRING "" FORCE)
    set(BORINGSSL_BINARY_DIR ${PROJECT_BINARY_DIR}/external/src/boringssl-build CACHE STRING "" FORCE)
    set(OPENSSL_ROOT_DIR ${BORINGSSL_ROOT_DIR}/src CACHE STRING "" FORCE)

    # The call below to build_external_dependencies will make sure that these
    # libraries exist before the libraries are imported via add_library.
    get_property(_firebase_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_firebase_is_multi_config)
      if(CMAKE_BUILD_TYPE)
        set(BORINGSSL_LIB_SUBDIR "/${CMAKE_BUILD_TYPE}")
      else()
        set(BORINGSSL_LIB_SUBDIR "/Release")
      endif()
    else()
      set(BORINGSSL_LIB_SUBDIR "")
    endif()
    if(MSVC)
      set(OPENSSL_SSL_LIBRARY "${BORINGSSL_BINARY_DIR}${BORINGSSL_LIB_SUBDIR}/ssl.lib" CACHE FILEPATH "" FORCE)
      set(OPENSSL_CRYPTO_LIBRARY "${BORINGSSL_BINARY_DIR}${BORINGSSL_LIB_SUBDIR}/crypto.lib" CACHE FILEPATH "" FORCE)
    else()
      set(OPENSSL_SSL_LIBRARY "${BORINGSSL_BINARY_DIR}${BORINGSSL_LIB_SUBDIR}/libssl.a" CACHE FILEPATH "" FORCE)
      set(OPENSSL_CRYPTO_LIBRARY "${BORINGSSL_BINARY_DIR}${BORINGSSL_LIB_SUBDIR}/libcrypto.a" CACHE FILEPATH "" FORCE)
    endif()
    unset(_firebase_is_multi_config)
  endif()
endif()


if(DESKTOP)
  message(STATUS "Building external project dependencies...")
  build_external_dependencies()
  message(STATUS "Build of external project dependencies complete.")
  
  if(FIREBASE_USE_BORINGSSL)
    set(OPENSSL_FOUND TRUE CACHE BOOL "" FORCE)
    set(OPENSSL_NO_ASM TRUE)  # Force cross-platform BoringSSL, no ASM.
    set(OPENSSL_INCLUDE_DIR ${BORINGSSL_ROOT_DIR}/src/include CACHE PATH "" FORCE)
    set(OPENSSL_CRYPTO_LIBRARIES ${OPENSSL_CRYPTO_LIBRARY})
    set(OPENSSL_SSL_LIBRARIES ${OPENSSL_SSL_LIBRARY})
    set(OPENSSL_LIBRARIES ${OPENSSL_SSL_LIBRARIES} ${OPENSSL_CRYPTO_LIBRARIES})
    set(OPENSSL_VERSION '1.1.0' CACHE STRING "" FORCE)
  
    add_library(OpenSSL::SSL STATIC IMPORTED)
    add_library(OpenSSL::Crypto STATIC IMPORTED)
    set_target_properties(OpenSSL::SSL PROPERTIES
      IMPORTED_LOCATION "${OPENSSL_SSL_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES OpenSSL::Crypto
    )
  
    set_target_properties(OpenSSL::Crypto PROPERTIES
      IMPORTED_LOCATION "${OPENSSL_CRYPTO_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
    )
    # Now if we do find_package(OpenSSL) it should give us BoringSSL.
    find_package(OpenSSL)
  
    if(NOT "${OPENSSL_INCLUDE_DIR}" MATCHES boringssl OR
       NOT "${OPENSSL_SSL_LIBRARY}" MATCHES boringssl OR
       NOT "${OPENSSL_CRYPTO_LIBRARY}" MATCHES boringssl)
      message(FATAL_ERROR "BoringSSL was not configured correctly.\nINCLUDE_DIR=${OPENSSL_INCLUDE_DIR}\nSSL_LIBRARY=${OPENSSL_SSL_LIBRARY}\nCRYPTO_LIBRARY=${OPENSSL_CRYPTO_LIBRARY}")
    endif()
  else()
    # Don't use BoringSSL, use OpenSSL. If you are linking against the libraries directly
    # from source, you probably want this instead.
    #
    # If the find_package fails to find OpenSSL, set OPENSSL_ROOT_DIR to OpenSSL'S install
    # location on your system.
    find_package(OpenSSL REQUIRED)
  endif()
endif()

# Include Firestore's external build early to resolve conflicts on packages.
if(FIRESTORE_USE_EXTERNAL_CMAKE_BUILD)
  if(APPLE)
    # On Apple, set GRPC_BAZEL_BUILD to fix an issue with __thread.
    # Setting this define makes gRPC use pthread's thread-local storage
    # instead of GCC's.
    add_definitions(-DGRPC_BAZEL_BUILD=1)
  endif()
  set(FIRESTORE_BINARY_DIR ${FIRESTORE_SOURCE_DIR}-build)

  if(FIREBASE_CPP_BUILD_TESTS OR FIREBASE_CPP_BUILD_STUB_TESTS)
    set(FIREBASE_IOS_BUILD_TESTS ON
    CACHE BOOL "Force Firestore build tests to match")
  else()
    set(FIREBASE_IOS_BUILD_TESTS OFF
    CACHE BOOL "Force Firestore build tests to match")
  endif()

  # Disable Snappy's BMI2 optimizations for broader CPU compatibility.
  # BMI2 instructions cause Illegal Instruction crashes on older CPUs that don't support BMI2.
  set(SNAPPY_HAVE_BMI2 0 CACHE INTERNAL "Disable BMI2 for CPU compatibility" FORCE)

  # Mirror CMAKE_POLICY_VERSION_MINIMUM into the environment strictly across
  # Firestore's add_subdirectory() so its nested downloader inherits the floor
  # without leaking process env state to embedding add_subdirectory/FetchContent
  # consumers.
  set(_firebase_had_env_policy_min FALSE)
  if(DEFINED ENV{CMAKE_POLICY_VERSION_MINIMUM})
    set(_firebase_had_env_policy_min TRUE)
    set(_firebase_saved_env_policy_min "$ENV{CMAKE_POLICY_VERSION_MINIMUM}")
  endif()
  if(DEFINED CMAKE_POLICY_VERSION_MINIMUM AND
     NOT "${CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    set(ENV{CMAKE_POLICY_VERSION_MINIMUM} "${CMAKE_POLICY_VERSION_MINIMUM}")
  endif()

  add_subdirectory(${FIRESTORE_SOURCE_DIR} ${FIRESTORE_BINARY_DIR})

  if(_firebase_had_env_policy_min)
    set(ENV{CMAKE_POLICY_VERSION_MINIMUM} "${_firebase_saved_env_policy_min}")
  else()
    unset(ENV{CMAKE_POLICY_VERSION_MINIMUM})
  endif()
  unset(_firebase_had_env_policy_min)
  unset(_firebase_saved_env_policy_min)

  copy_subdirectory_definition(${FIRESTORE_SOURCE_DIR} NANOPB_SOURCE_DIR)
endif()

# Disable the Flatbuffer build tests, install and flathash
set(FLATBUFFERS_BUILD_TESTS OFF CACHE BOOL "")
set(FLATBUFFERS_INSTALL OFF CACHE BOOL "")
set(FLATBUFFERS_FLATHASH OFF CACHE BOOL "")

# Disable LevelDB build tests
set(LEVELDB_BUILD_TESTS OFF CACHE BOOL "")

# Disable building flatc if cross compiling
if(IOS OR ANDROID OR CMAKE_CROSSCOMPILING)
  set(FLATBUFFERS_BUILD_FLATC OFF CACHE BOOL "")
endif()

if(FIREBASE_CPP_USE_PRIOR_GRADLE_BUILD)
  message(STATUS "flatbuffers is added with APP_BINARY_DIR ${APP_BINARY_DIR}")
  add_external_library(flatbuffers BINARY_DIR "${APP_BINARY_DIR}")
else()
  message(STATUS "flatbuffers is added normally")
  add_external_library(flatbuffers)
endif()

if(FIREBASE_CPP_BUILD_TESTS OR FIREBASE_CPP_BUILD_STUB_TESTS)
  if(NOT FIRESTORE_USE_EXTERNAL_CMAKE_BUILD)
    # Firestore's external build pulls in GoogleTest
    add_external_library(googletest)
  endif()
endif()

if((FIREBASE_INCLUDE_DATABASE AND DESKTOP) AND NOT FIREBASE_INCLUDE_FIRESTORE)
  # LevelDB is needed for Desktop and Firestore, but if firestore is being built
  # LevelDB will already be included.
  add_external_library(leveldb)
endif()

# Some of the external libraries are not used for mobile.
if(DESKTOP)
  # Configure libcurl before adding its subdirectory.
  # Note: curl 8.23.0 requires CMake >= 3.18 (CMP0077=NEW), so plain set() of
  # normal variables overrides curl's option() defaults without polluting the
  # global CMake cache.

  # Build only the static libcurl library (libcurl_static); skip the shared
  # library, the curl CLI binary, and all generated manpages/documentation.
  set(BUILD_SHARED_LIBS OFF)
  set(BUILD_STATIC_LIBS ON)
  set(BUILD_CURL_EXE OFF)
  set(BUILD_LIBCURL_DOCS OFF)
  set(BUILD_MISC_DOCS OFF)

  # Disable curl's install targets and prevent curl's CMakeLists.txt from
  # calling include(CPack), which would overwrite CPACK_GENERATOR ("ZIP") set by
  # the SDK's cmake/cpp_pack.cmake.
  set(CURL_DISABLE_INSTALL ON)

  if(WIN32)
    # Use Windows native Schannel/SSPI (Crypt32) for TLS instead of
    # OpenSSL/BoringSSL, so server certificates are verified against the
    # Windows certificate store.
    set(CURL_USE_SCHANNEL ON)
  elseif(APPLE)
    # Keep OpenSSL/BoringSSL for the TLS protocol but verify server
    # certificates through Apple's Security.framework (SecTrust), so macOS
    # builds trust the system keychain rather than a static CA bundle path.
    set(USE_APPLE_SECTRUST ON)
    # When curl detects static BoringSSL with a Clang toolchain, it appends
    # ${_curl_stdlib_cxx} to its link interface. Override curl's default of
    # "stdc++" (removed from modern Xcode SDKs) to Apple's "c++" (libc++).
    set(_curl_stdlib_cxx "c++")
  else()
    # On Linux, libcurl uses OpenSSL/BoringSSL and verifies server certificates
    # against the distribution's ca-certificates store. app/rest/curl/tls_policy
    # resolves CURLOPT_CAINFO/CURLOPT_CAPATH at runtime across the standard
    # distribution paths so prebuilt binaries do not depend on the CA bundle
    # path curl detected on the build machine.
  endif()

  # Disable optional external libraries that curl 8.23.0 enables by default:
  # - libssh2: SSH/SCP/SFTP protocol library (unused by Firebase REST).
  # - libpsl: Public Suffix List cookie-domain library (unused).
  # - nghttp2: HTTP/2 framing library (Firebase REST pins to HTTP/1.1).
  # - libidn2: Internationalized Domain Names library (unused).
  set(CURL_USE_LIBSSH2 OFF)
  set(CURL_USE_LIBPSL OFF)
  set(USE_NGHTTP2 OFF)
  set(USE_LIBIDN2 OFF)

  # Disable curl's built-in payload decompression libraries (zlib, brotli, zstd).
  # Unlike option(), curl declares these three via set(... "AUTO" CACHE STRING)
  # inside curl_dependency_option(), so a normal variable is ignored on the
  # first configure (CMP0126 is OLD in curl's policy scope) and curl would
  # auto-detect host libraries. Force them OFF in cache instead (Firebase's
  # REST layer performs its own gzip compression via the bundled zlibstatic).
  set(CURL_ZLIB OFF CACHE STRING "Build curl with ZLIB support" FORCE)
  set(CURL_BROTLI OFF CACHE STRING "Build curl with brotli support" FORCE)
  set(CURL_ZSTD OFF CACHE STRING "Build curl with zstd support" FORCE)

  # curl 8.23.0 removed the legacy umbrella HTTP_ONLY option. Explicitly disable
  # every unused protocol so only HTTP, HTTPS, WS, and WSS (used by the REST
  # layer and Realtime Database WebSockets) are compiled into libcurl.
  set(CURL_DISABLE_DICT ON)
  set(CURL_DISABLE_FILE ON)
  set(CURL_DISABLE_FTP ON)
  set(CURL_DISABLE_GOPHER ON)
  set(CURL_DISABLE_IMAP ON)
  set(CURL_DISABLE_IPFS ON)
  set(CURL_DISABLE_LDAP ON)
  set(CURL_DISABLE_LDAPS ON)
  set(CURL_DISABLE_MQTT ON)
  set(CURL_DISABLE_POP3 ON)
  set(CURL_DISABLE_RTSP ON)
  set(CURL_DISABLE_SMTP ON)
  set(CURL_DISABLE_TELNET ON)
  set(CURL_DISABLE_TFTP ON)
  set(CURL_DISABLE_WEBSOCKETS OFF)

  # Skip building curl's test suite and example binaries.
  set(BUILD_TESTING OFF)
  set(BUILD_EXAMPLES OFF)

  add_external_library(curl)
  if(MSVC)
    # Target baseline Windows 10 (NTDDI_WIN10 = 0x0A000000) when compiling
    # libcurl so Windows 11 24H2 SDKs (10.0.26100+, NTDDI_VERSION >= 0x0A000010)
    # use header-only SecureZeroMemory() rather than SecureZeroMemory2() /
    # RtlSetVolatileMemory from volatileaccessu.lib, which is stripped during
    # SDK packaging and absent on Windows 10 SDKs.
    if(TARGET libcurl_object)
      target_compile_definitions(libcurl_object PRIVATE
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A000000
      )
    endif()
    if(TARGET libcurl_static)
      target_compile_definitions(libcurl_static PRIVATE
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A000000
      )
    endif()
  endif()

  # Clean up generic normal variables set specifically for curl so they do not
  # leak into subsequent add_subdirectory() calls (zlib, firestore, etc.).
  unset(BUILD_STATIC_LIBS)
  unset(BUILD_EXAMPLES)

  add_external_library(zlib)
endif()

if(DESKTOP AND NOT CMAKE_CROSSCOMPILING)
  set(FIREBASE_FLATBUFFERS_DEPENDENCIES "")
else()
  set(firebase_external_flatc_build_dir "${FLATBUFFERS_BINARY_DIR}-flatc")
  set(_flatc_gen_args)
  set(_flatc_build_config_args)

  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
    set(firebase_external_flatc
      "${firebase_external_flatc_build_dir}/Release/flatc.exe")
    list(APPEND _flatc_build_config_args --config Release)
  else()
    set(firebase_external_flatc "${firebase_external_flatc_build_dir}/flatc")
    if(CMAKE_GENERATOR STREQUAL "Ninja")
      find_program(_firebase_host_ninja ninja NO_CMAKE_FIND_ROOT_PATH)
      if(_firebase_host_ninja)
        list(APPEND _flatc_gen_args
          -G Ninja
          "-DCMAKE_MAKE_PROGRAM=${_firebase_host_ninja}")
      endif()
      unset(_firebase_host_ninja CACHE)
    endif()
  endif()

  set(FLATBUFFERS_FLATC_EXECUTABLE "${firebase_external_flatc}" CACHE STRING "")

  firebase_build_clean_env_command(ENV_COMMAND)
  firebase_get_parallel_job_count(_firebase_flatc_cpu_count)

  set(FIREBASE_FLATC_CMAKE_COMMAND "${CMAKE_COMMAND}" CACHE FILEPATH
    "The cmake command to use when compiling flatc.")

  file(MAKE_DIRECTORY "${firebase_external_flatc_build_dir}")
  add_custom_command(
    OUTPUT "${firebase_external_flatc}"
    COMMAND ${ENV_COMMAND} "${FIREBASE_FLATC_CMAKE_COMMAND}"
            ${_flatc_gen_args}
            -DFLATBUFFERS_BUILD_TESTS=OFF
            -DFLATBUFFERS_INSTALL=OFF
            -DFLATBUFFERS_FLATHASH=OFF
            "${FLATBUFFERS_SOURCE_DIR}"
    COMMAND ${ENV_COMMAND} "${FIREBASE_FLATC_CMAKE_COMMAND}"
            --build . ${_flatc_build_config_args}
            --parallel "${_firebase_flatc_cpu_count}"
            --target flatc
    WORKING_DIRECTORY "${firebase_external_flatc_build_dir}"
    COMMENT "Building flatc (the FlatBuffer schema compiler)"
    VERBATIM)

  add_custom_target(
    firebase_flatc_prebuild
    DEPENDS "${firebase_external_flatc}")

  set(FIREBASE_FLATBUFFERS_DEPENDENCIES "firebase_flatc_prebuild")
endif()

include(binary_to_array)
include(firebase_cpp_gradle)

# Ensure min/max macros don't get declared on Windows
# (so we can use std::min/max), before including the Firebase subdirectories.
if(MSVC)
  add_definitions(-DNOMINMAX)
endif()

add_subdirectory(ios_spm)

# If we're building tests, we need to include the 'testing' folder before any
# of the tests actually get built.
if(FIREBASE_CPP_BUILD_TESTS OR FIREBASE_CPP_BUILD_STUB_TESTS)
  add_subdirectory(testing)
endif()

# Custom target containing all generated headers, used to generate docs only.
add_custom_target(FIREBASE_GENERATED_HEADERS)

if(NOT FIREBASE_CPP_USE_PRIOR_GRADLE_BUILD)
  add_subdirectory(app)
  add_dependencies(FIREBASE_GENERATED_HEADERS FIREBASE_APP_GENERATED_HEADERS)
else()
  # Add firebase_app as a target on the previously built app.
  add_library(firebase_app STATIC IMPORTED GLOBAL)

  file(MAKE_DIRECTORY "${APP_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${FIREBASE_BINARY_DIR}/generated")
  set(app_include_dirs
      "${CMAKE_CURRENT_LIST_DIR}/app/src/include"
      "${APP_BINARY_DIR}/generated"
      "${FIREBASE_BINARY_DIR}/generated"
  )
  set_target_properties(firebase_app PROPERTIES
    IMPORTED_LOCATION "${APP_BINARY_DIR}/libfirebase_app.a"
    INTERFACE_INCLUDE_DIRECTORIES "${app_include_dirs}"
  )
endif()

if (FIREBASE_INCLUDE_ANALYTICS)
  add_subdirectory(analytics)
  add_dependencies(FIREBASE_GENERATED_HEADERS FIREBASE_ANALYTICS_GENERATED_HEADERS)
endif()
if (FIREBASE_INCLUDE_APP_CHECK)
  add_subdirectory(app_check)
endif()
if (FIREBASE_INCLUDE_AUTH)
  add_subdirectory(auth)
endif()
if (FIREBASE_INCLUDE_DATABASE)
  add_subdirectory(database)
endif()
if (FIREBASE_INCLUDE_FIRESTORE)
  add_subdirectory(firestore)
  add_dependencies(FIREBASE_GENERATED_HEADERS FIREBASE_FIRESTORE_GENERATED_HEADERS)
endif()
if (FIREBASE_INCLUDE_FUNCTIONS)
  add_subdirectory(functions)
endif()
if (FIREBASE_INCLUDE_UMP)
  add_subdirectory(ump)
endif()
if (FIREBASE_INCLUDE_INSTALLATIONS)
  add_subdirectory(installations)
endif()
if (FIREBASE_INCLUDE_MESSAGING)
  add_subdirectory(messaging)
endif()
if (FIREBASE_INCLUDE_REMOTE_CONFIG)
  add_subdirectory(remote_config)
endif()
if (FIREBASE_INCLUDE_STORAGE)
  add_subdirectory(storage)
endif()

# Place the CMake and gradle build files provided to easily link against the
# prebuilt libraries at the root of the package.
cpp_pack_dir(
  "${CMAKE_CURRENT_LIST_DIR}/release_build_files/"
  .
)
