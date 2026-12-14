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

firebase_cpp_cc_test(
  firebase_functions_static_destruction_test
  SOURCES
    static_destruction_test.cc
  DEPENDS
    firebase_functions
)

set(callable_lifecycle_test_DEPENDS
  firebase_functions
  firebase_rest_lib
)
set(callable_lifecycle_test_DEFINES)
if(WIN32)
  list(APPEND callable_lifecycle_test_DEPENDS ws2_32)
  list(APPEND callable_lifecycle_test_DEFINES -DWIN32_LEAN_AND_MEAN)
endif()

firebase_cpp_cc_test(
  firebase_functions_callable_lifecycle_test
  SOURCES
    desktop/callable_lifecycle_test.cc
  DEPENDS
    ${callable_lifecycle_test_DEPENDS}
  DEFINES
    ${callable_lifecycle_test_DEFINES}
)
