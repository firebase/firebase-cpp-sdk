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

include(ExternalProject)

if(TARGET boringssl OR NOT DOWNLOAD_BORINGSSL)
  return()
endif()

# Keep in sync with Firestore's cmake/external/boringssl.cmake
# (from firebase-ios-sdk, matching gRPC v1.69.0).
set(commit b8b3e6e11166719a8ebfa43c0cde9ad7d57a84f6)

# Interim glibc 2.43 + GCC 15/Clang 19 fix: _GNU_SOURCE in bcm.c,
# fork_detect.c, and urandom.c enables _ISOC23_SOURCE even under -std=gnu11,
# making memchr() return const void* for const inputs. Dropped when PR #2013
# updates BoringSSL to C++17 (2b44a3701a47).
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/patch_boringssl_memchr.cmake" [=[
set(_hdr "${SRC_DIR}/src/crypto/internal.h")
if(EXISTS "${_hdr}")
  file(READ "${_hdr}" _content)
  string(REPLACE
    "static inline void *OPENSSL_memchr(const void *s, int c, size_t n) {\n  if (n == 0) {\n    return NULL;\n  }\n\n  return memchr(s, c, n);\n}"
    "static inline void *OPENSSL_memchr(const void *s, int c, size_t n) {\n  if (n == 0) {\n    return NULL;\n  }\n\n  return (void *)memchr(s, c, n);\n}"
    _updated "${_content}")
  if(NOT _updated STREQUAL _content)
    file(WRITE "${_hdr}" "${_updated}")
  endif()
endif()
]=])

ExternalProject_Add(
  boringssl

  DOWNLOAD_DIR ${FIREBASE_DOWNLOAD_DIR}
  DOWNLOAD_NAME boringssl-${commit}.tar.gz
  URL https://github.com/google/boringssl/archive/${commit}.tar.gz
  URL_HASH SHA256=c70d519e4ee709b7a74410a5e3a937428b8198d793a3d771be3dd2086ae167c8

  PREFIX ${PROJECT_BINARY_DIR}

  CONFIGURE_COMMAND ""
  BUILD_COMMAND     ""
  INSTALL_COMMAND   ""
  TEST_COMMAND      ""
  PATCH_COMMAND     "${CMAKE_COMMAND}" -DSRC_DIR=<SOURCE_DIR> -P "${CMAKE_CURRENT_BINARY_DIR}/patch_boringssl_memchr.cmake"
  HTTP_HEADER       "${EXTERNAL_PROJECT_HTTP_HEADER}"
)

