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

#include "database/src/desktop/query_desktop.h"

#include <memory>
#include <sstream>
#include <utility>

#include "app/rest/transport_builder.h"
#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "app/src/function_registry.h"
#include "app/src/semaphore.h"
#include "app/src/thread.h"
#include "app/src/variant_util.h"
#include "database/src/common/query.h"
#include "database/src/desktop/connection/host_info.h"
#include "database/src/desktop/core/child_event_registration.h"
#include "database/src/desktop/core/event_registration.h"
#include "database/src/desktop/core/value_event_registration.h"
#include "database/src/desktop/data_snapshot_desktop.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/desktop/database_reference_desktop.h"
#include "database/src/desktop/util_desktop.h"

namespace firebase {

namespace database {
namespace internal {

// This method validates that key index has been called with the correct
// combination of parameters
static bool ValidateQueryEndpoints(const QueryParams& params, Logger* logger) {
  if (params.order_by == QueryParams::kOrderByKey) {
    const char message[] =
        "You must use StartAt(String value), EndAt(String value) or "
        "EqualTo(String value) in combination with orderByKey(). Other type of "
        "values or using the version with 2 parameters is not supported";
    if (HasStart(params)) {
      const Variant& start_node = GetStartValue(params);
      std::string start_name = GetStartName(params);
      if ((start_name != QueryParamsComparator::kMinKey) ||
          !(start_node.is_string())) {
        if (logger) {
          logger->LogWarning(message);
        }
        return false;
      }
    }
    if (HasEnd(params)) {
      const Variant& end_node = GetEndValue(params);
      std::string end_name = GetEndName(params);
      if ((end_name != QueryParamsComparator::kMaxKey) ||
          !(end_node.is_string())) {
        if (logger) {
          logger->LogWarning(message);
        }
        return false;
      }
    }
  } else {
    if (params.order_by == QueryParams::kOrderByPriority) {
      if ((HasStart(params) && !IsValidPriority(GetStartValue(params))) ||
          (HasEnd(params) && !IsValidPriority(GetEndValue(params)))) {
        if (logger) {
          logger->LogWarning(
              "When using orderByPriority(), values provided to "
              "StartAt(), EndAt(), or EqualTo() must be valid "
              "priorities.");
        }
        return false;
      }
    }
  }
  return true;
}

QueryInternal::QueryInternal(DatabaseInternal* database,
                             const QuerySpec& query_spec)
    : database_(database), query_spec_(query_spec) {
  if (database_) {
    database_->future_manager().AllocFutureApi(&future_api_id_, kQueryFnCount);
  }
}

QueryInternal::QueryInternal(const QueryInternal& internal)
    : database_(internal.database_), query_spec_(internal.query_spec_) {
  if (database_) {
    database_->future_manager().AllocFutureApi(&future_api_id_, kQueryFnCount);
  }
}

QueryInternal& QueryInternal::operator=(const QueryInternal& internal) {
  if (this == &internal) {
    return *this;
  }
  if (database_) {
    database_->future_manager().ReleaseFutureApi(&future_api_id_);
  }
  database_ = internal.database_;
  query_spec_ = internal.query_spec_;
  if (database_) {
    database_->future_manager().AllocFutureApi(&future_api_id_, kQueryFnCount);
  }
  return *this;
}

QueryInternal::QueryInternal(QueryInternal&& internal)
    : database_(internal.database_),
      query_spec_(std::move(internal.query_spec_)) {
  if (database_) {
    database_->future_manager().MoveFutureApi(&internal.future_api_id_,
                                              &future_api_id_);
  }
  internal.database_ = nullptr;
}

QueryInternal& QueryInternal::operator=(QueryInternal&& internal) {
  if (this == &internal) {
    return *this;
  }
  if (database_) {
    database_->future_manager().ReleaseFutureApi(&future_api_id_);
  }
  database_ = internal.database_;
  query_spec_ = std::move(internal.query_spec_);
  if (database_) {
    database_->future_manager().MoveFutureApi(&internal.future_api_id_,
                                              &future_api_id_);
  }
  internal.database_ = nullptr;
  return *this;
}

QueryInternal::~QueryInternal() {
  if (database_) {
    database_->future_manager().ReleaseFutureApi(&future_api_id_);
  }
}

class SingleValueEventRegistration : public ValueEventRegistration {
 public:
  SingleValueEventRegistration(DatabaseInternal* database,
                               Repo::ThisRef repo_ref,
                               std::unique_ptr<SingleValueListener> listener,
                               const QuerySpec& query_spec)
      : ValueEventRegistration(database, listener.get(), query_spec),
        repo_ref_(std::move(repo_ref)),
        listener_(std::move(listener)) {}

