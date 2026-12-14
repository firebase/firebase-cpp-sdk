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

#include "firestore/src/include/firebase/firestore/aggregate_field.h"

#include <ostream>
#include <utility>

#include "firestore/src/common/exception_common.h"
#include "firestore/src/common/hard_assert_common.h"
#include "firestore/src/common/macros.h"

namespace firebase {
namespace firestore {

AggregateField::AggregateField(Type type) : type_(type) {}

AggregateField::AggregateField(Type type, FieldPath field_path)
    : type_(type), field_path_(std::move(field_path)) {}

AggregateField::AggregateField(const AggregateField& other)
    : type_(other.type_),
      field_path_(other.field_path_.is_valid() ? other.field_path_
                                               : FieldPath()) {}

AggregateField::AggregateField(AggregateField&& other) noexcept
    : type_(other.type_), field_path_(std::move(other.field_path_)) {
  other.type_ = Type::kInvalid;
  other.field_path_ = FieldPath();
}

AggregateField::~AggregateField() = default;

AggregateField& AggregateField::operator=(const AggregateField& other) {
  if (this == &other) {
    return *this;
  }
  type_ = other.type_;
  if (other.field_path_.is_valid()) {
    field_path_ = other.field_path_;
  } else {
    field_path_ = FieldPath();
  }
  return *this;
}

AggregateField& AggregateField::operator=(AggregateField&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  type_ = other.type_;
  field_path_ = std::move(other.field_path_);
  other.type_ = Type::kInvalid;
  other.field_path_ = FieldPath();
  return *this;
}

AggregateField AggregateField::Count() { return AggregateField(Type::kCount); }

AggregateField AggregateField::Sum(const std::string& field) {
  return AggregateField(Type::kSum, FieldPath::FromDotSeparatedString(field));
}

AggregateField AggregateField::Sum(const FieldPath& field) {
  if (!field.is_valid()) {
    SimpleThrowInvalidArgument(
        "Invalid FieldPath provided to AggregateField::Sum.");
  }
  return AggregateField(Type::kSum, field);
}

AggregateField AggregateField::Average(const std::string& field) {
  return AggregateField(Type::kAverage,
                        FieldPath::FromDotSeparatedString(field));
}

AggregateField AggregateField::Average(const FieldPath& field) {
  if (!field.is_valid()) {
    SimpleThrowInvalidArgument(
        "Invalid FieldPath provided to AggregateField::Average.");
  }
  return AggregateField(Type::kAverage, field);
}

std::string AggregateField::ToString() const {
  switch (type_) {
    case Type::kInvalid:
      return "AggregateField(invalid)";
    case Type::kCount:
      return "AggregateField(count)";
    case Type::kSum:
      if (!field_path_.is_valid()) {
        return "AggregateField(invalid)";
      }
      return "AggregateField(sum(" + field_path_.ToString() + "))";
    case Type::kAverage:
      if (!field_path_.is_valid()) {
        return "AggregateField(invalid)";
      }
      return "AggregateField(average(" + field_path_.ToString() + "))";
  }
  FIRESTORE_UNREACHABLE();
}

std::ostream& operator<<(std::ostream& out,
                         const AggregateField& aggregate_field) {
  return out << aggregate_field.ToString();
}

#if !defined(__ANDROID__)
std::string AggregateField::alias() const {
  switch (type_) {
    case Type::kInvalid:
      SIMPLE_HARD_FAIL("AggregateField is invalid.");
    case Type::kCount:
      return "count";
    case Type::kSum:
      SIMPLE_HARD_ASSERT(field_path_.is_valid(),
                         "AggregateField::Sum requires a valid FieldPath.");
      return "sum_" + field_path_.ToString();
    case Type::kAverage:
      SIMPLE_HARD_ASSERT(field_path_.is_valid(),
                         "AggregateField::Average requires a valid FieldPath.");
      return "avg_" + field_path_.ToString();
  }
  FIRESTORE_UNREACHABLE();
}
#endif  // !defined(__ANDROID__)

std::size_t AggregateField::Hash() const {
  std::size_t h1 = std::hash<int>{}(static_cast<int>(type_));
  std::size_t h2 =
      field_path_.is_valid() ? std::hash<FieldPath>{}(field_path_) : 0;
  return h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2));
}

bool operator==(const AggregateField& lhs, const AggregateField& rhs) {
  return lhs.type_ == rhs.type_ && lhs.field_path_ == rhs.field_path_;
}

}  // namespace firestore
}  // namespace firebase

namespace std {
std::size_t hash<firebase::firestore::AggregateField>::operator()(
    const firebase::firestore::AggregateField& aggregate_field) const {
  return aggregate_field.Hash();
}
}  // namespace std
