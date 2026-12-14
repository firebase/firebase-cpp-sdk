// Copyright 2017 Google LLC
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

#include "storage/src/desktop/storage_reference_desktop.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "storage/src/common/common_internal.h"
#include "storage/src/common/lifetime_gate.h"
#include "storage/src/common/storage_future_handle.h"
#include "storage/src/desktop/controller_desktop.h"
#include "storage/src/desktop/desktop_operation.h"
#include "storage/src/desktop/listener_desktop.h"
#include "storage/src/desktop/metadata_desktop.h"
#include "storage/src/desktop/storage_desktop.h"
#include "storage/src/include/firebase/storage.h"
#include "storage/src/include/firebase/storage/common.h"
#include "storage/src/include/firebase/storage/list_result.h"

namespace firebase {
namespace storage {
namespace internal {

namespace {

const char kFileProtocol[] = "file://";
const size_t kFileProtocolLength = 7;
const char kDefaultContentType[] = "application/octet-stream";

// Remove the "file://" prefix from local file paths.
std::string StripProtocol(const char* path) {
  if (path == nullptr) return "";
  std::string s(path);
  if (s.compare(0, kFileProtocolLength, kFileProtocol) == 0) {
    return s.substr(kFileProtocolLength);
  }
  return s;
}

}  // namespace

StorageReferenceInternal::StorageReferenceInternal(
    const std::string& storageUri, StorageInternal* storage)
    : storage_(storage), storageUri_(storageUri) {
  if (storage_) {
    storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
  }
}

StorageReferenceInternal::StorageReferenceInternal(
    const StoragePath& storageUri, StorageInternal* storage)
    : storage_(storage), storageUri_(storageUri) {
  if (storage_) {
    storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
  }
}

StorageReferenceInternal::StorageReferenceInternal(
    const StorageReferenceInternal& other)
    : storage_(other.storage_), storageUri_(other.storageUri_) {
  if (storage_) {
    storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
  }
}

StorageReferenceInternal& StorageReferenceInternal::operator=(
    const StorageReferenceInternal& other) {
  if (this == &other) return *this;
  if (storage_ != other.storage_) {
    if (storage_) {
      storage_->future_manager().ReleaseFutureApi(this);
    }
    storage_ = other.storage_;
    if (storage_) {
      storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
    }
  }
  storageUri_ = other.storageUri_;
  return *this;
}

StorageReferenceInternal::StorageReferenceInternal(
    StorageReferenceInternal&& other)
    : storage_(other.storage_), storageUri_(std::move(other.storageUri_)) {
  other.storage_ = nullptr;
  if (storage_) {
    storage_->future_manager().MoveFutureApi(&other, this);
  }
}

StorageReferenceInternal& StorageReferenceInternal::operator=(
    StorageReferenceInternal&& other) {
  if (this == &other) return *this;
  if (storage_) {
    storage_->future_manager().ReleaseFutureApi(this);
  }
  storage_ = other.storage_;
  storageUri_ = std::move(other.storageUri_);
  other.storage_ = nullptr;
  if (storage_) {
    storage_->future_manager().MoveFutureApi(&other, this);
  }
  return *this;
}

StorageReferenceInternal::~StorageReferenceInternal() {
  if (storage_) {
    storage_->future_manager().ReleaseFutureApi(this);
  }
}

StorageReference StorageReferenceInternal::Wrap(
    StorageReferenceInternal* internal) {
  return StorageReference(internal);
}

std::shared_ptr<ListenerState> StorageReferenceInternal::ExtractListenerState(
    Listener* listener) {
  return (listener != nullptr && listener->impl_ != nullptr)
             ? listener->impl_->state()
             : nullptr;
}

Storage* StorageReferenceInternal::storage() const {
  return storage_ ? storage_->owner_storage() : nullptr;
}

std::string StorageReferenceInternal::bucket() const {
  return storageUri_.GetBucket();
}

std::string StorageReferenceInternal::full_path() const {
  return "/" + storageUri_.GetPath().str();
}

StorageReferenceInternal* StorageReferenceInternal::Child(
    const char* path) const {
  if (path == nullptr || storage_ == nullptr) return nullptr;
  return new StorageReferenceInternal(storageUri_.GetChild(path), storage_);
}

StorageReference StorageReferenceInternal::AsStorageReference() const {
  return StorageReference(new StorageReferenceInternal(*this));
}

template <typename T>
Future<T> StorageReferenceInternal::StartOperation(StorageReferenceFn fn_idx,
                                                   OperationSpec spec,
                                                   Listener* listener,
                                                   Controller* controller_out,
                                                   bool is_transfer) {
  if (storage_ == nullptr) return Future<T>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<T>();

  ReferenceCountedFutureImpl* future_api = future();
  if (future_api == nullptr) return Future<T>();

  SafeFutureHandle<T> handle = future_api->SafeAlloc<T>(fn_idx);
  Future<T> result_future = MakeFuture(future_api, handle);

  spec.path = storageUri_;
  spec.endpoint = gate_guard.get()->GetEndpointConfig();

  std::shared_ptr<ControllerState> controller_state;
  if (is_transfer) {
    controller_state = std::make_shared<ControllerState>(
        gate_guard.get()->lifetime_gate(), spec.path, /*initial_valid=*/true);
    if (controller_out != nullptr) {
      ControllerInternal::Bind(controller_out, controller_state);
    }
  }

  std::shared_ptr<ListenerState> listener_state =
      is_transfer ? ExtractListenerState(listener) : nullptr;
  const uint64_t op_id = gate_guard.get()->NextOperationId();
  if (listener_state) {
    std::lock_guard<std::mutex> lock(listener_state->mutex);
    if (!listener_state->detached) {
      listener_state->attachments[op_id] = ListenerState::ProgressSnapshot{};
    }
  }

  auto op = std::make_shared<DesktopOperation>(
      op_id, std::move(spec), gate_guard.get()->lifetime_gate(),
      gate_guard.get()->executor_weak_state(), controller_state,
      std::weak_ptr<ListenerState>(listener_state), future_api,
      StorageFutureHandle(handle));

  if (controller_state) {
    std::lock_guard<std::mutex> lock(controller_state->mutex);
    controller_state->operation = op;
  }

  gate_guard.get()->SubmitOperation(std::move(op));
  return result_future;
}

Future<void> StorageReferenceInternal::Delete() {
  if (storage_ == nullptr) return Future<void>();
  OperationSpec spec;
  spec.kind = OperationKind::kDelete;
  spec.max_retry_time_seconds = storage_->max_operation_retry_time();
  return StartOperation<void>(kStorageReferenceFnDelete, std::move(spec),
                              nullptr, nullptr, /*is_transfer=*/false);
}

Future<void> StorageReferenceInternal::DeleteLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<void>&>(
                   api->LastResult(kStorageReferenceFnDelete))
             : Future<void>();
}

Future<size_t> StorageReferenceInternal::GetFile(const char* path,
                                                 Listener* listener,
                                                 Controller* controller_out) {
  if (storage_ == nullptr) return Future<size_t>();
  OperationSpec spec;
  spec.kind = OperationKind::kGetFile;
  spec.local_file_path = StripProtocol(path);
  spec.max_retry_time_seconds = storage_->max_download_retry_time();
  return StartOperation<size_t>(kStorageReferenceFnGetFile, std::move(spec),
                                listener, controller_out, /*is_transfer=*/true);
}

Future<size_t> StorageReferenceInternal::GetFileLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<size_t>&>(
                   api->LastResult(kStorageReferenceFnGetFile))
             : Future<size_t>();
}

Future<size_t> StorageReferenceInternal::GetBytes(void* buffer,
                                                  size_t buffer_size,
                                                  Listener* listener,
                                                  Controller* controller_out) {
  if (storage_ == nullptr) return Future<size_t>();
  OperationSpec spec;
  spec.kind = OperationKind::kGetBytes;
  spec.download_buffer = buffer;
  spec.buffer_size = buffer_size;
  spec.max_retry_time_seconds = storage_->max_download_retry_time();
  return StartOperation<size_t>(kStorageReferenceFnGetBytes, std::move(spec),
                                listener, controller_out, /*is_transfer=*/true);
}

Future<size_t> StorageReferenceInternal::GetBytesLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<size_t>&>(
                   api->LastResult(kStorageReferenceFnGetBytes))
             : Future<size_t>();
}

