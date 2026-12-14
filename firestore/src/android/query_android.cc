/*
 * Copyright 2020 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "firestore/src/android/query_android.h"
#include <cassert>
#include <cstdint>

#include <string>
#include <utility>

#include "app/src/assert.h"
#include "firestore/src/android/aggregate_field_android.h"
#include "firestore/src/android/direction_android.h"
#include "firestore/src/android/document_snapshot_android.h"
#include "firestore/src/android/event_listener_android.h"
#include "firestore/src/android/field_path_android.h"
#include "firestore/src/android/field_value_android.h"
#include "firestore/src/android/filter_android.h"
#include "firestore/src/android/firestore_android.h"
#include "firestore/src/android/lambda_event_listener.h"
#include "firestore/src/android/listener_registration_android.h"
#include "firestore/src/android/metadata_changes_android.h"
#include "firestore/src/android/promise_android.h"
#include "firestore/src/android/source_android.h"
#include "firestore/src/common/hard_assert_common.h"
#include "firestore/src/include/firebase/firestore.h"
#include "firestore/src/jni/array.h"
#include "firestore/src/jni/array_list.h"
#include "firestore/src/jni/compare.h"
#include "firestore/src/jni/env.h"
#include "firestore/src/jni/loader.h"
#include "firestore/src/jni/task.h"

namespace firebase {
namespace firestore {
namespace {

using jni::Array;
using jni::ArrayList;
using jni::Env;
using jni::Local;
using jni::Method;
using jni::Object;
using jni::Task;

constexpr char kClassName[] =
    PROGUARD_KEEP_CLASS "com/google/firebase/firestore/Query";
Method<Object> kAggregate("aggregate",
                          "(Lcom/google/firebase/firestore/AggregateField;"
                          "[Lcom/google/firebase/firestore/AggregateField;)"
                          "Lcom/google/firebase/firestore/AggregateQuery;");
Method<Object> kCount("count",
                      "()Lcom/google/firebase/firestore/AggregateQuery;");
Method<Object> kWhere("where",
                      "(Lcom/google/firebase/firestore/Filter;)"
                      "Lcom/google/firebase/firestore/Query;");
Method<Object> kEqualTo(
    "whereEqualTo",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kNotEqualTo(
    "whereNotEqualTo",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kLessThan(
    "whereLessThan",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kLessThanOrEqualTo(
    "whereLessThanOrEqualTo",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kGreaterThan(
    "whereGreaterThan",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kGreaterThanOrEqualTo(
    "whereGreaterThanOrEqualTo",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kArrayContains(
    "whereArrayContains",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/lang/Object;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kArrayContainsAny(
    "whereArrayContainsAny",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/util/List;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kIn("whereIn",
                   "(Lcom/google/firebase/firestore/FieldPath;Ljava/util/List;)"
                   "Lcom/google/firebase/firestore/Query;");
Method<Object> kNotIn(
    "whereNotIn",
    "(Lcom/google/firebase/firestore/FieldPath;Ljava/util/List;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kOrderBy("orderBy",
                        "(Lcom/google/firebase/firestore/FieldPath;"
                        "Lcom/google/firebase/firestore/Query$Direction;)"
                        "Lcom/google/firebase/firestore/Query;");
Method<Object> kLimit("limit", "(J)Lcom/google/firebase/firestore/Query;");
Method<Object> kLimitToLast("limitToLast",
                            "(J)Lcom/google/firebase/firestore/Query;");
Method<Object> kStartAtSnapshot(
    "startAt",
    "(Lcom/google/firebase/firestore/DocumentSnapshot;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kStartAt(
    "startAt", "([Ljava/lang/Object;)Lcom/google/firebase/firestore/Query;");
Method<Object> kStartAfterSnapshot(
    "startAfter",
    "(Lcom/google/firebase/firestore/DocumentSnapshot;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kStartAfter(
    "startAfter", "([Ljava/lang/Object;)Lcom/google/firebase/firestore/Query;");
Method<Object> kEndBeforeSnapshot(
    "endBefore",
    "(Lcom/google/firebase/firestore/DocumentSnapshot;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kEndBefore(
    "endBefore", "([Ljava/lang/Object;)Lcom/google/firebase/firestore/Query;");
Method<Object> kEndAtSnapshot(
    "endAt",
    "(Lcom/google/firebase/firestore/DocumentSnapshot;)"
    "Lcom/google/firebase/firestore/Query;");
Method<Object> kEndAt(
    "endAt", "([Ljava/lang/Object;)Lcom/google/firebase/firestore/Query;");
Method<Task> kGet("get",
                  "(Lcom/google/firebase/firestore/Source;)"
                  "Lcom/google/android/gms/tasks/Task;");
Method<Object> kAddSnapshotListener(
    "addSnapshotListener",
    "(Ljava/util/concurrent/Executor;"
    "Lcom/google/firebase/firestore/MetadataChanges;"
    "Lcom/google/firebase/firestore/EventListener;)"
    "Lcom/google/firebase/firestore/ListenerRegistration;");
Method<int32_t> kHashCode("hashCode", "()I");

}  // namespace

void QueryInternal::Initialize(jni::Loader& loader) {
  loader.LoadClass(kClassName, kAggregate, kCount, kEqualTo, kNotEqualTo,
                   kLessThan, kLessThanOrEqualTo, kGreaterThan,
                   kGreaterThanOrEqualTo, kArrayContains, kArrayContainsAny,
                   kIn, kNotIn, kOrderBy, kLimit, kLimitToLast,
                   kStartAtSnapshot, kStartAt, kStartAfterSnapshot, kStartAfter,
                   kEndBeforeSnapshot, kEndBefore, kEndAtSnapshot, kEndAt, kGet,
                   kAddSnapshotListener, kHashCode, kWhere);
}

Firestore* QueryInternal::firestore() {
  FIREBASE_ASSERT(firestore_->firestore_public() != nullptr);
  return firestore_->firestore_public();
}

AggregateQuery QueryInternal::Count() const {
  Env env = GetEnv();
  Local<Object> aggregate_query = env.Call(obj_, kCount);
  return firestore_->NewAggregateQuery(env, aggregate_query);
}

AggregateQuery QueryInternal::Aggregate(
    const std::vector<AggregateField>& aggregate_fields) const {
  SIMPLE_HARD_ASSERT(!aggregate_fields.empty());
  Env env = GetEnv();
  Local<Object> first =
      AggregateFieldConverter::Create(env, aggregate_fields[0]);
  size_t rest_size = aggregate_fields.size() - 1;
  Local<Array<Object>> rest =
      env.NewArray<Object>(rest_size, AggregateFieldConverter::GetClass());
  for (size_t i = 0; i < rest_size; ++i) {
    rest.Set(env, i,
             AggregateFieldConverter::Create(env, aggregate_fields[i + 1]));
  }
  Local<Object> aggregate_query = env.Call(obj_, kAggregate, first, rest);
  return firestore_->NewAggregateQuery(env, aggregate_query);
}

Query QueryInternal::Where(const firebase::firestore::Filter& filter) const {
  Env env = GetEnv();
  Local<Object> query = env.Call(obj_, kWhere, filter.internal_->ToJava());
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::WhereEqualTo(const FieldPath& field,
                                  const FieldValue& value) const {
  return Where(field, kEqualTo, value);
}

Query QueryInternal::WhereNotEqualTo(const FieldPath& field,
                                     const FieldValue& value) const {
  return Where(field, kNotEqualTo, value);
}

Query QueryInternal::WhereLessThan(const FieldPath& field,
                                   const FieldValue& value) const {
  return Where(field, kLessThan, value);
}

Query QueryInternal::WhereLessThanOrEqualTo(const FieldPath& field,
                                            const FieldValue& value) const {
  return Where(field, kLessThanOrEqualTo, value);
}

Query QueryInternal::WhereGreaterThan(const FieldPath& field,
                                      const FieldValue& value) const {
  return Where(field, kGreaterThan, value);
}

Query QueryInternal::WhereGreaterThanOrEqualTo(const FieldPath& field,
                                               const FieldValue& value) const {
  return Where(field, kGreaterThanOrEqualTo, value);
}

Query QueryInternal::WhereArrayContains(const FieldPath& field,
                                        const FieldValue& value) const {
  return Where(field, kArrayContains, value);
}

Query QueryInternal::WhereArrayContainsAny(
    const FieldPath& field, const std::vector<FieldValue>& values) const {
  return Where(field, kArrayContainsAny, values);
}

Query QueryInternal::WhereIn(const FieldPath& field,
                             const std::vector<FieldValue>& values) const {
  return Where(field, kIn, values);
}

Query QueryInternal::WhereNotIn(const FieldPath& field,
                                const std::vector<FieldValue>& values) const {
  return Where(field, kNotIn, values);
}

Query QueryInternal::OrderBy(const FieldPath& field,
                             Query::Direction direction) const {
  Env env = GetEnv();
  Local<Object> java_field = FieldPathConverter::Create(env, field);
  Local<Object> java_direction = DirectionInternal::Create(env, direction);
  Local<Object> query =
      env.Call(obj_, kOrderBy, java_field.get(), java_direction.get());
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::Limit(int32_t limit) const {
  Env env = GetEnv();

  // Although the backend only supports int32, the Android client SDK uses long
  // as parameter type.
  auto java_limit = static_cast<jlong>(limit);
  Local<Object> query = env.Call(obj_, kLimit, java_limit);
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::LimitToLast(int32_t limit) const {
  Env env = GetEnv();

  // Although the backend only supports int32, the Android client SDK uses long
  // as parameter type.
  auto java_limit = static_cast<jlong>(limit);
  Local<Object> query = env.Call(obj_, kLimitToLast, java_limit);
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::StartAt(const DocumentSnapshot& snapshot) const {
  return WithBound(kStartAtSnapshot, snapshot);
}

Query QueryInternal::StartAt(const std::vector<FieldValue>& values) const {
  return WithBound(kStartAt, values);
}

Query QueryInternal::StartAfter(const DocumentSnapshot& snapshot) const {
  return WithBound(kStartAfterSnapshot, snapshot);
}

Query QueryInternal::StartAfter(const std::vector<FieldValue>& values) const {
  return WithBound(kStartAfter, values);
}

Query QueryInternal::EndBefore(const DocumentSnapshot& snapshot) const {
  return WithBound(kEndBeforeSnapshot, snapshot);
}

Query QueryInternal::EndBefore(const std::vector<FieldValue>& values) const {
  return WithBound(kEndBefore, values);
}

Query QueryInternal::EndAt(const DocumentSnapshot& snapshot) const {
  return WithBound(kEndAtSnapshot, snapshot);
}

Query QueryInternal::EndAt(const std::vector<FieldValue>& values) const {
  return WithBound(kEndAt, values);
}

Future<QuerySnapshot> QueryInternal::Get(Source source) {
  Env env = GetEnv();
  Local<Object> java_source = SourceInternal::Create(env, source);
  Local<Task> task = env.Call(obj_, kGet, java_source);
  return promises_.NewFuture<QuerySnapshot>(env, AsyncFn::kGet, task);
}

Query QueryInternal::Where(const FieldPath& field,
                           const Method<Object>& method,
                           const FieldValue& value) const {
  Env env = GetEnv();
  Local<Object> java_field = FieldPathConverter::Create(env, field);
  Local<Object> query =
      env.Call(obj_, method, java_field, FieldValueInternal::ToJava(value));
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::Where(const FieldPath& field,
                           const Method<Object>& method,
                           const std::vector<FieldValue>& values) const {
  Env env = GetEnv();

  size_t size = values.size();
  Local<ArrayList> java_values = ArrayList::Create(env, size);
  for (size_t i = 0; i < size; ++i) {
    java_values.Add(env, FieldValueInternal::ToJava(values[i]));
  }

  Local<Object> java_field = FieldPathConverter::Create(env, field);
  Local<Object> query = env.Call(obj_, method, java_field, java_values);
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::WithBound(const Method<Object>& method,
                               const DocumentSnapshot& snapshot) const {
  Env env = GetEnv();
  Local<Object> query = env.Call(obj_, method, snapshot.internal_->ToJava());
  return firestore_->NewQuery(env, query);
}

Query QueryInternal::WithBound(const Method<Object>& method,
                               const std::vector<FieldValue>& values) const {
  Env env = GetEnv();
  Local<Array<Object>> java_values = ConvertFieldValues(env, values);
  Local<Object> query = env.Call(obj_, method, java_values);
  return firestore_->NewQuery(env, query);
}

ListenerRegistration QueryInternal::AddSnapshotListener(
    MetadataChanges metadata_changes,
    std::function<void(const QuerySnapshot&, Error, const std::string&)>
        callback) {
  auto* listener = new LambdaEventListener<QuerySnapshot>(std::move(callback));
  return AddSnapshotListener(metadata_changes, listener,
                             /*passing_listener_ownership=*/true);
}

