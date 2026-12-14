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

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "firebase/firestore.h"
#include "firebase_test_framework.h"
#include "firestore/src/common/macros.h"
#include "firestore_integration_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "util/future_test_util.h"

namespace firebase {
namespace firestore {

std::size_t AggregateQuerySnapshotHash(const AggregateQuerySnapshot& snapshot);

namespace {

using AggregateQueryIntegrationTest = FirestoreIntegrationTest;

TEST_F(AggregateQueryIntegrationTest, SingleCountSumAverageAndCombined) {
  RUN_TEST_ONLY_AGAINST_FIRESTORE_EMULATOR;
  CollectionReference collection = Collection({
      {"a",
       {{"score", FieldValue::Integer(10)},
        {"weight", FieldValue::Double(1.5)}}},
      {"b",
       {{"score", FieldValue::Integer(20)},
        {"weight", FieldValue::Double(2.5)}}},
      {"c",
       {{"score", FieldValue::Integer(30)},
        {"weight", FieldValue::Double(5.0)}}},
  });

  // Single Count via vector overload.
  AggregateQuery count_query = collection.Aggregate({AggregateField::Count()});
  AggregateQuerySnapshot count_snap = ReadAggregate(count_query);
  EXPECT_EQ(count_snap.query(), count_query);
  EXPECT_EQ(count_snap.count(), 3);
  FieldValue count_val = count_snap.Get(AggregateField::Count());
  EXPECT_TRUE(count_val.is_valid());
  EXPECT_EQ(count_val.type(), FieldValue::Type::kInteger);
  EXPECT_EQ(count_val.integer_value(), 3);

  // Single Sum (int) via variadic overload.
  AggregateQuery sum_query = collection.Aggregate(AggregateField::Sum("score"));
  AggregateQuerySnapshot sum_snap = ReadAggregate(sum_query);
  FieldValue sum_val = sum_snap.Get(AggregateField::Sum("score"));
  EXPECT_TRUE(sum_val.is_valid());
  EXPECT_EQ(sum_val.type(), FieldValue::Type::kInteger);
  EXPECT_EQ(sum_val.integer_value(), 60);

  // Single Average (double) via variadic overload.
  AggregateQuery avg_query =
      collection.Aggregate(AggregateField::Average("weight"));
  AggregateQuerySnapshot avg_snap = ReadAggregate(avg_query);
  FieldValue avg_val = avg_snap.Get(AggregateField::Average("weight"));
  EXPECT_TRUE(avg_val.is_valid());
  EXPECT_EQ(avg_val.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(avg_val.double_value(), 3.0);

  // Combined 5 aggregations in one RPC.
  AggregateQuery combined_query = collection.Aggregate(
      AggregateField::Count(), AggregateField::Sum("score"),
      AggregateField::Average("score"), AggregateField::Sum("weight"),
      AggregateField::Average("weight"));
  AggregateQuerySnapshot combined_snap = ReadAggregate(combined_query);
  EXPECT_EQ(combined_snap.query(), combined_query);
  EXPECT_EQ(combined_snap.count(), 3);
  EXPECT_EQ(combined_snap.Get(AggregateField::Count()), FieldValue::Integer(3));
  EXPECT_EQ(combined_snap.Get(AggregateField::Sum("score")),
            FieldValue::Integer(60));
  FieldValue avg_score = combined_snap.Get(AggregateField::Average("score"));
  EXPECT_EQ(avg_score.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(avg_score.double_value(), 20.0);
  FieldValue sum_weight = combined_snap.Get(AggregateField::Sum("weight"));
  EXPECT_EQ(sum_weight.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(sum_weight.double_value(), 9.0);
  FieldValue avg_weight = combined_snap.Get(AggregateField::Average("weight"));
  EXPECT_EQ(avg_weight.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(avg_weight.double_value(), 3.0);
}

TEST_F(AggregateQueryIntegrationTest, MixedIntAndDoubleSumAndAverage) {
  CollectionReference collection = Collection({
      {"a", {{"val", FieldValue::Integer(10)}}},
      {"b", {{"val", FieldValue::Double(24.5)}}},
      {"c", {{"val", FieldValue::Double(25.5)}}},
  });

  AggregateQuery query = collection.Aggregate(AggregateField::Sum("val"),
                                              AggregateField::Average("val"));
  AggregateQuerySnapshot snapshot = ReadAggregate(query);

  // Sum with any double input returns kDouble even when mathematically integral
  // (10 + 24.5 + 25.5 == 60.0).
  FieldValue sum_val = snapshot.Get(AggregateField::Sum("val"));
  EXPECT_TRUE(sum_val.is_valid());
  EXPECT_EQ(sum_val.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(sum_val.double_value(), 60.0);

  FieldValue avg_val = snapshot.Get(AggregateField::Average("val"));
  EXPECT_TRUE(avg_val.is_valid());
  EXPECT_EQ(avg_val.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(avg_val.double_value(), 20.0);
}

TEST_F(AggregateQueryIntegrationTest, QueryCompositionFiltersOrderingBounds) {
  RUN_TEST_ONLY_AGAINST_FIRESTORE_EMULATOR;
  CollectionReference collection = Collection({
      {"a",
       {{"group", FieldValue::String("x")}, {"val", FieldValue::Integer(10)}}},
      {"b",
       {{"group", FieldValue::String("x")}, {"val", FieldValue::Integer(20)}}},
      {"c",
       {{"group", FieldValue::String("x")}, {"val", FieldValue::Integer(30)}}},
      {"d",
       {{"group", FieldValue::String("y")}, {"val", FieldValue::Integer(40)}}},
      {"e",
       {{"group", FieldValue::String("z")}, {"val", FieldValue::Integer(50)}}},
  });

  // WhereEqualTo
  AggregateQuerySnapshot eq_snap = ReadAggregate(
      collection.WhereEqualTo("group", FieldValue::String("x"))
          .Aggregate(AggregateField::Count(), AggregateField::Sum("val"),
                     AggregateField::Average("val")));
  EXPECT_EQ(eq_snap.count(), 3);
  EXPECT_EQ(eq_snap.Get(AggregateField::Sum("val")), FieldValue::Integer(60));
  EXPECT_DOUBLE_EQ(eq_snap.Get(AggregateField::Average("val")).double_value(),
                   20.0);

  // WhereGreaterThan
  AggregateQuerySnapshot gt_snap = ReadAggregate(
      collection.WhereGreaterThan("val", FieldValue::Integer(20))
          .Aggregate(AggregateField::Count(), AggregateField::Sum("val")));
  EXPECT_EQ(gt_snap.count(), 3);
  EXPECT_EQ(gt_snap.Get(AggregateField::Sum("val")), FieldValue::Integer(120));

  // WhereIn
  AggregateQuerySnapshot in_snap = ReadAggregate(
      collection
          .WhereIn("group", {FieldValue::String("y"), FieldValue::String("z")})
          .Aggregate(AggregateField::Count(), AggregateField::Sum("val"),
                     AggregateField::Average("val")));
  EXPECT_EQ(in_snap.count(), 2);
  EXPECT_EQ(in_snap.Get(AggregateField::Sum("val")), FieldValue::Integer(90));
  EXPECT_DOUBLE_EQ(in_snap.Get(AggregateField::Average("val")).double_value(),
                   45.0);

  // OrderBy + Limit
  AggregateQuerySnapshot limit_snap = ReadAggregate(
      collection.OrderBy("val", Query::Direction::kAscending)
          .Limit(2)
          .Aggregate(AggregateField::Count(), AggregateField::Sum("val")));
  EXPECT_EQ(limit_snap.count(), 2);
  EXPECT_EQ(limit_snap.Get(AggregateField::Sum("val")),
            FieldValue::Integer(30));

  // OrderBy + LimitToLast
  AggregateQuerySnapshot limit_last_snap = ReadAggregate(
      collection.OrderBy("val", Query::Direction::kAscending)
          .LimitToLast(2)
          .Aggregate(AggregateField::Count(), AggregateField::Sum("val")));
  EXPECT_EQ(limit_last_snap.count(), 2);
  EXPECT_EQ(limit_last_snap.Get(AggregateField::Sum("val")),
            FieldValue::Integer(90));

  // OrderBy + StartAt + EndAt
  AggregateQuerySnapshot bounds_snap = ReadAggregate(
      collection.OrderBy("val", Query::Direction::kAscending)
          .StartAt({FieldValue::Integer(20)})
          .EndAt({FieldValue::Integer(40)})
          .Aggregate(AggregateField::Count(), AggregateField::Sum("val"),
                     AggregateField::Average("val")));
  EXPECT_EQ(bounds_snap.count(), 3);
  EXPECT_EQ(bounds_snap.Get(AggregateField::Sum("val")),
            FieldValue::Integer(90));
  EXPECT_DOUBLE_EQ(
      bounds_snap.Get(AggregateField::Average("val")).double_value(), 30.0);
}

TEST_F(AggregateQueryIntegrationTest, CollectionGroupAggregation) {
  RUN_TEST_ONLY_AGAINST_FIRESTORE_EMULATOR;
  Firestore* db = TestFirestore();
  std::string cg = "cg" + db->Collection("seed").Document().id();

  WriteBatch batch = db->batch();
  batch.Set(db->Document("parent1/doc1/" + cg + "/item1"),
            {{"amount", FieldValue::Integer(15)}});
  batch.Set(db->Document("parent2/doc2/" + cg + "/item2"),
            {{"amount", FieldValue::Integer(25)}});
  batch.Set(db->Document(cg + "/item3"), {{"amount", FieldValue::Integer(50)}});
  Await(batch.Commit());

  AggregateQuerySnapshot snap = ReadAggregate(db->CollectionGroup(cg).Aggregate(
      AggregateField::Count(), AggregateField::Sum("amount"),
      AggregateField::Average("amount")));
  EXPECT_EQ(snap.count(), 3);
  EXPECT_EQ(snap.Get(AggregateField::Sum("amount")), FieldValue::Integer(90));
  EXPECT_DOUBLE_EQ(snap.Get(AggregateField::Average("amount")).double_value(),
                   30.0);
}

TEST_F(AggregateQueryIntegrationTest, NestedAndSpecialCharacterFieldPaths) {
  RUN_TEST_ONLY_AGAINST_FIRESTORE_EMULATOR;
  CollectionReference collection = Collection({
      {"a",
       {{"nested", FieldValue::Map({{"score", FieldValue::Integer(10)}})},
        {"a.b", FieldValue::Integer(100)},
        {"~*/[]", FieldValue::Integer(7)}}},
      {"b",
       {{"nested", FieldValue::Map({{"score", FieldValue::Integer(30)}})},
        {"a.b", FieldValue::Integer(200)},
        {"~*/[]", FieldValue::Integer(13)}}},
  });

  FieldPath dotted_path({"a.b"});
  FieldPath special_path({"~*/[]"});
  AggregateQuery query = collection.Aggregate(
      AggregateField::Sum("nested.score"),
      AggregateField::Average(FieldPath({"nested", "score"})),
      AggregateField::Sum(dotted_path), AggregateField::Sum(special_path),
      AggregateField::Average(special_path));
  AggregateQuerySnapshot snap = ReadAggregate(query);

  EXPECT_EQ(snap.Get(AggregateField::Sum("nested.score")),
            FieldValue::Integer(40));
  EXPECT_EQ(snap.Get(AggregateField::Sum(FieldPath({"nested", "score"}))),
            FieldValue::Integer(40));
  EXPECT_DOUBLE_EQ(
      snap.Get(AggregateField::Average("nested.score")).double_value(), 20.0);
  EXPECT_EQ(snap.Get(AggregateField::Sum(dotted_path)),
            FieldValue::Integer(300));
  EXPECT_EQ(snap.Get(AggregateField::Sum(special_path)),
            FieldValue::Integer(20));
  EXPECT_DOUBLE_EQ(
      snap.Get(AggregateField::Average(special_path)).double_value(), 10.0);
}

TEST_F(AggregateQueryIntegrationTest,
       IntegerPrecisionAboveDoubleExactRangeAndExactMean) {
  RUN_TEST_ONLY_AGAINST_FIRESTORE_EMULATOR;
  constexpr int64_t kLarge = (int64_t{1} << 53) + 1;
  CollectionReference collection = Collection({
      {"a",
       {{"big", FieldValue::Integer(kLarge)},
        {"exact", FieldValue::Integer(10)}}},
      {"b",
       {{"big", FieldValue::Integer(2)}, {"exact", FieldValue::Integer(20)}}},
  });

  AggregateQuerySnapshot snap = ReadAggregate(collection.Aggregate(
      AggregateField::Sum("big"), AggregateField::Average("exact")));

  FieldValue big_sum = snap.Get(AggregateField::Sum("big"));
  EXPECT_EQ(big_sum.type(), FieldValue::Type::kInteger);
  EXPECT_EQ(big_sum.integer_value(), kLarge + 2);

  FieldValue exact_avg = snap.Get(AggregateField::Average("exact"));
  EXPECT_EQ(exact_avg.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(exact_avg.double_value(), 15.0);
}

TEST_F(AggregateQueryIntegrationTest, NumericOverflowNaNAndSubnormalUnderflow) {
  RUN_TEST_ONLY_AGAINST_FIRESTORE_EMULATOR;
  // INT64_MAX + INT64_MAX overflows int64_t -> kDouble.
  CollectionReference int_overflow_col = Collection({
      {"a", {{"x", FieldValue::Integer(std::numeric_limits<int64_t>::max())}}},
      {"b", {{"x", FieldValue::Integer(std::numeric_limits<int64_t>::max())}}},
  });
  AggregateQuerySnapshot int_overflow_snap =
      ReadAggregate(int_overflow_col.Aggregate(AggregateField::Sum("x")));
  FieldValue int_overflow_val = int_overflow_snap.Get(AggregateField::Sum("x"));
  EXPECT_EQ(int_overflow_val.type(), FieldValue::Type::kDouble);
  EXPECT_GT(int_overflow_val.double_value(), 0.0);

  // DBL_MAX + DBL_MAX overflows double -> +INFINITY; negative -> -INFINITY.
  constexpr double kMaxDbl = std::numeric_limits<double>::max();
  CollectionReference dbl_overflow_col = Collection({
      {"a",
       {{"pos", FieldValue::Double(kMaxDbl)},
        {"neg", FieldValue::Double(-kMaxDbl)}}},
      {"b",
       {{"pos", FieldValue::Double(kMaxDbl)},
        {"neg", FieldValue::Double(-kMaxDbl)}}},
  });
  AggregateQuerySnapshot dbl_overflow_snap =
      ReadAggregate(dbl_overflow_col.Aggregate(
          AggregateField::Sum("pos"), AggregateField::Average("pos"),
          AggregateField::Sum("neg"), AggregateField::Average("neg")));
  FieldValue pos_sum = dbl_overflow_snap.Get(AggregateField::Sum("pos"));
  EXPECT_EQ(pos_sum.type(), FieldValue::Type::kDouble);
  EXPECT_TRUE(std::isinf(pos_sum.double_value()) &&
              pos_sum.double_value() > 0.0);
  FieldValue pos_avg = dbl_overflow_snap.Get(AggregateField::Average("pos"));
  EXPECT_EQ(pos_avg.type(), FieldValue::Type::kDouble);
  EXPECT_TRUE(std::isinf(pos_avg.double_value()) &&
              pos_avg.double_value() > 0.0);
  FieldValue neg_sum = dbl_overflow_snap.Get(AggregateField::Sum("neg"));
  EXPECT_EQ(neg_sum.type(), FieldValue::Type::kDouble);
  EXPECT_TRUE(std::isinf(neg_sum.double_value()) &&
              neg_sum.double_value() < 0.0);
  FieldValue neg_avg = dbl_overflow_snap.Get(AggregateField::Average("neg"));
  EXPECT_EQ(neg_avg.type(), FieldValue::Type::kDouble);
  EXPECT_TRUE(std::isinf(neg_avg.double_value()) &&
              neg_avg.double_value() < 0.0);

  // NaN propagates and produces equal snapshots with matching hashes.
  CollectionReference nan_col = Collection({
      {"a", {{"x", FieldValue::Double(NAN)}}},
      {"b", {{"x", FieldValue::Integer(10)}}},
  });
  AggregateQuery nan_query =
      nan_col.Aggregate(AggregateField::Sum("x"), AggregateField::Average("x"));
  AggregateQuerySnapshot nan_snap1 = ReadAggregate(nan_query);
  AggregateQuerySnapshot nan_snap2 = ReadAggregate(nan_query);
  FieldValue nan_sum = nan_snap1.Get(AggregateField::Sum("x"));
  FieldValue nan_avg = nan_snap1.Get(AggregateField::Average("x"));
  EXPECT_EQ(nan_sum.type(), FieldValue::Type::kDouble);
  EXPECT_TRUE(std::isnan(nan_sum.double_value()));
  EXPECT_EQ(nan_avg.type(), FieldValue::Type::kDouble);
  EXPECT_TRUE(std::isnan(nan_avg.double_value()));
  EXPECT_EQ(nan_snap1, nan_snap2);
  EXPECT_EQ(AggregateQuerySnapshotHash(nan_snap1),
            AggregateQuerySnapshotHash(nan_snap2));

  // Subnormal underflow: denorm_min() averaged across 2 docs -> 0.0.
  CollectionReference underflow_col = Collection({
      {"a",
       {{"x", FieldValue::Double(std::numeric_limits<double>::denorm_min())}}},
      {"b", {{"x", FieldValue::Double(0.0)}}},
  });
  AggregateQuerySnapshot underflow_snap =
      ReadAggregate(underflow_col.Aggregate(AggregateField::Average("x")));
  FieldValue underflow_val = underflow_snap.Get(AggregateField::Average("x"));
  EXPECT_EQ(underflow_val.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(underflow_val.double_value(), 0.0);
}

TEST_F(AggregateQueryIntegrationTest, MixedNumericAndNonNumericFields) {
  CollectionReference collection = Collection({
      {"int_doc", {{"val", FieldValue::Integer(10)}}},
      {"dbl_doc", {{"val", FieldValue::Double(30.0)}}},
      {"str_doc", {{"val", FieldValue::String("not-a-number")}}},
      {"bool_doc", {{"val", FieldValue::Boolean(true)}}},
      {"map_doc", {{"val", FieldValue::Map({{"k", FieldValue::Integer(99)}})}}},
      {"arr_doc", {{"val", FieldValue::Array({FieldValue::Integer(99)})}}},
      {"null_doc", {{"val", FieldValue::Null()}}},
      {"missing_doc", {{"other", FieldValue::Integer(99)}}},
  });

  // Standalone Count sees all 8 documents; combining Count with Sum/Average on
  // "val" applies Firestore's implicit existence filter on "val" (7 documents)
  // while Sum and Average ignore the 5 non-numeric "val" values.
  EXPECT_EQ(ReadAggregate(collection.Count()).count(), 8);

  AggregateQuerySnapshot snap = ReadAggregate(
      collection.Aggregate(AggregateField::Count(), AggregateField::Sum("val"),
                           AggregateField::Average("val")));
  EXPECT_EQ(snap.count(), 7);
  FieldValue sum_val = snap.Get(AggregateField::Sum("val"));
  EXPECT_EQ(sum_val.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(sum_val.double_value(), 40.0);
  FieldValue avg_val = snap.Get(AggregateField::Average("val"));
  EXPECT_EQ(avg_val.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(avg_val.double_value(), 20.0);
}

TEST_F(AggregateQueryIntegrationTest, EmptyResultSetAndZeroNumericValues) {
  CollectionReference empty_col = Collection();
  AggregateQuerySnapshot empty_snap = ReadAggregate(
      empty_col.Aggregate(AggregateField::Count(), AggregateField::Sum("val"),
                          AggregateField::Average("val")));
  EXPECT_EQ(empty_snap.count(), 0);
  EXPECT_EQ(empty_snap.Get(AggregateField::Count()), FieldValue::Integer(0));
  EXPECT_EQ(empty_snap.Get(AggregateField::Sum("val")), FieldValue::Integer(0));
  FieldValue empty_avg = empty_snap.Get(AggregateField::Average("val"));
  EXPECT_TRUE(empty_avg.is_valid());
  EXPECT_TRUE(empty_avg.is_null());

  CollectionReference non_numeric_col = Collection({
      {"a", {{"val", FieldValue::String("abc")}}},
      {"b", {{"val", FieldValue::Null()}}},
  });
  AggregateQuerySnapshot non_num_snap = ReadAggregate(non_numeric_col.Aggregate(
      AggregateField::Count(), AggregateField::Sum("val"),
      AggregateField::Average("val")));
  EXPECT_EQ(non_num_snap.count(), 2);
  EXPECT_EQ(non_num_snap.Get(AggregateField::Sum("val")),
            FieldValue::Integer(0));
  FieldValue non_num_avg = non_num_snap.Get(AggregateField::Average("val"));
  EXPECT_TRUE(non_num_avg.is_valid());
  EXPECT_TRUE(non_num_avg.is_null());
}

TEST_F(AggregateQueryIntegrationTest,
       DuplicateFieldsLongPathDocumentIdAndServerLimit) {
  std::string long_field(1499, 'a');
  CollectionReference collection = Collection({
      {"d1",
       {{"score", FieldValue::Integer(4)},
        {long_field, FieldValue::Integer(100)}}},
      {"d2",
       {{"score", FieldValue::Integer(6)},
        {long_field, FieldValue::Integer(200)}}},
  });

  // Duplicate AggregateField entries succeed and return identical values.
  AggregateQuery dup_query = collection.Aggregate(
      AggregateField::Sum("score"), AggregateField::Sum("score"),
      AggregateField::Count(), AggregateField::Count());
  AggregateQuerySnapshot dup_snap = ReadAggregate(dup_query);
  EXPECT_EQ(dup_snap.count(), 2);
  EXPECT_EQ(dup_snap.Get(AggregateField::Sum("score")),
            FieldValue::Integer(10));

  // 1,499-byte field path succeeds via wire alias remapping.
  AggregateQuery long_query =
      collection.Aggregate(AggregateField::Sum(FieldPath({long_field})),
                           AggregateField::Average(FieldPath({long_field})));
  AggregateQuerySnapshot long_snap = ReadAggregate(long_query);
  EXPECT_EQ(long_snap.Get(AggregateField::Sum(FieldPath({long_field}))),
            FieldValue::Integer(300));
  EXPECT_DOUBLE_EQ(
      long_snap.Get(AggregateField::Average(FieldPath({long_field})))
          .double_value(),
      150.0);

  // FieldPath::DocumentId() in Sum/Average is rejected cleanly by the server
  // with kErrorInvalidArgument rather than crashing the client.
  AggregateQuery doc_id_query =
      collection.Aggregate(AggregateField::Sum(FieldPath::DocumentId()),
                           AggregateField::Average(FieldPath::DocumentId()));
  Future<AggregateQuerySnapshot> doc_id_future =
      doc_id_query.Get(AggregateSource::kServer);
  WaitFor(doc_id_future);
  EXPECT_EQ(doc_id_future.status(), FutureStatus::kFutureStatusComplete);
  EXPECT_EQ(doc_id_future.error(), Error::kErrorInvalidArgument);

  // Exceeding the 5-aggregation server limit fails with kErrorInvalidArgument.
  AggregateQuery over_limit_query = collection.Aggregate(
      {AggregateField::Count(), AggregateField::Sum("f1"),
       AggregateField::Sum("f2"), AggregateField::Sum("f3"),
       AggregateField::Sum("f4"), AggregateField::Sum("f5")});
  Future<AggregateQuerySnapshot> over_limit_future =
      over_limit_query.Get(AggregateSource::kServer);
  WaitFor(over_limit_future);
  EXPECT_EQ(over_limit_future.status(), FutureStatus::kFutureStatusComplete);
  EXPECT_EQ(over_limit_future.error(), Error::kErrorInvalidArgument);
}

#if FIRESTORE_HAVE_EXCEPTIONS
TEST_F(AggregateQueryIntegrationTest,
       UnrequestedFieldOrCountThrowsInvalidArgument) {
  CollectionReference collection = Collection({
      {"a", {{"score", FieldValue::Integer(10)}}},
  });

  AggregateQuerySnapshot snap =
      ReadAggregate(collection.Aggregate(AggregateField::Sum("score")));
  EXPECT_EQ(snap.Get(AggregateField::Sum("score")), FieldValue::Integer(10));
  EXPECT_THROW(snap.Get(AggregateField::Average("score")),
               std::invalid_argument);
  EXPECT_THROW(snap.Get(AggregateField::Sum("other")), std::invalid_argument);
  EXPECT_THROW(snap.Get(AggregateField::Count()), std::invalid_argument);
  EXPECT_THROW(snap.count(), std::invalid_argument);
}
#endif  // FIRESTORE_HAVE_EXCEPTIONS

TEST_F(AggregateQueryIntegrationTest, TerminateWhileAggregateGetInFlight) {
  Firestore* db = TestFirestore("terminate_aggregate_test");
  CollectionReference collection = db->Collection("terminate_agg_col");
  WriteDocument(collection.Document("d1"),
                {{"score", FieldValue::Integer(42)}});

  AggregateQuery query = collection.Aggregate(AggregateField::Count(),
                                              AggregateField::Sum("score"));
  Future<AggregateQuerySnapshot> agg_future =
      query.Get(AggregateSource::kServer);
  Future<void> terminate_future = db->Terminate();

  EXPECT_THAT(terminate_future, FutureSucceeds());
  // Per Firestore::Terminate() docs, in-flight server requests may remain
  // pending if Terminate() shuts down the datastore before the RPC completes.
  // Verify either clean completion or safe teardown without crashing.
  if (agg_future.status() == FutureStatus::kFutureStatusComplete &&
      agg_future.error() == Error::kErrorOk) {
    ASSERT_NE(agg_future.result(), nullptr);
    EXPECT_EQ(agg_future.result()->count(), 1);
    EXPECT_EQ(agg_future.result()->Get(AggregateField::Sum("score")),
              FieldValue::Integer(42));
  }
  DeleteFirestore(db);
}

}  // namespace
}  // namespace firestore
}  // namespace firebase