  ListenerKind listener_kind() const override {
    return ListenerKind::kInternal;
  }
  const void* listener_key() const override { return nullptr; }

  void FireEvent(const Event& event) override {
    MarkRemoved();
    ScheduleRemoval();
    ValueEventRegistration::FireEvent(event);
  }

  void FireCancelEvent(Error error) override {
    MarkRemoved();
    ScheduleRemoval();
    ValueEventRegistration::FireCancelEvent(error);
  }

 private:
  void ScheduleRemoval() {
    std::shared_ptr<EventRegistration> self = SelfSharedPtr();
    Repo::ThisRef ref = repo_ref_;
    Repo::ThisRefLock lock(&ref);
    Repo* repo = lock.GetReference();
    if (repo != nullptr && repo->is_initialized()) {
      repo->scheduler().Schedule([ref, self = std::move(self)]() mutable {
        Repo::ThisRefLock inner_lock(&ref);
        Repo* locked_repo = inner_lock.GetReference();
        if (locked_repo != nullptr) {
          locked_repo->RemoveEventCallback(self);
        }
      });
    }
  }

  Repo::ThisRef repo_ref_;
  std::unique_ptr<SingleValueListener> listener_;
};

Future<DataSnapshot> QueryInternal::GetValue() {
  if (database_ == nullptr) {
    return Future<DataSnapshot>();
  }
  SafeFutureHandle<DataSnapshot> handle =
      query_future()->SafeAlloc<DataSnapshot>(kQueryFnGetValue,
                                              DataSnapshot(nullptr));
  Repo* repo = database_->repo();
  if (database_->is_shutting_down() || repo == nullptr ||
      !repo->is_initialized()) {
    query_future()->Complete(handle, kErrorUnavailable,
                             GetErrorMessage(kErrorUnavailable));
    return MakeFuture(query_future(), handle);
  }
  auto listener = std::make_unique<SingleValueListener>(query_future(), handle);
  auto registration = std::make_shared<SingleValueEventRegistration>(
      database_, repo->this_ref(), std::move(listener), query_spec_);
  ScheduleAddEventRegistration(std::move(registration));
  return MakeFuture(query_future(), handle);
}

Future<DataSnapshot> QueryInternal::GetValueLastResult() {
  if (database_ == nullptr) {
    return Future<DataSnapshot>();
  }
  return static_cast<const Future<DataSnapshot>&>(
      query_future()->LastResult(kQueryFnGetValue));
}

void QueryInternal::AddValueListener(ValueListener* listener) {
  if (listener == nullptr || database_ == nullptr ||
      database_->is_shutting_down()) {
    return;
  }
  Repo* repo = database_->repo();
  if (repo == nullptr || !repo->is_initialized()) {
    return;
  }
  auto registration = std::make_shared<ValueEventRegistration>(
      database_, listener, query_spec_);
  if (!database_->RegisterValueListener(query_spec_, listener, registration)) {
    if (!database_->is_shutting_down()) {
      database_->logger()->LogWarning(
          "Query::AddValueListener (URL = %s): You may not register the same "
          "ValueListener more than once on the same Query.",
          query_spec_.path.c_str());
    }
    return;
  }
  ScheduleAddEventRegistration(std::move(registration));
}

void QueryInternal::RemoveValueListener(ValueListener* listener) {
  if (database_ == nullptr) {
    return;
  }
  if (listener == nullptr) {
    RemoveAllValueListeners();
    return;
  }
  database_->RemoveValueListener(query_spec_, listener);
}

void QueryInternal::RemoveAllValueListeners() {
  if (database_ == nullptr) {
    return;
  }
  database_->RemoveAllValueListeners(query_spec_);
}

void QueryInternal::ScheduleAddEventRegistration(
    std::shared_ptr<EventRegistration> registration) {
  if (database_ == nullptr || database_->is_shutting_down()) {
    return;
  }
  Repo* repo = database_->repo();
  if (repo == nullptr || !repo->is_initialized()) {
    return;
  }
  repo->scheduler().Schedule(
      [ref = repo->this_ref(), reg = std::move(registration)]() mutable {
        Repo::ThisRefLock lock(&ref);
        Repo* locked_repo = lock.GetReference();
        if (locked_repo != nullptr) {
          locked_repo->AddEventCallback(std::move(reg));
        }
      });
}

void QueryInternal::AddChildListener(ChildListener* listener) {
  if (listener == nullptr || database_ == nullptr ||
      database_->is_shutting_down()) {
    return;
  }
  Repo* repo = database_->repo();
  if (repo == nullptr || !repo->is_initialized()) {
    return;
  }
  auto registration = std::make_shared<ChildEventRegistration>(
      database_, listener, query_spec_);
  if (!database_->RegisterChildListener(query_spec_, listener, registration)) {
    if (!database_->is_shutting_down()) {
      database_->logger()->LogWarning(
          "Query::AddChildListener (URL = %s): You may not register the same "
          "ChildListener more than once on the same Query.",
          query_spec_.path.c_str());
    }
    return;
  }
  ScheduleAddEventRegistration(std::move(registration));
}

void QueryInternal::RemoveChildListener(ChildListener* listener) {
  if (database_ == nullptr) {
    return;
  }
  if (listener == nullptr) {
    RemoveAllChildListeners();
    return;
  }
  database_->RemoveChildListener(query_spec_, listener);
}

void QueryInternal::RemoveAllChildListeners() {
  if (database_ == nullptr) {
    return;
  }
  database_->RemoveAllChildListeners(query_spec_);
}

DatabaseReferenceInternal* QueryInternal::GetReference() {
  return new DatabaseReferenceInternal(database_, query_spec_.path);
}

void QueryInternal::SetKeepSynchronized(bool keep_synchronized) {
  if (database_ == nullptr || database_->is_shutting_down()) {
    return;
  }
  Repo* repo = database_->repo();
  if (repo == nullptr || !repo->is_initialized()) {
    return;
  }
  repo->scheduler().Schedule([ref = repo->this_ref(), query_spec = query_spec_,
                              keep_synchronized]() mutable {
    Repo::ThisRefLock lock(&ref);
    Repo* locked_repo = lock.GetReference();
    if (locked_repo != nullptr) {
      locked_repo->SetKeepSynchronized(query_spec, keep_synchronized);
    }
  });
}

QueryInternal* QueryInternal::OrderByChild(const char* path) {
  QuerySpec spec = query_spec_;
  spec.params.order_by = QueryParams::kOrderByChild;
  spec.params.order_by_child = path;
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::OrderByKey() {
  QuerySpec spec = query_spec_;
  spec.params.order_by = QueryParams::kOrderByKey;
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::OrderByPriority() {
  QuerySpec spec = query_spec_;
  spec.params.order_by = QueryParams::kOrderByPriority;
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::OrderByValue() {
  QuerySpec spec = query_spec_;
  spec.params.order_by = QueryParams::kOrderByValue;
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::StartAt(const Variant& value) {
  Logger* logger = database_ ? database_->logger() : nullptr;
  if (!value.is_null() && !value.is_numeric() && !value.is_string() &&
      !value.is_bool()) {
    if (logger) {
      logger->LogWarning(
          "Query::StartAt(): Only strings, numbers, and boolean values are "
          "allowed. (URL = %s)",
          query_spec_.path.c_str());
    }
    return nullptr;
  }
  if (HasStart(query_spec_.params)) {
    if (logger) {
      logger->LogWarning("Can't Call StartAt() or EqualTo() multiple times");
    }
    return nullptr;
  }
  QuerySpec spec = query_spec_;
  spec.params.start_at_value = value;
  if (!ValidateQueryEndpoints(spec.params, logger)) {
    return nullptr;
  }
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::StartAt(const Variant& value,
                                      const char* child_key) {
  Logger* logger = database_ ? database_->logger() : nullptr;
  if (!value.is_null() && !value.is_numeric() && !value.is_string() &&
      !value.is_bool()) {
    if (logger) {
      logger->LogWarning(
          "Query::StartAt: Only strings, numbers, and boolean values are "
          "allowed. (URL = %s)",
          query_spec_.path.c_str());
    }
    return nullptr;
  }
  QuerySpec spec = query_spec_;
  spec.params.start_at_value = value;
  spec.params.start_at_child_key =
      child_key ? Optional<std::string>(child_key) : Optional<std::string>();
  if (!ValidateQueryEndpoints(spec.params, logger)) {
    return nullptr;
  }
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::EndAt(const Variant& value) {
  Logger* logger = database_ ? database_->logger() : nullptr;
  if (!value.is_null() && !value.is_numeric() && !value.is_string() &&
      !value.is_bool()) {
    if (logger) {
      logger->LogWarning(
          "Query::EndAt: Only strings, numbers, and boolean values are "
          "allowed. (URL = %s)",
          query_spec_.path.c_str());
    }
    return nullptr;
  }
  if (HasEnd(query_spec_.params)) {
    if (logger) {
      logger->LogWarning("Can't Call EndAt() or EqualTo() multiple times");
    }
    return nullptr;
  }
  QuerySpec spec = query_spec_;
  spec.params.end_at_value = value;
  if (!ValidateQueryEndpoints(spec.params, logger)) {
    return nullptr;
  }
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::EndAt(const Variant& value,
                                    const char* child_key) {
  Logger* logger = database_ ? database_->logger() : nullptr;
  if (!value.is_null() && !value.is_numeric() && !value.is_string() &&
      !value.is_bool()) {
    if (logger) {
      logger->LogWarning(
          "Query::EndAt: Only strings, numbers, and boolean values are "
          "allowed. (URL = %s)",
          query_spec_.path.c_str());
    }
    return nullptr;
  }
  QuerySpec spec = query_spec_;
  spec.params.end_at_value = value;
  spec.params.end_at_child_key =
      child_key ? Optional<std::string>(child_key) : Optional<std::string>();
  if (!ValidateQueryEndpoints(spec.params, logger)) {
    return nullptr;
  }
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::EqualTo(const Variant& value) {
  Logger* logger = database_ ? database_->logger() : nullptr;
  if (!value.is_null() && !value.is_numeric() && !value.is_string() &&
      !value.is_bool()) {
    if (logger) {
      logger->LogWarning(
          "Query::EqualTo: Only strings, numbers, and boolean values are "
          "allowed. (URL = %s)",
          query_spec_.path.c_str());
    }
    return nullptr;
  }
  QuerySpec spec = query_spec_;
  spec.params.equal_to_value = value;
  if (!ValidateQueryEndpoints(spec.params, logger)) {
    return nullptr;
  }
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::EqualTo(const Variant& value,
                                      const char* child_key) {
  Logger* logger = database_->logger();
  if (!value.is_null() && !value.is_numeric() && !value.is_string() &&
      !value.is_bool()) {
    if (logger) {
      logger->LogWarning(
          "Query::EqualTo: Only strings, numbers, and boolean values are "
          "allowed. (URL = %s)",
          query_spec_.path.c_str());
      return nullptr;
    }
  }
  QuerySpec spec = query_spec_;
  spec.params.equal_to_value = value;
  spec.params.equal_to_child_key =
      child_key ? Optional<std::string>(child_key) : Optional<std::string>();
  if (!ValidateQueryEndpoints(spec.params, logger)) {
    return nullptr;
  }
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::LimitToFirst(size_t limit) {
  QuerySpec spec = query_spec_;
  spec.params.limit_first = limit;
  return new QueryInternal(database_, spec);
}

QueryInternal* QueryInternal::LimitToLast(size_t limit) {
  QuerySpec spec = query_spec_;
  spec.params.limit_last = limit;
  return new QueryInternal(database_, spec);
}

ReferenceCountedFutureImpl* QueryInternal::query_future() {
  return database_->future_manager().GetFutureApi(&future_api_id_);
}

}  // namespace internal
}  // namespace database
}  // namespace firebase