ListenerRegistration QueryInternal::AddSnapshotListener(
    MetadataChanges metadata_changes,
    EventListener<QuerySnapshot>* listener,
    bool passing_listener_ownership) {
  Env env = GetEnv();

  Local<Object> java_listener =
      EventListenerInternal::Create(env, firestore_, listener);
  Local<Object> java_metadata =
      MetadataChangesInternal::Create(env, metadata_changes);

  Local<Object> java_registration =
      env.Call(obj_, kAddSnapshotListener, firestore_->user_callback_executor(),
               java_metadata, java_listener);

  if (!env.ok()) return {};
  return ListenerRegistration(new ListenerRegistrationInternal(
      firestore_, listener, passing_listener_ownership, java_registration));
}

Local<Array<Object>> QueryInternal::ConvertFieldValues(
    Env& env, const std::vector<FieldValue>& field_values) const {
  size_t size = field_values.size();
  Local<Array<Object>> result = env.NewArray(size, Object::GetClass());
  for (size_t i = 0; i < size; ++i) {
    result.Set(env, i, FieldValueInternal::ToJava(field_values[i]));
  }
  return result;
}

size_t QueryInternal::Hash() const {
  Env env = GetEnv();
  return env.Call(obj_, kHashCode);
}

bool operator==(const QueryInternal& lhs, const QueryInternal& rhs) {
  return jni::EqualityCompareJni(lhs, rhs);
}

}  // namespace firestore
}  // namespace firebase
