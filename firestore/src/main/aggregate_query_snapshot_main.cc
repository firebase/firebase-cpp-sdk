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

#include "firestore/src/main/aggregate_query_snapshot_main.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include "Firestore/Protos/nanopb/google/firestore/v1/document.nanopb.h"
#include "Firestore/core/src/model/value_util.h"
#include "Firestore/core/src/nanopb/nanopb_util.h"
#include "Firestore/core/src/util/hashing.h"
#include "absl/types/optional.h"
#include "firestore/src/common/exception_common.h"
#include "firestore/src/common/hard_assert_common.h"
#include "firestore/src/include/firebase/firestore/document_snapshot.h"
#include "firestore/src/main/converter_main.h"
#include "firestore/src/main/document_snapshot_main.h"
#include "firestore/src/main/util_main.h"

namespace firebase {
namespace firestore {
namespace {

std::size_t HashProtoValue(const google_firestore_v1_Value& value) {
  switch (value.which_value_type) {
    case google_firestore_v1_Value_null_value_tag:
      return util::Hash(static_cast<int>(value.which_value_type));
    case google_firestore_v1_Value_integer_value_tag:
      return util::Hash(static_cast<int>(value.which_value_type),
                        value.integer_value);
    case google_firestore_v1_Value_double_value_tag: {
      constexpr uint64_t kCanonicalNaNBits = 0x7ff8000000000000ULL;
      uint64_t bits = 0;
      if (std::isnan(value.double_value)) {
        bits = kCanonicalNaNBits;
      } else {
        std::memcpy(&bits, &value.double_value, sizeof(bits));
      }
      return util::Hash(static_cast<int>(value.which_value_type), bits);
    }
    default:
      return util::Hash(static_cast<int>(value.which_value_type),
                        model::CanonicalId(value));
  }
}

bool ResultEntriesEqual(const model::ObjectValue& lhs,
                        const model::ObjectValue& rhs) {
  google_firestore_v1_Value lhs_root = lhs.Get();
  google_firestore_v1_Value rhs_root = rhs.Get();
  if (lhs_root.which_value_type != google_firestore_v1_Value_map_value_tag ||
      rhs_root.which_value_type != google_firestore_v1_Value_map_value_tag) {
    return model::Equals(lhs_root, rhs_root);
  }
  const google_firestore_v1_MapValue& lhs_map = lhs_root.map_value;
  const google_firestore_v1_MapValue& rhs_map = rhs_root.map_value;
  if (lhs_map.fields_count != rhs_map.fields_count) {
    return false;
  }
  for (pb_size_t i = 0; i < lhs_map.fields_count; ++i) {
    if (nanopb::MakeStringView(lhs_map.fields[i].key) !=
            nanopb::MakeStringView(rhs_map.fields[i].key) ||
        !model::Equals(lhs_map.fields[i].value, rhs_map.fields[i].value)) {
      return false;
    }
  }
  return true;
}

}  // namespace

AggregateQuerySnapshotInternal::AggregateQuerySnapshotInternal(
    api::AggregateQuery&& aggregate_query, model::ObjectValue&& result)
    : aggregate_query_(std::move(aggregate_query)),
      result_(std::move(result)) {}

FirestoreInternal* AggregateQuerySnapshotInternal::firestore_internal() {
  return GetFirestoreInternal(&aggregate_query_.query());
}

const FirestoreInternal* AggregateQuerySnapshotInternal::firestore_internal()
    const {
  return GetFirestoreInternal(&aggregate_query_.query());
}

AggregateQuery AggregateQuerySnapshotInternal::query() const {
  return MakePublic(api::AggregateQuery(aggregate_query_));
}

int64_t AggregateQuerySnapshotInternal::count() const {
  absl::optional<google_firestore_v1_Value> maybe_value = result_.Get("count");
  if (!maybe_value.has_value()) {
    SimpleThrowInvalidArgument(
        "AggregateField::Count() was not requested in the aggregation query.");
  }
  SIMPLE_HARD_ASSERT(maybe_value->which_value_type ==
                         google_firestore_v1_Value_integer_value_tag,
                     "Count aggregation result must be an integer.");
  return maybe_value->integer_value;
}

FieldValue AggregateQuerySnapshotInternal::Get(
    const AggregateField& aggregate_field) const {
  const std::string alias = aggregate_field.alias();
  absl::optional<google_firestore_v1_Value> maybe_value = result_.Get(alias);
  if (!maybe_value.has_value()) {
    SimpleThrowInvalidArgument(aggregate_field.ToString() +
                               " was not requested in the aggregation query.");
  }
  return DocumentSnapshotInternal::ConvertAnyValue(
      *maybe_value, aggregate_query_.query().firestore(),
      DocumentSnapshot::ServerTimestampBehavior::kDefault);
}

std::size_t AggregateQuerySnapshotInternal::Hash() const {
  std::size_t hash = aggregate_query_.Hash();
  google_firestore_v1_Value root = result_.Get();
  if (root.which_value_type == google_firestore_v1_Value_map_value_tag) {
    const google_firestore_v1_MapValue& map = root.map_value;
    for (pb_size_t i = 0; i < map.fields_count; ++i) {
      const google_firestore_v1_MapValue_FieldsEntry& entry = map.fields[i];
      hash = util::Hash(hash, nanopb::MakeStringView(entry.key),
                        HashProtoValue(entry.value));
    }
  }
  return hash;
}

bool operator==(const AggregateQuerySnapshotInternal& lhs,
                const AggregateQuerySnapshotInternal& rhs) {
  return lhs.aggregate_query_ == rhs.aggregate_query_ &&
         ResultEntriesEqual(lhs.result_, rhs.result_);
}

}  // namespace firestore
}  // namespace firebase
