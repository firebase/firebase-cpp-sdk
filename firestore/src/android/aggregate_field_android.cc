/*
 * Copyright 2026 Google LLC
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

#include "firestore/src/android/aggregate_field_android.h"

#include "firestore/src/android/field_path_android.h"
#include "firestore/src/common/hard_assert_common.h"
#include "firestore/src/common/macros.h"
#include "firestore/src/jni/env.h"
#include "firestore/src/jni/loader.h"
#include "firestore/src/jni/object.h"

namespace firebase {
namespace firestore {
namespace {

using jni::Env;
using jni::Local;
using jni::Object;
using jni::StaticMethod;

constexpr char kClassName[] =
    PROGUARD_KEEP_CLASS "com/google/firebase/firestore/AggregateField";

StaticMethod<Object> kCount(
    "count",
    "()Lcom/google/firebase/firestore/AggregateField$CountAggregateField;");
StaticMethod<Object> kSum(
    "sum",
    "(Lcom/google/firebase/firestore/FieldPath;)"
    "Lcom/google/firebase/firestore/AggregateField$SumAggregateField;");
StaticMethod<Object> kAverage(
    "average",
    "(Lcom/google/firebase/firestore/FieldPath;)"
    "Lcom/google/firebase/firestore/AggregateField$AverageAggregateField;");

jclass aggregate_field_class = nullptr;

}  // namespace

void AggregateFieldConverter::Initialize(jni::Loader& loader) {
  aggregate_field_class = loader.LoadClass(kClassName, kCount, kSum, kAverage);
}

void AggregateFieldConverter::Terminate() { aggregate_field_class = nullptr; }

jclass AggregateFieldConverter::GetClass() {
  SIMPLE_HARD_ASSERT(aggregate_field_class != nullptr);
  return aggregate_field_class;
}

Local<Object> AggregateFieldConverter::Create(Env& env,
                                              const AggregateField& field) {
  switch (field.type()) {
    case AggregateField::Type::kInvalid:
      SIMPLE_HARD_FAIL("AggregateField is invalid.");
    case AggregateField::Type::kCount:
      return env.Call(kCount);
    case AggregateField::Type::kSum:
      SIMPLE_HARD_ASSERT(field.field_path().is_valid());
      return env.Call(kSum,
                      FieldPathConverter::Create(env, field.field_path()));
    case AggregateField::Type::kAverage:
      SIMPLE_HARD_ASSERT(field.field_path().is_valid());
      return env.Call(kAverage,
                      FieldPathConverter::Create(env, field.field_path()));
  }
  FIRESTORE_UNREACHABLE();
}

}  // namespace firestore
}  // namespace firebase
