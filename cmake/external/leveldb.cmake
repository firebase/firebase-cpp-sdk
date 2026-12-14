# Copyright 2017 Google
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

if(TARGET leveldb)
  return()
endif()

# Only apply the Windows UTF-16 path patch on Windows targets.
# download_external_sources() passes FIREBASE_TARGET_WINDOWS explicitly because
# the download subproject uses LANGUAGES NONE without a target toolchain file.
if(FIREBASE_TARGET_WINDOWS)
  set(_leveldb_patch
    "${CMAKE_CURRENT_LIST_DIR}/../../scripts/git/patches/leveldb/0001-leveldb-1.23-windows-paths.patch")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/patch_leveldb_windows.cmake" [=[
execute_process(
  COMMAND git apply --check --reverse "${PATCH_FILE}"
  WORKING_DIRECTORY "${SRC_DIR}"
  RESULT_VARIABLE _already_applied
  OUTPUT_QUIET ERROR_QUIET
)
if(NOT _already_applied EQUAL 0)
  execute_process(
    COMMAND git apply "${PATCH_FILE}"
    WORKING_DIRECTORY "${SRC_DIR}"
    RESULT_VARIABLE _apply_rc
  )
  if(NOT _apply_rc EQUAL 0)
    message(FATAL_ERROR "Failed to apply leveldb Windows patch: ${_apply_rc}")
  endif()
endif()
]=])
  set(leveldb_patch_args
    PATCH_COMMAND "${CMAKE_COMMAND}"
      "-DSRC_DIR=<SOURCE_DIR>"
      "-DPATCH_FILE=${_leveldb_patch}"
      -P "${CMAKE_CURRENT_BINARY_DIR}/patch_leveldb_windows.cmake")
else()
  set(leveldb_patch_args)
endif()

# This version must be kept in sync with the version in firestore.patch.txt.
# If this version ever changes then make sure to update the version in
# firestore.patch.txt accordingly.
set(version 1.23)

ExternalProject_Add(
  leveldb

  DOWNLOAD_DIR ${FIREBASE_DOWNLOAD_DIR}
  GIT_REPOSITORY https://github.com/google/leveldb.git
  GIT_TAG "${version}"

  PREFIX ${PROJECT_BINARY_DIR}

  UPDATE_COMMAND    ""
  CONFIGURE_COMMAND ""
  BUILD_COMMAND     ""
  INSTALL_COMMAND   ""
  TEST_COMMAND      ""
  HTTP_HEADER "${EXTERNAL_PROJECT_HTTP_HEADER}"
  ${leveldb_patch_args}
)
