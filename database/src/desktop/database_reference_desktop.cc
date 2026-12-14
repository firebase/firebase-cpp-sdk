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

#include "database/src/desktop/database_reference_desktop.h"

#include <stdio.h>

#include <cstdint>
#include <memory>
#include <sstream>
#include <utility>

#include "app/rest/util.h"
#include "app/src/variant_util.h"
#include "database/src/common/database_reference.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/desktop/disconnection_desktop.h"
#include "database/src/desktop/util_desktop.h"
#include "flatbuffers/util.h"

namespace firebase {

namespace database {
namespace internal {

const char kVirtualChildKeyValue[] = ".value";
const char kVirtualChildKeyPriority[] = ".priority";

DatabaseReferenceInternal::DatabaseReferenceInternal(DatabaseInternal* database,
                                                     const Path& path)
    : QueryInternal(database, QuerySpec(path)) {
  if (database_) {
    database_->future_manager().AllocFutureApi(&future_api_id_,
                                               kDatabaseReferenceFnCount);
  }
}

DatabaseReferenceInternal::~DatabaseReferenceInternal() {
  if (database_) {
    database_->future_manager().ReleaseFutureApi(&future_api_id_);
  }
}

DatabaseReferenceInternal::DatabaseReferenceInternal(
    const DatabaseReferenceInternal& internal)
    : QueryInternal(internal) {
  if (database_) {
    database_->future_manager().AllocFutureApi(&future_api_id_,
                                               kDatabaseReferenceFnCount);
  }
}

DatabaseReferenceInternal& DatabaseReferenceInternal::operator=(
    const DatabaseReferenceInternal& internal) {
  if (this == &internal) {
    return *this;
  }
  if (database_) {
    database_->future_manager().ReleaseFutureApi(&future_api_id_);
  }
  QueryInternal::operator=(internal);
  if (database_) {
    database_->future_manager().AllocFutureApi(&future_api_id_,
                                               kDatabaseReferenceFnCount);
  }
  return *this;
}

DatabaseReferenceInternal::DatabaseReferenceInternal(
    DatabaseReferenceInternal&& internal)
    : QueryInternal(std::move(internal)) {
  if (database_) {
    database_->future_manager().MoveFutureApi(&internal.future_api_id_,
                                              &future_api_id_);
  }
}

DatabaseReferenceInternal& DatabaseReferenceInternal::operator=(
    DatabaseReferenceInternal&& internal) {
  if (this == &internal) {
    return *this;
  }
  if (database_) {
    database_->future_manager().ReleaseFutureApi(&future_api_id_);
  }
  QueryInternal::operator=(std::move(internal));
  if (database_) {
    database_->future_manager().MoveFutureApi(&internal.future_api_id_,
                                              &future_api_id_);
  }
  return *this;
}

Database* DatabaseReferenceInternal::GetDatabase() const {
  return database_ ? database_->owner_database() : nullptr;
}

std::string DatabaseReferenceInternal::GetUrl() const {
  std::stringstream url;
  url << database_->database_url();
  if (!query_spec_.path.str().empty()) {
    url << '/';
    url << query_spec_.path.str();
  }
  return url.str();
}

bool DatabaseReferenceInternal::IsRoot() const {
  return query_spec_.path.empty();
}

DatabaseReferenceInternal* DatabaseReferenceInternal::GetParent() {
  return new DatabaseReferenceInternal(database_, query_spec_.path.GetParent());
}

DatabaseReferenceInternal* DatabaseReferenceInternal::GetRoot() {
  return new DatabaseReferenceInternal(database_, Path());
}

DatabaseReferenceInternal* DatabaseReferenceInternal::Child(const char* path) {
  return new DatabaseReferenceInternal(database_,
                                       query_spec_.path.GetChild(path));
}

DatabaseReferenceInternal* DatabaseReferenceInternal::PushChild() {
  auto now = static_cast<int64_t>(time(nullptr)) * 1000L;
  std::string child = database_->name_generator().GeneratePushChildName(now);
  return new DatabaseReferenceInternal(database_,
                                       query_spec_.path.GetChild(child));
}

Future<void> DatabaseReferenceInternal::RemoveValue() {
  if (database_ == nullptr) {
    return Future<void>();
  }
  SafeFutureHandle<void> handle =
      ref_future()->SafeAlloc<void>(kDatabaseReferenceFnRemoveValue);
  Repo* repo = database_->repo();
  if (database_->is_shutting_down() || repo == nullptr ||
      !repo->is_initialized()) {
    ref_future()->Complete(handle, kErrorUnavailable,
                           GetErrorMessage(kErrorUnavailable));
    return MakeFuture(ref_future(), handle);
  }
  repo->scheduler().Schedule([ref = repo->this_ref(), path = query_spec_.path,
                              api = ref_future(), handle]() mutable {
    Repo::ThisRefLock lock(&ref);
    Repo* locked_repo = lock.GetReference();
    if (locked_repo != nullptr) {
      locked_repo->SetValue(path, Variant::Null(), api, handle);
    }
  });
  return MakeFuture(ref_future(), handle);
}

Future<void> DatabaseReferenceInternal::RemoveValueLastResult() {
  if (database_ == nullptr) {
    return Future<void>();
  }
  return static_cast<const Future<void>&>(
      ref_future()->LastResult(kDatabaseReferenceFnRemoveValue));
}

Future<DataSnapshot> DatabaseReferenceInternal::RunTransaction(
    DoTransactionWithContext transaction_function, void* context,
    void (*delete_context)(void*), bool trigger_local_events) {
  if (database_ == nullptr) {
    if (delete_context != nullptr) {
      delete_context(context);
    }
    return Future<DataSnapshot>();
  }
  SafeFutureHandle<DataSnapshot> handle = ref_future()->SafeAlloc<DataSnapshot>(
      kDatabaseReferenceFnRunTransaction, DataSnapshot(nullptr));
  Repo* repo = database_->repo();
  if (database_->is_shutting_down() || repo == nullptr ||
      !repo->is_initialized()) {
    if (delete_context != nullptr) {
      delete_context(context);
    }
    ref_future()->Complete(handle, kErrorUnavailable,
                           GetErrorMessage(kErrorUnavailable));
    return MakeFuture(ref_future(), handle);
  }

  auto released = std::make_shared<bool>(false);
  std::shared_ptr<void> context_owner(
      context, [delete_context, released](void* ptr) {
        if (!*released && delete_context != nullptr) {
          delete_context(ptr);
        }
      });
  repo->scheduler().Schedule(
      [ref = repo->this_ref(), path = query_spec_.path, transaction_function,
       context_owner = std::move(context_owner), released = std::move(released),
       delete_context, trigger_local_events, api = ref_future(),
       handle]() mutable {
        Repo::ThisRefLock lock(&ref);
        Repo* locked_repo = lock.GetReference();
        if (locked_repo == nullptr) {
          return;  // context_owner frees context when lambda destructs.
        }
        void* raw_context = context_owner.get();
        *released = true;  // Ownership transfers to TransactionData.
        locked_repo->StartTransaction(path, transaction_function, raw_context,
                                      delete_context, trigger_local_events, api,
                                      handle);
      });

  return MakeFuture(ref_future(), handle);
}

Future<DataSnapshot> DatabaseReferenceInternal::RunTransactionLastResult() {
  if (database_ == nullptr) {
    return Future<DataSnapshot>();
  }
  return static_cast<const Future<DataSnapshot>&>(
      ref_future()->LastResult(kDatabaseReferenceFnRunTransaction));
}

Future<void> DatabaseReferenceInternal::SetPriority(const Variant& priority) {
  if (database_ == nullptr) {
    return Future<void>();
  }
  SafeFutureHandle<void> handle =
      ref_future()->SafeAlloc<void>(kDatabaseReferenceFnSetPriority);
  if (SetValueAndPriorityLastResult().status() == kFutureStatusPending) {
    ref_future()->Complete(handle, kErrorConflictingOperationInProgress,
                           kErrorMsgConflictSetPriority);
  } else if (!priority.is_fundamental_type()) {
    ref_future()->Complete(handle, kErrorInvalidVariantType,
                           kErrorMsgInvalidVariantForPriority);
  } else {
    Repo* repo = database_->repo();
    if (database_->is_shutting_down() || repo == nullptr ||
        !repo->is_initialized()) {
      ref_future()->Complete(handle, kErrorUnavailable,
                             GetErrorMessage(kErrorUnavailable));
    } else {
      repo->scheduler().Schedule(
          [ref = repo->this_ref(),
           path = query_spec_.path.GetChild(kPriorityKey),
           priority_copy = priority, api = ref_future(), handle]() mutable {
            Repo::ThisRefLock lock(&ref);
            Repo* locked_repo = lock.GetReference();
            if (locked_repo != nullptr) {
              ConvertVectorToMap(&priority_copy);
              locked_repo->SetValue(path, priority_copy, api, handle);
            }
          });
    }
  }
  return MakeFuture(ref_future(), handle);
}

Future<void> DatabaseReferenceInternal::SetPriorityLastResult() {
  if (database_ == nullptr) {
    return Future<void>();
  }
  return static_cast<const Future<void>&>(
      ref_future()->LastResult(kDatabaseReferenceFnSetPriority));
}

Future<void> DatabaseReferenceInternal::SetValue(const Variant& value) {
  if (database_ == nullptr) {
    return Future<void>();
  }
  SafeFutureHandle<void> handle =
      ref_future()->SafeAlloc<void>(kDatabaseReferenceFnSetValue);
  if (SetValueAndPriorityLastResult().status() == kFutureStatusPending) {
    ref_future()->Complete(handle, kErrorConflictingOperationInProgress,
                           kErrorMsgConflictSetValue);
  } else {
    Repo* repo = database_->repo();
    if (database_->is_shutting_down() || repo == nullptr ||
        !repo->is_initialized()) {
      ref_future()->Complete(handle, kErrorUnavailable,
                             GetErrorMessage(kErrorUnavailable));
    } else {
      repo->scheduler().Schedule([ref = repo->this_ref(),
                                  path = query_spec_.path, value_copy = value,
                                  api = ref_future(), handle]() mutable {
        Repo::ThisRefLock lock(&ref);
        Repo* locked_repo = lock.GetReference();
        if (locked_repo != nullptr) {
          ConvertVectorToMap(&value_copy);
          locked_repo->SetValue(path, value_copy, api, handle);
        }
      });
    }
  }
  return MakeFuture(ref_future(), handle);
}

Future<void> DatabaseReferenceInternal::SetValueLastResult() {
  if (database_ == nullptr) {
    return Future<void>();
  }
  return static_cast<const Future<void>&>(
      ref_future()->LastResult(kDatabaseReferenceFnSetValue));
}

Future<void> DatabaseReferenceInternal::SetValueAndPriority(
    const Variant& value, const Variant& priority) {
  if (database_ == nullptr) {
    return Future<void>();
  }
  SafeFutureHandle<void> handle =
      ref_future()->SafeAlloc<void>(kDatabaseReferenceFnSetValueAndPriority);
  if (SetValueLastResult().status() == kFutureStatusPending) {
    ref_future()->Complete(handle, kErrorConflictingOperationInProgress,
                           kErrorMsgConflictSetValue);
  } else if (SetPriorityLastResult().status() == kFutureStatusPending) {
    ref_future()->Complete(handle, kErrorConflictingOperationInProgress,
                           kErrorMsgConflictSetPriority);
  } else if (!priority.is_fundamental_type()) {
    ref_future()->Complete(handle, kErrorInvalidVariantType,
                           kErrorMsgInvalidVariantForPriority);
  } else {
    // https://firebase.google.com/docs/reference/rest/database/#section-priorities
    //
    // To write priority and data at the same time, you can add a .priority
    // child to the JSON payload.
    //
    // To write priority and a primitive value (e.g. a string) at the same time,
    // you can add a .priority child and put the primitive value in a .value
    // child
    Variant value_priority;
    if (value.is_container_type()) {
      value_priority = value;
      value_priority.map()[kVirtualChildKeyPriority] = priority;
    } else {
      value_priority = std::map<Variant, Variant>{
          std::make_pair(kVirtualChildKeyValue, value),
          std::make_pair(kVirtualChildKeyPriority, priority)};
    }
    Repo* repo = database_->repo();
    if (database_->is_shutting_down() || repo == nullptr ||
        !repo->is_initialized()) {
      ref_future()->Complete(handle, kErrorUnavailable,
                             GetErrorMessage(kErrorUnavailable));
    } else {
      repo->scheduler().Schedule([ref = repo->this_ref(),
                                  path = query_spec_.path, value_priority,
                                  api = ref_future(), handle]() mutable {
        Repo::ThisRefLock lock(&ref);
        Repo* locked_repo = lock.GetReference();
        if (locked_repo != nullptr) {
          ConvertVectorToMap(&value_priority);
          locked_repo->SetValue(path, value_priority, api, handle);
        }
      });
    }
  }
  return MakeFuture(ref_future(), handle);
}

Future<void> DatabaseReferenceInternal::SetValueAndPriorityLastResult() {
  if (database_ == nullptr) {
    return Future<void>();
  }
  return static_cast<const Future<void>&>(
      ref_future()->LastResult(kDatabaseReferenceFnSetValueAndPriority));
}

Future<void> DatabaseReferenceInternal::UpdateChildren(const Variant& values) {
  if (database_ == nullptr) {
    return Future<void>();
  }
  SafeFutureHandle<void> handle =
      ref_future()->SafeAlloc<void>(kDatabaseReferenceFnUpdateChildren);
  if (!values.is_map()) {
    ref_future()->Complete(handle, kErrorInvalidVariantType,
                           kErrorMsgInvalidVariantForUpdateChildren);
  } else {
    Repo* repo = database_->repo();
    if (database_->is_shutting_down() || repo == nullptr ||
        !repo->is_initialized()) {
      ref_future()->Complete(handle, kErrorUnavailable,
                             GetErrorMessage(kErrorUnavailable));
    } else {
      repo->scheduler().Schedule([ref = repo->this_ref(),
                                  path = query_spec_.path, values_copy = values,
                                  api = ref_future(), handle]() mutable {
        Repo::ThisRefLock lock(&ref);
        Repo* locked_repo = lock.GetReference();
        if (locked_repo != nullptr) {
          ConvertVectorToMap(&values_copy);
          locked_repo->UpdateChildren(path, values_copy, api, handle);
        }
      });
    }
  }
  return MakeFuture(ref_future(), handle);
}

Future<void> DatabaseReferenceInternal::UpdateChildrenLastResult() {
  if (database_ == nullptr) {
    return Future<void>();
  }
  return static_cast<const Future<void>&>(
      ref_future()->LastResult(kDatabaseReferenceFnUpdateChildren));
}

DisconnectionHandler* DatabaseReferenceInternal::OnDisconnect() {
  return new DisconnectionHandler(
      new DisconnectionHandlerInternal(database_, query_spec_.path));
}

void DatabaseReferenceInternal::GoOffline() { database_->GoOffline(); }

void DatabaseReferenceInternal::GoOnline() { database_->GoOnline(); }

ReferenceCountedFutureImpl* DatabaseReferenceInternal::ref_future() {
  return database_->future_manager().GetFutureApi(&future_api_id_);
}

}  // namespace internal
}  // namespace database
}  // namespace firebase
