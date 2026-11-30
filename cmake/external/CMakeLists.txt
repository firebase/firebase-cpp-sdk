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

# This CMake file is used by the Firebase C++ SDK at configure time to
# download external dependencies used by the libraries. This is done by
# setting up ExternalProjects for each dependency, and then building this
# project, which is done via external_rules.cmake, one directory above.

cmake_minimum_required(VERSION 3.22)
project(Firebase-cpp-download C CXX)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR})

include(flatbuffers)
include(firestore)


# Some of the external dependencies are not needed for mobile.
if (${FIREBASE_EXTERNAL_PLATFORM} STREQUAL "DESKTOP")
  include(boringssl)
  include(curl)
  include(leveldb)
  include(zlib)
endif()

# The Android native HTTP transport (app/http), when it is built, links libcurl
# and its own BoringSSL statically. The platform is quoted because the NDK
# toolchain defines a variable named ANDROID, which if() would otherwise
# dereference.
if ("${FIREBASE_EXTERNAL_PLATFORM}" STREQUAL "ANDROID" AND
    FIREBASE_ANDROID_HTTP_CURL)
  include(boringssl_android)
  include(curl)
endif()

# Support files for the test framework.
if(FIREBASE_CPP_BUILD_TESTS OR FIREBASE_CPP_BUILD_STUB_TESTS)
  include(googletest)

  # Download the iOS SDK Frameworks required for linking the tests.
  if (${FIREBASE_EXTERNAL_PLATFORM} STREQUAL "IOS")
    include(firebase_ios_sdk)
  endif()
endif()
