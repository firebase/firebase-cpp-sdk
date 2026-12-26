# Copyright 2026 Google LLC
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

# BoringSSL used only by the Android build of the native HTTP transport
# (app/http), where libcurl links it statically. Desktop builds keep the pin in
# boringssl.cmake.

include(ExternalProject)

if(TARGET boringssl_android OR NOT DOWNLOAD_BORINGSSL_ANDROID)
  return()
endif()

# BoringSSL release 0.20260929.0, committed 2026-09-29. Supports the
# X25519MLKEM768 key-exchange group and ships pregenerated assembly, so it
# builds with CMake and the NDK toolchain alone (no Go, Perl or NASM).
#
# This is the newest release that libcurl 8.23.0 compiles against: from
# 0.20261020.0 on, BoringSSL declares ASN1_STRING_get_length(), which collides
# with the static fallback of that name in curl 8.23.0's lib/vtls/openssl.c.
# Move this pin forward together with the libcurl pin in curl.cmake.
set(commit 427ec40cc8edc545253289232e885708c409e5ea)

ExternalProject_Add(
  boringssl_android

  DOWNLOAD_DIR ${FIREBASE_DOWNLOAD_DIR}
  DOWNLOAD_NAME boringssl-${commit}.tar.gz
  URL https://github.com/google/boringssl/archive/${commit}.tar.gz
  URL_HASH SHA256=54f6eacb3121a1bf7690e185f987ee5c30a6aa0b42b6dad17872992be113cd9b

  PREFIX ${PROJECT_BINARY_DIR}

  CONFIGURE_COMMAND ""
  BUILD_COMMAND ""
  INSTALL_COMMAND ""
  TEST_COMMAND ""
  HTTP_HEADER "${EXTERNAL_PROJECT_HTTP_HEADER}"
)