Future<Metadata> StorageReferenceInternal::PutBytes(
    const void* buffer, size_t buffer_size, Listener* listener,
    Controller* controller_out) {
  return PutBytes(buffer, buffer_size, nullptr, listener, controller_out);
}

Future<Metadata> StorageReferenceInternal::PutBytes(
    const void* buffer, size_t buffer_size, const Metadata* metadata,
    Listener* listener, Controller* controller_out) {
  if (storage_ == nullptr) return Future<Metadata>();
  OperationSpec spec;
  spec.kind = OperationKind::kPutBytes;
  spec.upload_buffer = buffer;
  spec.buffer_size = buffer != nullptr ? buffer_size : 0;
  spec.max_retry_time_seconds = storage_->max_upload_retry_time();
  spec.max_metadata_retry_time_seconds = storage_->max_operation_retry_time();
  if (metadata != nullptr && metadata->internal_ != nullptr) {
    Metadata meta_copy(*metadata);
    MetadataSetDefaults(&meta_copy);
    const char* ct = meta_copy.content_type();
    spec.content_type = (ct != nullptr && ct[0] != '\0')
                            ? std::string(ct)
                            : std::string(kDefaultContentType);
    spec.patch_metadata_json = meta_copy.internal_->ExportAsJson();
  } else {
    spec.content_type = kDefaultContentType;
  }
  return StartOperation<Metadata>(kStorageReferenceFnPutBytes, std::move(spec),
                                  listener, controller_out,
                                  /*is_transfer=*/true);
}

Future<Metadata> StorageReferenceInternal::PutBytesLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<Metadata>&>(
                   api->LastResult(kStorageReferenceFnPutBytes))
             : Future<Metadata>();
}

