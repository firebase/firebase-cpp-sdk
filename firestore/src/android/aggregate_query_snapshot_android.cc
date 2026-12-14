/*
 * Copyright 2023 Google LLC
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

#include "firestore/src/android/aggregate_query_snapshot_android.h"
#include <cstdint>

#include "firestore/src/android/aggregate_field_android.h"
#include "firestore/src/android/aggregate_query_android.h"
#include "firestore/src/android/field_value_android.h"
#include "firestore/src/jni/compare.h"
#include "firestore/src/jni/env.h"
#include "firestore/src/jni/loader.h"

namespace firebase {
namespace firestore {
namespace {

using jni::Constructor;
using jni::Env;
using jni::Local;
using jni::Method;
using jni::Object;
using jni::StaticMethod;

constexpr char kClassName[] =
    PROGUARD_KEEP_CLASS "com/google/firebase/firestore/AggregateQuerySnapshot";
Method<Object> kGet(
    "get",
    "(Lcom/google/firebase/firestore/AggregateField;)Ljava/lang/Object;");
Method<int64_t> kGetCount("getCount", "()J");
Method<Object> kGetQuery("getQuery",
                         "()Lcom/google/firebase/firestore/AggregateQuery;");
Method<int32_t> kHashCode("hashCode", "()I");
StaticMethod<Object> kCreateWithCount(
    "createWithCount",
    "(Lcom/google/firebase/firestore/AggregateQuery;J)"
    "Lcom/google/firebase/firestore/AggregateQuerySnapshot;");

}  // namespace

void AggregateQuerySnapshotInternal::Initialize(jni::Loader& loader) {
  loader.LoadClass(kClassName, kGet, kGetCount, kGetQuery, kHashCode,
                   kCreateWithCount);
}

AggregateQuerySnapshot AggregateQuerySnapshotInternal::Create(
    Env& env, AggregateQueryInternal& aggregate_query_internal, int64_t count) {
  Local<Object> instance =
      env.Call(kCreateWithCount, aggregate_query_internal.ToJava(), count);
  return aggregate_query_internal.firestore_internal()
      ->NewAggregateQuerySnapshot(env, instance);
}

AggregateQuery AggregateQuerySnapshotInternal::query() const {
  Env env = GetEnv();
  Local<Object> query = env.Call(obj_, kGetQuery);
  return firestore_->NewAggregateQuery(env, query);
}

int64_t AggregateQuerySnapshotInternal::count() const {
  Env env = GetEnv();
  return env.Call(obj_, kGetCount);
}

FieldValue AggregateQuerySnapshotInternal::Get(
    const AggregateField& aggregate_field) const {
  Env env = GetEnv();
  Local<Object> java_field =
      AggregateFieldConverter::Create(env, aggregate_field);
  Local<Object> value = env.Call(obj_, kGet, java_field);
  return FieldValueInternal::Create(env, value);
}

std::size_t AggregateQuerySnapshotInternal::Hash() const {
  Env env = GetEnv();
  return env.Call(obj_, kHashCode);
}

bool operator==(const AggregateQuerySnapshotInternal& lhs,
                const AggregateQuerySnapshotInternal& rhs) {
  return jni::EqualityCompareJni(lhs, rhs);
}

}  // namespace firestore
}  // namespace firebase
