# Copyright 2019 Google LLC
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

firebase_cpp_cc_test(
  firebase_storage_lifetime_gate_test
  SOURCES
    lifetime_gate_test.cc
  DEPENDS
    firebase_storage
)

firebase_cpp_cc_test(
  firebase_storage_desktop_utils_test
  SOURCES
    desktop/storage_desktop_utils_tests.cc
  DEPENDS
    firebase_app_for_testing
    firebase_rest_lib
    firebase_storage
    firebase_testing
)

firebase_cpp_cc_test(
  firebase_storage_desktop_listener_test
  SOURCES
    desktop/listener_desktop_test.cc
  DEPENDS
    firebase_rest_lib
    firebase_storage
)

firebase_cpp_cc_test(
  firebase_storage_desktop_lifetime_test
  SOURCES
    desktop/storage_desktop_lifetime_test.cc
  DEPENDS
    firebase_app_for_testing
    firebase_rest_lib
    firebase_storage
)

firebase_cpp_cc_test(
  firebase_storage_static_destruction_test
  SOURCES
    static_destruction_test.cc
  DEPENDS
    firebase_storage
)

if(IOS)
  firebase_cpp_cc_test_on_ios(
    firebase_storage_ios_lifetime_test
    HOST
      firebase_app_for_testing_ios
    SOURCES
      ios/storage_ios_lifetime_test.mm
      ../src/ios/fake/FIRStorageFake.mm
    DEPENDS
      firebase_app_for_testing
      firebase_storage
    CUSTOM_FRAMEWORKS
      FirebaseStorage
  )
  target_include_directories(firebase_storage_ios_lifetime_test
                             PRIVATE ${FIREBASE_SPM_SWIFT_HEADERS_DIR})
  target_compile_options(firebase_storage_ios_lifetime_test
                         PRIVATE "-fobjc-arc")
endif()