Future<Metadata> StorageReferenceInternal::PutFile(const char* path,
                                                   Listener* listener,
                                                   Controller* controller_out) {
  return PutFile(path, nullptr, listener, controller_out);
}

Future<Metadata> StorageReferenceInternal::PutFile(const char* path,
                                                   const Metadata* metadata,
                                                   Listener* listener,
                                                   Controller* controller_out) {
  if (storage_ == nullptr) return Future<Metadata>();
  OperationSpec spec;
  spec.kind = OperationKind::kPutFile;
  spec.local_file_path = StripProtocol(path);
  spec.max_retry_time_seconds = storage_->max_upload_retry_time();
  spec.max_metadata_retry_time_seconds = storage_->max_operation_retry_time();
  if (metadata != nullptr && metadata->internal_ != nullptr) {
    Metadata meta_copy(*metadata);
    MetadataSetDefaults(&meta_copy);
    const char* ct = meta_copy.content_type();
    spec.content_type = (ct != nullptr && ct[0] != '\0')
                            ? std::string(ct)
                            : std::string(kDefaultContentType);
    spec.patch_metadata_json = meta_copy.internal_->ExportAsJson();
  } else {
    spec.content_type = kDefaultContentType;
  }
  return StartOperation<Metadata>(kStorageReferenceFnPutFile, std::move(spec),
                                  listener, controller_out,
                                  /*is_transfer=*/true);
}

Future<Metadata> StorageReferenceInternal::PutFileLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<Metadata>&>(
                   api->LastResult(kStorageReferenceFnPutFile))
             : Future<Metadata>();
}

Future<Metadata> StorageReferenceInternal::GetMetadata() {
  if (storage_ == nullptr) return Future<Metadata>();
  OperationSpec spec;
  spec.kind = OperationKind::kGetMetadata;
  spec.max_retry_time_seconds = storage_->max_operation_retry_time();
  return StartOperation<Metadata>(kStorageReferenceFnGetMetadata,
                                  std::move(spec), nullptr, nullptr,
                                  /*is_transfer=*/false);
}

Future<Metadata> StorageReferenceInternal::GetMetadataLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<Metadata>&>(
                   api->LastResult(kStorageReferenceFnGetMetadata))
             : Future<Metadata>();
}

Future<Metadata> StorageReferenceInternal::UpdateMetadata(
    const Metadata* metadata) {
  if (storage_ == nullptr) return Future<Metadata>();
  OperationSpec spec;
  spec.kind = OperationKind::kUpdateMetadata;
  spec.max_retry_time_seconds = storage_->max_operation_retry_time();
  if (metadata != nullptr && metadata->internal_ != nullptr) {
    spec.patch_metadata_json = metadata->internal_->ExportAsJson();
  }
  return StartOperation<Metadata>(kStorageReferenceFnUpdateMetadata,
                                  std::move(spec), nullptr, nullptr,
                                  /*is_transfer=*/false);
}

Future<Metadata> StorageReferenceInternal::UpdateMetadataLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<Metadata>&>(
                   api->LastResult(kStorageReferenceFnUpdateMetadata))
             : Future<Metadata>();
}

Future<StorageListResult> StorageReferenceInternal::List(
    int max_results_per_page, const char* page_token) {
  if (storage_ == nullptr) return Future<StorageListResult>();
  OperationSpec spec;
  spec.kind = OperationKind::kList;
  spec.max_results_per_page = max_results_per_page;
  spec.page_token = page_token != nullptr ? page_token : "";
  spec.max_retry_time_seconds = storage_->max_operation_retry_time();
  return StartOperation<StorageListResult>(kStorageReferenceFnList,
                                           std::move(spec), nullptr, nullptr,
                                           /*is_transfer=*/false);
}

Future<StorageListResult> StorageReferenceInternal::ListLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<StorageListResult>&>(
                   api->LastResult(kStorageReferenceFnList))
             : Future<StorageListResult>();
}

Future<std::string> StorageReferenceInternal::GetDownloadUrl() {
  if (storage_ == nullptr) return Future<std::string>();
  OperationSpec spec;
  spec.kind = OperationKind::kGetDownloadUrl;
  spec.max_retry_time_seconds = storage_->max_operation_retry_time();
  return StartOperation<std::string>(kStorageReferenceFnGetDownloadUrl,
                                     std::move(spec), nullptr, nullptr,
                                     /*is_transfer=*/false);
}

Future<std::string> StorageReferenceInternal::GetDownloadUrlLastResult() {
  auto* api = future();
  return api ? static_cast<const Future<std::string>&>(
                   api->LastResult(kStorageReferenceFnGetDownloadUrl))
             : Future<std::string>();
}

std::string StorageReferenceInternal::name() {
  return storageUri_.GetPath().GetBaseName();
}

StorageReferenceInternal* StorageReferenceInternal::GetParent() {
  if (storage_ == nullptr) return nullptr;
  return new StorageReferenceInternal(storageUri_.GetParent(), storage_);
}

ReferenceCountedFutureImpl* StorageReferenceInternal::future() {
  return storage_ ? storage_->future_manager().GetFutureApi(this) : nullptr;
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
