// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef FIREBASE_STORAGE_SRC_COMMON_STORAGE_FUTURE_HANDLE_H_
#define FIREBASE_STORAGE_SRC_COMMON_STORAGE_FUTURE_HANDLE_H_

#include <cstddef>
#include <string>
#include <variant>

#include "app/src/reference_counted_future_impl.h"
#include "storage/src/include/firebase/storage/list_result.h"
#include "storage/src/include/firebase/storage/metadata.h"

namespace firebase {
namespace storage {
namespace internal {

// Type-safe, -fno-exceptions-safe storage for any Cloud Storage Future handle.
// Always unpack via std::get_if<SafeFutureHandle<T>>(&handle) and never reset
// or destroy a populated StorageFutureHandle while holding an operation mutex.
using StorageFutureHandle =
    std::variant<std::monostate, SafeFutureHandle<void>,
                 SafeFutureHandle<size_t>, SafeFutureHandle<std::string>,
                 SafeFutureHandle<Metadata>,
                 SafeFutureHandle<StorageListResult>>;

inline bool HasStorageFutureHandle(const StorageFutureHandle& handle) {
  return !std::holds_alternative<std::monostate>(handle);
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_COMMON_STORAGE_FUTURE_HANDLE_H_
