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

#include "firebase/firestore.h"
#include "firestore_integration_test.h"

#include <stdexcept>
#include <utility>
#include <vector>

#include "firestore/src/common/macros.h"
#if defined(__ANDROID__)
#include "firestore/src/android/aggregate_query_android.h"
#include "firestore/src/common/wrapper_assertions.h"
#endif  // defined(__ANDROID__)

#include "gtest/gtest.h"

namespace firebase {
namespace firestore {

size_t AggregateQueryHash(const AggregateQuery& aggregate_query) {
  return aggregate_query.Hash();
}

namespace {

using AggregateQueryTest = FirestoreIntegrationTest;

TEST_F(AggregateQueryTest, DefaultConstructorReturnsInvalidObject) {
  AggregateQuery aggregate_query;
  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest,
       CopyConstructorAppliedToValidObjectReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  const AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery copied_aggregate_query(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  EXPECT_EQ(copied_aggregate_query.query(), query);
  EXPECT_TRUE(copied_aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest, CopyConstructorAppliedToDefaultReturnsEqualObject) {
  const AggregateQuery aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  AggregateQuery copied_aggregate_query(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(copied_aggregate_query.query(), Query());
  EXPECT_FALSE(copied_aggregate_query.is_valid());
}

TEST_F(
    AggregateQueryTest,
    DefaultObjectCopyAssignmentOperatorAppliedToValidObjectOperatorReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  const AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery copied_aggregate_query;

  EXPECT_EQ(copied_aggregate_query.query(), Query());
  EXPECT_FALSE(copied_aggregate_query.is_valid());

  copied_aggregate_query = aggregate_query;

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  EXPECT_EQ(copied_aggregate_query.query(), query);
  EXPECT_TRUE(copied_aggregate_query.is_valid());
}

TEST_F(
    AggregateQueryTest,
    DefaultObjectCopyAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  AggregateQuery copied_aggregate_query;

  EXPECT_EQ(copied_aggregate_query.query(), Query());
  EXPECT_FALSE(copied_aggregate_query.is_valid());

  copied_aggregate_query = aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(copied_aggregate_query.query(), Query());
  EXPECT_FALSE(copied_aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest,
       ValidObjectCopyAssignmentAppliedToValidObjectReturnsEqualObject) {
  const Query query1 = TestFirestore()->Collection("foo").Limit(10);
  const Query query2 = TestFirestore()->Collection("bar").Limit(20);
  const AggregateQuery aggregate_query = query1.Count();

  EXPECT_EQ(aggregate_query.query(), query1);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery copied_aggregate_query = query2.Count();

  EXPECT_EQ(copied_aggregate_query.query(), query2);
  EXPECT_TRUE(copied_aggregate_query.is_valid());

  copied_aggregate_query = aggregate_query;

  EXPECT_EQ(aggregate_query.query(), query1);
  EXPECT_TRUE(aggregate_query.is_valid());

  EXPECT_EQ(copied_aggregate_query.query(), query1);
  EXPECT_TRUE(copied_aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest,
       ValidObjectCopyAssignmentAppliedToDefaultReturnsEqualObject) {
  const AggregateQuery aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  const Query query = TestFirestore()->Collection("foo").Limit(10);
  AggregateQuery copied_aggregate_query = query.Count();

  EXPECT_EQ(copied_aggregate_query.query(), query);
  EXPECT_TRUE(copied_aggregate_query.is_valid());

  copied_aggregate_query = aggregate_query;

  EXPECT_EQ(copied_aggregate_query.query(), Query());
  EXPECT_FALSE(copied_aggregate_query.is_valid());

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest, CopyAssignmentAppliedSelfReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  aggregate_query = aggregate_query;

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest,
       CopyAssignmentAppliedToValidObjectReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  const AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery copied_aggregate_query = aggregate_query;

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  EXPECT_EQ(copied_aggregate_query.query(), query);
  EXPECT_TRUE(copied_aggregate_query.is_valid());
}

TEST_F(AggregateQueryTest,
       MoveConstructorAppliedToValidObjectReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery moved_snapshot_dest(std::move(aggregate_query));

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(moved_snapshot_dest.query(), query);
  EXPECT_TRUE(moved_snapshot_dest.is_valid());
}

TEST_F(AggregateQueryTest,
       MoveConstructorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuery aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  AggregateQuery moved_snapshot_dest(std::move(aggregate_query));

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(moved_snapshot_dest.query(), Query());
  EXPECT_FALSE(moved_snapshot_dest.is_valid());
}

TEST_F(
    AggregateQueryTest,
    DefaultObjectMoveAssignmentOperatorAppliedToValidObjectReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery snapshot_move_dest = std::move(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(snapshot_move_dest.query(), query);
  EXPECT_TRUE(snapshot_move_dest.is_valid());
}

TEST_F(
    AggregateQueryTest,
    DefaultObjectMoveAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuery aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  AggregateQuery snapshot_move_dest = std::move(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(snapshot_move_dest.query(), Query());
  EXPECT_FALSE(snapshot_move_dest.is_valid());
}

TEST_F(
    AggregateQueryTest,
    ValidObjectMoveAssignmentOperatorAppliedToValidObjectReturnsEqualObject) {
  const Query query1 = TestFirestore()->Collection("foo").Limit(10);
  const Query query2 = TestFirestore()->Collection("bar").Limit(20);
  AggregateQuery aggregate_query = query1.Count();

  EXPECT_EQ(aggregate_query.query(), query1);
  EXPECT_TRUE(aggregate_query.is_valid());

  AggregateQuery snapshot_move_dest = query2.Count();

  EXPECT_EQ(snapshot_move_dest.query(), query2);
  EXPECT_TRUE(snapshot_move_dest.is_valid());

  snapshot_move_dest = std::move(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(snapshot_move_dest.query(), query1);
  EXPECT_TRUE(snapshot_move_dest.is_valid());
}

TEST_F(AggregateQueryTest,
       MoveAssignmentOperatorAppliedToSelfReturnsEqualObject) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);

  AggregateQuery aggregate_query = query.Count();

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());

  aggregate_query = std::move(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), query);
  EXPECT_TRUE(aggregate_query.is_valid());
}

TEST_F(
    AggregateQueryTest,
    ValidObjectMoveAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuery aggregate_query;

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  const Query query = TestFirestore()->Collection("foo").Limit(10);
  AggregateQuery snapshot_move_dest = query.Count();

  EXPECT_EQ(snapshot_move_dest.query(), query);
  EXPECT_TRUE(snapshot_move_dest.is_valid());

  snapshot_move_dest = std::move(aggregate_query);

  EXPECT_EQ(aggregate_query.query(), Query());
  EXPECT_FALSE(aggregate_query.is_valid());

  EXPECT_EQ(snapshot_move_dest.query(), Query());
  EXPECT_FALSE(snapshot_move_dest.is_valid());
}

TEST_F(AggregateQueryTest, TestHashCode) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}}});
  Query query1 =
      collection.Limit(2).OrderBy("sort", Query::Direction::kAscending);
  Query query2 =
      collection.Limit(2).OrderBy("sort", Query::Direction::kDescending);
  EXPECT_NE(AggregateQueryHash(query1.Count()),
            AggregateQueryHash(query2.Count()));
  EXPECT_EQ(AggregateQueryHash(query1.Count()),
            AggregateQueryHash(query1.Count()));
}

TEST_F(AggregateQueryTest, CountMatchesAggregateWithCountField) {
  const Query query = TestFirestore()->Collection("foo").Limit(10);
  const AggregateQuery from_count = query.Count();
  const AggregateQuery from_vec = query.Aggregate({AggregateField::Count()});
  const AggregateQuery from_variadic = query.Aggregate(AggregateField::Count());

  EXPECT_EQ(from_count, from_vec);
  EXPECT_EQ(from_count, from_variadic);
  EXPECT_EQ(AggregateQueryHash(from_count), AggregateQueryHash(from_vec));
  EXPECT_EQ(AggregateQueryHash(from_count), AggregateQueryHash(from_variadic));
}

TEST_F(AggregateQueryTest, AggregateOverloadsEqualityOrderAndHash) {
  const CollectionReference collection = TestFirestore()->Collection("items");
  const Query query = collection.Limit(10);
  const std::vector<AggregateField> fields = {AggregateField::Count(),
                                              AggregateField::Sum("a")};
  const AggregateField count_lval = AggregateField::Count();
  const AggregateField sum_lval = AggregateField::Sum("a");

  const AggregateQuery from_vec = query.Aggregate(fields);
  const AggregateQuery from_braced =
      query.Aggregate({AggregateField::Count(), AggregateField::Sum("a")});
  const AggregateQuery from_rvals =
      query.Aggregate(AggregateField::Count(), AggregateField::Sum("a"));
  const AggregateQuery from_lvals = query.Aggregate(count_lval, sum_lval);
  const AggregateQuery from_collection = collection.Limit(10).Aggregate(
      AggregateField::Count(), AggregateField::Sum("a"));

  EXPECT_EQ(from_vec, from_braced);
  EXPECT_EQ(from_vec, from_rvals);
  EXPECT_EQ(from_vec, from_lvals);
  EXPECT_EQ(from_vec, from_collection);
  EXPECT_EQ(AggregateQueryHash(from_vec), AggregateQueryHash(from_braced));
  EXPECT_EQ(AggregateQueryHash(from_vec), AggregateQueryHash(from_rvals));

  // Order and multiplicity sensitivity.
  const AggregateQuery reversed =
      query.Aggregate(AggregateField::Sum("a"), AggregateField::Count());
  EXPECT_NE(from_vec, reversed);

  const AggregateQuery single_sum = query.Aggregate(AggregateField::Sum("a"));
  const AggregateQuery dup_sum =
      query.Aggregate(AggregateField::Sum("a"), AggregateField::Sum("a"));
  EXPECT_NE(single_sum, dup_sum);

  // Distinct aggregations over the same base Query have distinct equality/hash.
  const AggregateQuery avg_a = query.Aggregate(AggregateField::Average("a"));
  const AggregateQuery sum_b = query.Aggregate(AggregateField::Sum("b"));
  EXPECT_NE(single_sum, avg_a);
  EXPECT_NE(single_sum, sum_b);
  EXPECT_NE(AggregateQueryHash(single_sum), AggregateQueryHash(avg_a));
  EXPECT_NE(AggregateQueryHash(single_sum), AggregateQueryHash(sum_b));
}

TEST_F(AggregateQueryTest, InvalidQueryAndInvalidArguments) {
  EXPECT_FALSE(Query().Aggregate({AggregateField::Count()}).is_valid());
  EXPECT_FALSE(Query().Aggregate({}).is_valid());
  EXPECT_FALSE(Query().Aggregate(AggregateField::Count()).is_valid());

#if FIRESTORE_HAVE_EXCEPTIONS
  const Query query = TestFirestore()->Collection("foo");
  EXPECT_THROW(query.Aggregate({}), std::invalid_argument);

  AggregateField moved_from = AggregateField::Sum("score");
  AggregateField sink(std::move(moved_from));
  (void)sink;
  EXPECT_THROW(query.Aggregate({moved_from}), std::invalid_argument);
  EXPECT_THROW(query.Aggregate(moved_from), std::invalid_argument);

  AggregateField moved_from_count = AggregateField::Count();
  AggregateField count_sink(std::move(moved_from_count));
  (void)count_sink;
  EXPECT_THROW(query.Aggregate({moved_from_count}), std::invalid_argument);
  EXPECT_THROW(query.Aggregate(moved_from_count), std::invalid_argument);

  AggregateField sum_overwritten = AggregateField::Sum("a");
  AggregateField count_move_src = AggregateField::Count();
  sum_overwritten = std::move(count_move_src);
  EXPECT_THROW(query.Aggregate(count_move_src), std::invalid_argument);

  AggregateField sum_overwritten_avg = AggregateField::Sum("a");
  AggregateField avg_move_src = AggregateField::Average("b");
  sum_overwritten_avg = std::move(avg_move_src);
  EXPECT_THROW(query.Aggregate(avg_move_src), std::invalid_argument);
#endif  // FIRESTORE_HAVE_EXCEPTIONS
}

#if defined(__ANDROID__)
TEST(QueryTestAndroidStub, Construction) {
  testutil::AssertWrapperConstructionContract<AggregateQuery>();
}

TEST(QueryTestAndroidStub, Assignment) {
  testutil::AssertWrapperAssignmentContract<AggregateQuery>();
}
#endif  // defined(__ANDROID__)

}  // namespace
}  // namespace firestore
}  // namespace firebase
