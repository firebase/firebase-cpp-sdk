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

#ifndef FIREBASE_FIRESTORE_SRC_INCLUDE_FIREBASE_FIRESTORE_AGGREGATE_FIELD_H_
#define FIREBASE_FIRESTORE_SRC_INCLUDE_FIREBASE_FIRESTORE_AGGREGATE_FIELD_H_

#include <cstddef>
#include <functional>
#include <iosfwd>
#include <string>

#include "firebase/firestore/field_path.h"

namespace firebase {
namespace firestore {

/**
 * @brief Represents an aggregation that can be performed by Firestore on the
 * server as part of an AggregateQuery.
 */
class AggregateField final {
 public:
  AggregateField() = delete;

  /**
   * @brief Copy constructor.
   *
   * @param[in] other `AggregateField` to copy from.
   */
  AggregateField(const AggregateField& other);

  /**
   * @brief Move constructor.
   *
   * After being moved from, `AggregateField` is in an invalid state and must
   * not be passed to `Query::Aggregate()` or `AggregateQuerySnapshot::Get()`.
   *
   * @param[in] other `AggregateField` to move from.
   */
  AggregateField(AggregateField&& other) noexcept;

  ~AggregateField();

  /**
   * @brief Copy assignment operator.
   *
   * @param[in] other `AggregateField` to copy from.
   * @return Reference to the destination `AggregateField`.
   */
  AggregateField& operator=(const AggregateField& other);

  /**
   * @brief Move assignment operator.
   *
   * @param[in] other `AggregateField` to move from.
   * @return Reference to the destination `AggregateField`.
   */
  AggregateField& operator=(AggregateField&& other) noexcept;

  /**
   * @brief Creates an AggregateField that counts the number of documents in the
   * result set of a query.
   *
   * @return An AggregateField representing a count aggregation.
   */
  static AggregateField Count();

  /**
   * @brief Creates an AggregateField that calculates the sum of numeric values
   * at the given dot-separated field path.
   *
   * @param[in] field A dot-separated field path.
   * @return An AggregateField representing a sum aggregation over the field.
   */
  static AggregateField Sum(const std::string& field);

  /**
   * @brief Creates an AggregateField that calculates the sum of numeric values
   * at the given FieldPath.
   *
   * Pass an explicit `FieldPath` for multi-segment or braced-initialized paths
   * (for example, `AggregateField::Sum(FieldPath({"a", "b"}))`), matching
   * `Query::WhereEqualTo` and `Filter::EqualTo`.
   *
   * @param[in] field The FieldPath to aggregate.
   * @return An AggregateField representing a sum aggregation over the field.
   */
  static AggregateField Sum(const FieldPath& field);

  /**
   * @brief Creates an AggregateField that calculates the average of numeric
   * values at the given dot-separated field path.
   *
   * @param[in] field A dot-separated field path.
   * @return An AggregateField representing an average aggregation over the
   * field.
   */
  static AggregateField Average(const std::string& field);

  /**
   * @brief Creates an AggregateField that calculates the average of numeric
   * values at the given FieldPath.
   *
   * Pass an explicit `FieldPath` for multi-segment or braced-initialized paths
   * (for example, `AggregateField::Average(FieldPath({"a", "b"}))`), matching
   * `Query::WhereEqualTo` and `Filter::EqualTo`.
   *
   * @param[in] field The FieldPath to aggregate.
   * @return An AggregateField representing an average aggregation over the
   * field.
   */
  static AggregateField Average(const FieldPath& field);

  /**
   * @brief Returns a string representation of this `AggregateField` for
   * logging/debugging purposes.
   *
   * @note The exact string representation is unspecified and subject to change;
   * don't rely on the format of the string.
   *
   * @return A string representation of this `AggregateField`.
   */
  std::string ToString() const;

  /**
   * @brief Outputs the string representation of this `AggregateField` to the
   * given stream.
   *
   * @param[in] out The output stream.
   * @param[in] aggregate_field The `AggregateField` to write.
   * @return Reference to the output stream.
   */
  friend std::ostream& operator<<(std::ostream& out,
                                  const AggregateField& aggregate_field);

 private:
  enum class Type {
    kInvalid,
    kCount,
    kSum,
    kAverage,
  };

  friend bool operator==(const AggregateField& lhs, const AggregateField& rhs);
#if !defined(SWIG)
  friend struct std::hash<AggregateField>;
#endif  // !defined(SWIG)

  friend class AggregateFieldConverter;
  friend class AggregateQuerySnapshot;
  friend class AggregateQuerySnapshotInternal;
  friend class Query;
  friend class QueryInternal;

  explicit AggregateField(Type type);
  AggregateField(Type type, FieldPath field_path);

  Type type() const { return type_; }
  const FieldPath& field_path() const { return field_path_; }
  bool IsValid() const {
    return type_ == Type::kCount ||
           ((type_ == Type::kSum || type_ == Type::kAverage) &&
            field_path_.is_valid());
  }
#if !defined(__ANDROID__)
  std::string alias() const;
#endif  // !defined(__ANDROID__)
  std::size_t Hash() const;

  Type type_;
  FieldPath field_path_;
};

/** Checks `lhs` and `rhs` for equality. */
bool operator==(const AggregateField& lhs, const AggregateField& rhs);

/** Checks `lhs` and `rhs` for inequality. */
inline bool operator!=(const AggregateField& lhs, const AggregateField& rhs) {
  return !(lhs == rhs);
}

}  // namespace firestore
}  // namespace firebase

#if !defined(SWIG)
namespace std {
/**
 * A convenient specialization of std::hash for AggregateField.
 */
template <>
struct hash<firebase::firestore::AggregateField> {
  /**
   * @brief Calculates the hash of the argument.
   *
   * @note Specialization of `std::hash` is provided for convenience only. The
   * implementation is subject to change.
   *
   * @param[in] aggregate_field The `AggregateField` to hash.
   * @return The hash value of `aggregate_field`.
   */
  std::size_t operator()(
      const firebase::firestore::AggregateField& aggregate_field) const;
};
}  // namespace std
#endif  // !defined(SWIG)

#endif  // FIREBASE_FIRESTORE_SRC_INCLUDE_FIREBASE_FIRESTORE_AGGREGATE_FIELD_H_
