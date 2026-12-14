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

#include "firestore_integration_test.h"

#include "firebase/firestore.h"
#include "firestore/src/common/macros.h"

#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>
#include "gtest/gtest.h"

#if defined(__ANDROID__)
#include "firestore/src/android/aggregate_query_android.h"
#include "firestore/src/android/aggregate_query_snapshot_android.h"
#include "firestore/src/android/converter_android.h"
#include "firestore/src/jni/object.h"
#else
#include "Firestore/Protos/nanopb/google/firestore/v1/document.nanopb.h"
#include "Firestore/core/src/model/field_path.h"
#include "Firestore/core/src/model/object_value.h"
#include "Firestore/core/src/nanopb/message.h"
#include "firestore/src/main/aggregate_query_snapshot_main.h"
#include "firestore/src/main/converter_main.h"
#endif  // defined(__ANDROID__)

namespace firebase {
namespace firestore {

class AggregateQuerySnapshotTest : public FirestoreIntegrationTest {
 protected:
  static AggregateQuerySnapshot TestAggregateQuerySnapshot(
      AggregateQuery aggregate_query, const int count);
#if !defined(__ANDROID__)
  static AggregateQuerySnapshot TestAggregateQuerySnapshotWithObjectValue(
      AggregateQuery aggregate_query, model::ObjectValue result);
#endif  // !defined(__ANDROID__)
};

#if defined(__ANDROID__)
AggregateQuerySnapshot AggregateQuerySnapshotTest::TestAggregateQuerySnapshot(
    firebase::firestore::AggregateQuery aggregate_query, const int count) {
  AggregateQueryInternal* internal = GetInternal(&aggregate_query);
  FirestoreInternal* firestoreInternal = internal->firestore_internal();
  jni::Env env = firestoreInternal->GetEnv();
  return AggregateQuerySnapshotInternal::Create(env, *internal, count);
}
#else
AggregateQuerySnapshot AggregateQuerySnapshotTest::TestAggregateQuerySnapshot(
    firebase::firestore::AggregateQuery aggregate_query, const int count) {
  api::AggregateQuery aggregateQuery =
      GetInternal(&aggregate_query)->aggregate_query_;
  model::ObjectValue result;
  nanopb::Message<google_firestore_v1_Value> count_value;
  count_value->which_value_type = google_firestore_v1_Value_integer_value_tag;
  count_value->integer_value = count;
  result.Set(model::FieldPath{"count"}, std::move(count_value));
  return MakePublic(AggregateQuerySnapshotInternal(std::move(aggregateQuery),
                                                   std::move(result)));
}

AggregateQuerySnapshot
AggregateQuerySnapshotTest::TestAggregateQuerySnapshotWithObjectValue(
    firebase::firestore::AggregateQuery aggregate_query,
    model::ObjectValue result) {
  api::AggregateQuery aggregateQuery =
      GetInternal(&aggregate_query)->aggregate_query_;
  return MakePublic(AggregateQuerySnapshotInternal(std::move(aggregateQuery),
                                                   std::move(result)));
}
#endif  // defined(__ANDROID__)

std::size_t AggregateQuerySnapshotHash(const AggregateQuerySnapshot& snapshot) {
  return snapshot.Hash();
}

namespace {

TEST_F(AggregateQuerySnapshotTest, DefaultConstructorReturnsInvalidObject) {
  AggregateQuerySnapshot snapshot;
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_FALSE(snapshot.Get(AggregateField::Count()).is_valid());
  EXPECT_FALSE(snapshot.Get(AggregateField::Sum("a")).is_valid());
  EXPECT_FALSE(snapshot.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       CopyConstructorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuerySnapshot snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  AggregateQuerySnapshot copied_snapshot(snapshot);

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(copied_snapshot.count(), 0);
  EXPECT_EQ(copied_snapshot.query(), AggregateQuery());
  EXPECT_FALSE(copied_snapshot.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       CopyConstructorAppliedToValidObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 5);

  EXPECT_EQ(snapshot.count(), 5);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  AggregateQuerySnapshot copied_snapshot(snapshot);

  EXPECT_EQ(snapshot.count(), 5);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  EXPECT_EQ(copied_snapshot.count(), 5);
  EXPECT_EQ(copied_snapshot.query(), aggregate_query);
  EXPECT_TRUE(copied_snapshot.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    DefaultObjectCopyAssignmentOperatorAppliedToValidObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();
  const AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 7);

  AggregateQuerySnapshot snapshot_copy_dest;

  EXPECT_EQ(snapshot_copy_dest.count(), 0);
  EXPECT_EQ(snapshot_copy_dest.query(), AggregateQuery());
  EXPECT_FALSE(snapshot_copy_dest.is_valid());

  snapshot_copy_dest = snapshot;

  EXPECT_EQ(snapshot.count(), 7);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  EXPECT_EQ(snapshot_copy_dest.count(), 7);
  EXPECT_EQ(snapshot_copy_dest.query(), aggregate_query);
  EXPECT_TRUE(snapshot_copy_dest.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    DefaultObjectCopyAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  const AggregateQuerySnapshot snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  AggregateQuerySnapshot snapshot_copy_dest;

  EXPECT_EQ(snapshot_copy_dest.count(), 0);
  EXPECT_EQ(snapshot_copy_dest.query(), AggregateQuery());
  EXPECT_FALSE(snapshot_copy_dest.is_valid());

  snapshot_copy_dest = snapshot;

  EXPECT_EQ(snapshot_copy_dest.count(), 0);
  EXPECT_EQ(snapshot_copy_dest.query(), AggregateQuery());
  EXPECT_FALSE(snapshot_copy_dest.is_valid());

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    ValidObjectCopyAssignmentOperatorAppliedToValidObjectReturnsEqualObject) {
  const AggregateQuerySnapshot snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot_copy_dest =
      TestAggregateQuerySnapshot(aggregate_query, 7);

  EXPECT_EQ(snapshot_copy_dest.count(), 7);
  EXPECT_EQ(snapshot_copy_dest.query(), aggregate_query);
  EXPECT_TRUE(snapshot_copy_dest.is_valid());

  snapshot_copy_dest = snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(snapshot_copy_dest.count(), 0);
  EXPECT_EQ(snapshot_copy_dest.query(), AggregateQuery());
  EXPECT_FALSE(snapshot_copy_dest.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    ValidObjectCopyAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query1 =
      TestFirestore()->Collection("foo").Limit(10).Count();
  const AggregateQuery aggregate_query2 =
      TestFirestore()->Collection("bar").Limit(20).Count();

  const AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query1, 1);

  EXPECT_EQ(snapshot.count(), 1);
  EXPECT_EQ(snapshot.query(), aggregate_query1);
  EXPECT_TRUE(snapshot.is_valid());

  AggregateQuerySnapshot snapshot_copy_dest =
      TestAggregateQuerySnapshot(aggregate_query2, 2);

  EXPECT_EQ(snapshot_copy_dest.count(), 2);
  EXPECT_EQ(snapshot_copy_dest.query(), aggregate_query2);
  EXPECT_TRUE(snapshot_copy_dest.is_valid());

  snapshot_copy_dest = snapshot;

  EXPECT_EQ(snapshot.count(), 1);
  EXPECT_EQ(snapshot.query(), aggregate_query1);
  EXPECT_TRUE(snapshot.is_valid());

  EXPECT_EQ(snapshot_copy_dest.count(), 1);
  EXPECT_EQ(snapshot_copy_dest.query(), aggregate_query1);
  EXPECT_TRUE(snapshot_copy_dest.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       CopyAssignmentAppliedSelfReturnsEqualObject) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 7);

  EXPECT_EQ(snapshot.count(), 7);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  snapshot = snapshot;

  EXPECT_EQ(snapshot.count(), 7);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       MoveConstructorAppliedToValidObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 11);

  EXPECT_EQ(snapshot.count(), 11);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  AggregateQuerySnapshot moved_snapshot_dest(std::move(snapshot));

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(moved_snapshot_dest.count(), 11);
  EXPECT_EQ(moved_snapshot_dest.query(), aggregate_query);
  EXPECT_TRUE(moved_snapshot_dest.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       MoveConstructorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuerySnapshot snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  AggregateQuerySnapshot moved_snapshot_dest(std::move(snapshot));

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    DefaultObjectMoveAssignmentOperatorAppliedToValidObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 3);

  EXPECT_EQ(snapshot.count(), 3);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  AggregateQuerySnapshot snapshot_move_dest = std::move(snapshot);

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(snapshot_move_dest.count(), 3);
  EXPECT_EQ(snapshot_move_dest.query(), aggregate_query);
  EXPECT_TRUE(snapshot_move_dest.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    DefaultObjectMoveAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuerySnapshot snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  AggregateQuerySnapshot snapshot_move_dest = std::move(snapshot);

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(snapshot_move_dest.count(), 0);
  EXPECT_EQ(snapshot_move_dest.query(), AggregateQuery());
  EXPECT_FALSE(snapshot_move_dest.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    ValidObjectMoveAssignmentOperatorAppliedToValidObjectReturnsEqualObject) {
  const AggregateQuery aggregate_query1 =
      TestFirestore()->Collection("foo").Limit(10).Count();
  const AggregateQuery aggregate_query2 =
      TestFirestore()->Collection("bar").Limit(20).Count();

  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query1, 3);

  EXPECT_EQ(snapshot.count(), 3);
  EXPECT_EQ(snapshot.query(), aggregate_query1);
  EXPECT_TRUE(snapshot.is_valid());

  AggregateQuerySnapshot snapshot_move_dest =
      TestAggregateQuerySnapshot(aggregate_query2, 6);

  EXPECT_EQ(snapshot_move_dest.count(), 6);
  EXPECT_EQ(snapshot_move_dest.query(), aggregate_query2);
  EXPECT_TRUE(snapshot_move_dest.is_valid());

  snapshot_move_dest = std::move(snapshot);

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(snapshot_move_dest.count(), 3);
  EXPECT_EQ(snapshot_move_dest.query(), aggregate_query1);
  EXPECT_TRUE(snapshot_move_dest.is_valid());
}

TEST_F(
    AggregateQuerySnapshotTest,
    ValidObjectMoveAssignmentOperatorAppliedToDefaultObjectReturnsEqualObject) {
  AggregateQuerySnapshot snapshot;

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot_move_dest =
      TestAggregateQuerySnapshot(aggregate_query, 99);

  EXPECT_EQ(snapshot_move_dest.count(), 99);
  EXPECT_EQ(snapshot_move_dest.query(), aggregate_query);
  EXPECT_TRUE(snapshot_move_dest.is_valid());

  snapshot_move_dest = std::move(snapshot);

  EXPECT_EQ(snapshot.count(), 0);
  EXPECT_EQ(snapshot.query(), AggregateQuery());
  EXPECT_FALSE(snapshot.is_valid());

  EXPECT_EQ(snapshot_move_dest.count(), 0);
  EXPECT_EQ(snapshot_move_dest.query(), AggregateQuery());
  EXPECT_FALSE(snapshot_move_dest.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       MoveAssignmentOperatorAppliedToSelfReturnsEqualObject) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();

  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 99);

  EXPECT_EQ(snapshot.count(), 99);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());

  snapshot = std::move(snapshot);

  EXPECT_EQ(snapshot.count(), 99);
  EXPECT_EQ(snapshot.query(), aggregate_query);
  EXPECT_TRUE(snapshot.is_valid());
}

TEST_F(AggregateQuerySnapshotTest,
       IdenticalSnapshotFromCollectionQueriesWithLimitShouldBeEqual) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}},
                  {"c", {{"k", FieldValue::String("c")}}}});
  AggregateQuerySnapshot snapshot1 = ReadAggregate(collection.Limit(1).Count());
  AggregateQuerySnapshot snapshot2 = ReadAggregate(collection.Limit(1).Count());

  EXPECT_TRUE(snapshot1 == snapshot1);
  EXPECT_TRUE(snapshot1 == snapshot2);

  EXPECT_FALSE(snapshot1 != snapshot1);
  EXPECT_FALSE(snapshot1 != snapshot2);
}

TEST_F(AggregateQuerySnapshotTest,
       IdenticalSnapshotFromCollectionQueriesShouldBeEqual) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}},
                  {"c", {{"k", FieldValue::String("c")}}}});
  AggregateQuerySnapshot snapshot1 = ReadAggregate(collection.Count());
  AggregateQuerySnapshot snapshot2 = ReadAggregate(collection.Count());

  EXPECT_TRUE(snapshot1 == snapshot1);
  EXPECT_TRUE(snapshot1 == snapshot2);

  EXPECT_FALSE(snapshot1 != snapshot1);
  EXPECT_FALSE(snapshot1 != snapshot2);
}

TEST_F(AggregateQuerySnapshotTest,
       IdenticalDefaultAggregateSnapshotShouldBeEqual) {
  AggregateQuerySnapshot snapshot1;
  AggregateQuerySnapshot snapshot2;

  EXPECT_TRUE(snapshot1 == snapshot1);
  EXPECT_TRUE(snapshot1 == snapshot2);

  EXPECT_FALSE(snapshot1 != snapshot1);
  EXPECT_FALSE(snapshot1 != snapshot2);
}

TEST_F(AggregateQuerySnapshotTest, NonEquality) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}},
                  {"c", {{"k", FieldValue::String("c")}}}});
  AggregateQuerySnapshot snapshot1 = ReadAggregate(
      collection.WhereEqualTo("k", FieldValue::String("d")).Count());
  AggregateQuerySnapshot snapshot2 = ReadAggregate(collection.Limit(1).Count());
  AggregateQuerySnapshot snapshot3 = ReadAggregate(collection.Limit(3).Count());
  AggregateQuerySnapshot snapshot4 = ReadAggregate(collection.Count());
  AggregateQuerySnapshot snapshot5;

  EXPECT_TRUE(snapshot1 == snapshot1);
  EXPECT_TRUE(snapshot2 == snapshot2);
  EXPECT_TRUE(snapshot3 == snapshot3);
  EXPECT_TRUE(snapshot4 == snapshot4);
  EXPECT_TRUE(snapshot5 == snapshot5);

  EXPECT_TRUE(snapshot1 != snapshot2);
  EXPECT_TRUE(snapshot1 != snapshot3);
  EXPECT_TRUE(snapshot1 != snapshot4);
  EXPECT_TRUE(snapshot1 != snapshot5);
  EXPECT_TRUE(snapshot2 != snapshot3);
  EXPECT_TRUE(snapshot2 != snapshot4);
  EXPECT_TRUE(snapshot2 != snapshot5);
  EXPECT_TRUE(snapshot3 != snapshot4);
  EXPECT_TRUE(snapshot3 != snapshot5);
  EXPECT_TRUE(snapshot4 != snapshot5);

  EXPECT_FALSE(snapshot1 != snapshot1);
  EXPECT_FALSE(snapshot2 != snapshot2);
  EXPECT_FALSE(snapshot3 != snapshot3);
  EXPECT_FALSE(snapshot4 != snapshot4);
  EXPECT_FALSE(snapshot5 != snapshot5);

  EXPECT_FALSE(snapshot1 == snapshot2);
  EXPECT_FALSE(snapshot1 == snapshot3);
  EXPECT_FALSE(snapshot1 == snapshot4);
  EXPECT_FALSE(snapshot1 == snapshot5);
  EXPECT_FALSE(snapshot2 == snapshot3);
  EXPECT_FALSE(snapshot2 == snapshot4);
  EXPECT_FALSE(snapshot2 == snapshot5);
  EXPECT_FALSE(snapshot3 == snapshot4);
  EXPECT_FALSE(snapshot3 == snapshot5);
  EXPECT_FALSE(snapshot4 == snapshot5);
}

TEST_F(AggregateQuerySnapshotTest,
       IdenticalSnapshotFromCollectionQueriesWithLimitShouldHaveSameHash) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}},
                  {"c", {{"k", FieldValue::String("c")}}}});
  AggregateQuerySnapshot snapshot1 = ReadAggregate(collection.Limit(1).Count());
  AggregateQuerySnapshot snapshot2 = ReadAggregate(collection.Limit(1).Count());

  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot1));
  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot2));
}

TEST_F(AggregateQuerySnapshotTest,
       IdenticalSnapshotFromCollectionQueriesShouldHaveSameHash) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}},
                  {"c", {{"k", FieldValue::String("c")}}}});
  AggregateQuerySnapshot snapshot1 = ReadAggregate(collection.Count());
  AggregateQuerySnapshot snapshot2 = ReadAggregate(collection.Count());

  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot1));
  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot2));
}

TEST_F(AggregateQuerySnapshotTest, TestHashCode) {
  CollectionReference collection =
      Collection({{"a", {{"k", FieldValue::String("a")}}},
                  {"b", {{"k", FieldValue::String("b")}}},
                  {"c", {{"k", FieldValue::String("c")}}}});
  AggregateQuerySnapshot snapshot1 = ReadAggregate(
      collection.WhereEqualTo("k", FieldValue::String("d")).Count());
  AggregateQuerySnapshot snapshot2 = ReadAggregate(collection.Limit(1).Count());
  AggregateQuerySnapshot snapshot3 = ReadAggregate(collection.Limit(3).Count());
  AggregateQuerySnapshot snapshot4 = ReadAggregate(collection.Count());

  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot1));
  EXPECT_NE(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot2));
  EXPECT_NE(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot3));
  EXPECT_NE(AggregateQuerySnapshotHash(snapshot1),
            AggregateQuerySnapshotHash(snapshot4));
  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot2),
            AggregateQuerySnapshotHash(snapshot2));
  EXPECT_NE(AggregateQuerySnapshotHash(snapshot2),
            AggregateQuerySnapshotHash(snapshot3));
  EXPECT_NE(AggregateQuerySnapshotHash(snapshot2),
            AggregateQuerySnapshotHash(snapshot4));
  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot3),
            AggregateQuerySnapshotHash(snapshot3));
  EXPECT_NE(AggregateQuerySnapshotHash(snapshot3),
            AggregateQuerySnapshotHash(snapshot4));
  EXPECT_EQ(AggregateQuerySnapshotHash(snapshot4),
            AggregateQuerySnapshotHash(snapshot4));
}

#if FIRESTORE_HAVE_EXCEPTIONS
TEST_F(AggregateQuerySnapshotTest, MovedFromAggregateFieldThrowsInvalidArg) {
  const AggregateQuery aggregate_query =
      TestFirestore()->Collection("foo").Limit(10).Count();
  AggregateQuerySnapshot snapshot =
      TestAggregateQuerySnapshot(aggregate_query, 5);

  AggregateField moved_from = AggregateField::Sum("score");
  AggregateField sink(std::move(moved_from));
  (void)sink;
  EXPECT_THROW(snapshot.Get(moved_from), std::invalid_argument);
}
#endif  // FIRESTORE_HAVE_EXCEPTIONS

#if !defined(__ANDROID__)
nanopb::Message<google_firestore_v1_Value> MakeIntProto(int64_t value) {
  nanopb::Message<google_firestore_v1_Value> msg;
  msg->which_value_type = google_firestore_v1_Value_integer_value_tag;
  msg->integer_value = value;
  return msg;
}

nanopb::Message<google_firestore_v1_Value> MakeDoubleProto(double value) {
  nanopb::Message<google_firestore_v1_Value> msg;
  msg->which_value_type = google_firestore_v1_Value_double_value_tag;
  msg->double_value = value;
  return msg;
}

nanopb::Message<google_firestore_v1_Value> MakeNullProto() {
  nanopb::Message<google_firestore_v1_Value> msg;
  msg->which_value_type = google_firestore_v1_Value_null_value_tag;
  msg->null_value = google_protobuf_NullValue_NULL_VALUE;
  return msg;
}

TEST_F(AggregateQuerySnapshotTest, SyntheticGetSumAverageNullAndNestedAliases) {
  const AggregateQuery query = TestFirestore()->Collection("scores").Aggregate(
      AggregateField::Sum("nested.score"),
      AggregateField::Sum(FieldPath({"a.b"})),
      AggregateField::Average("nested.score"),
      AggregateField::Average("empty_avg"));

  model::ObjectValue result;
  result.Set(model::FieldPath{"sum_nested.score"}, MakeIntProto(42));
  result.Set(model::FieldPath{"sum_`a.b`"}, MakeDoubleProto(12.5));
  result.Set(model::FieldPath{"avg_nested.score"}, MakeDoubleProto(21.0));
  result.Set(model::FieldPath{"avg_empty_avg"}, MakeNullProto());

  AggregateQuerySnapshot snap =
      TestAggregateQuerySnapshotWithObjectValue(query, std::move(result));

  FieldValue sum_nested = snap.Get(AggregateField::Sum("nested.score"));
  EXPECT_TRUE(sum_nested.is_valid());
  EXPECT_EQ(sum_nested.type(), FieldValue::Type::kInteger);
  EXPECT_EQ(sum_nested.integer_value(), 42);

  FieldValue sum_dotted = snap.Get(AggregateField::Sum(FieldPath({"a.b"})));
  EXPECT_TRUE(sum_dotted.is_valid());
  EXPECT_EQ(sum_dotted.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(sum_dotted.double_value(), 12.5);

  FieldValue avg_nested = snap.Get(AggregateField::Average("nested.score"));
  EXPECT_TRUE(avg_nested.is_valid());
  EXPECT_EQ(avg_nested.type(), FieldValue::Type::kDouble);
  EXPECT_DOUBLE_EQ(avg_nested.double_value(), 21.0);

  FieldValue avg_empty = snap.Get(AggregateField::Average("empty_avg"));
  EXPECT_TRUE(avg_empty.is_valid());
  EXPECT_TRUE(avg_empty.is_null());

#if FIRESTORE_HAVE_EXCEPTIONS
  EXPECT_THROW(snap.count(), std::invalid_argument);
  EXPECT_THROW(snap.Get(AggregateField::Count()), std::invalid_argument);
  EXPECT_THROW(snap.Get(AggregateField::Sum("unrequested")),
               std::invalid_argument);
#endif  // FIRESTORE_HAVE_EXCEPTIONS
}

TEST_F(AggregateQuerySnapshotTest, DoubleBitEqualityAndCanonicalizedHashing) {
  const AggregateQuery query = TestFirestore()->Collection("floats").Aggregate(
      AggregateField::Average("x"));

  auto make_snap = [&](double val) {
    model::ObjectValue obj;
    obj.Set(model::FieldPath{"avg_x"}, MakeDoubleProto(val));
    return TestAggregateQuerySnapshotWithObjectValue(query, std::move(obj));
  };

  // Fractional precision below 0.1 must not collapse hashes or equality.
  AggregateQuerySnapshot snap_101 = make_snap(1.01);
  AggregateQuerySnapshot snap_104 = make_snap(1.04);
  EXPECT_NE(snap_101, snap_104);
  EXPECT_NE(AggregateQuerySnapshotHash(snap_101),
            AggregateQuerySnapshotHash(snap_104));

  // -0.0 and +0.0 remain distinct in DoubleBitwiseEquals.
  AggregateQuerySnapshot snap_pos_zero = make_snap(0.0);
  AggregateQuerySnapshot snap_neg_zero = make_snap(-0.0);
  EXPECT_NE(snap_pos_zero, snap_neg_zero);
  EXPECT_NE(AggregateQuerySnapshotHash(snap_pos_zero),
            AggregateQuerySnapshotHash(snap_neg_zero));

  // -NAN and +NAN compare equal and must produce identical hashes.
  double pos_nan = std::nan("");
  double neg_nan = std::copysign(pos_nan, -1.0);
  AggregateQuerySnapshot snap_pos_nan = make_snap(pos_nan);
  AggregateQuerySnapshot snap_neg_nan = make_snap(neg_nan);
  EXPECT_EQ(snap_pos_nan, snap_neg_nan);
  EXPECT_EQ(AggregateQuerySnapshotHash(snap_pos_nan),
            AggregateQuerySnapshotHash(snap_neg_nan));

  // Integer(5) and Double(5.0) are distinct types and must not compare equal.
  const AggregateQuery sum_query =
      TestFirestore()->Collection("floats").Aggregate(AggregateField::Sum("x"));
  model::ObjectValue int_obj;
  int_obj.Set(model::FieldPath{"sum_x"}, MakeIntProto(5));
  model::ObjectValue dbl_obj;
  dbl_obj.Set(model::FieldPath{"sum_x"}, MakeDoubleProto(5.0));
  AggregateQuerySnapshot snap_int =
      TestAggregateQuerySnapshotWithObjectValue(sum_query, std::move(int_obj));
  AggregateQuerySnapshot snap_dbl =
      TestAggregateQuerySnapshotWithObjectValue(sum_query, std::move(dbl_obj));
  EXPECT_NE(snap_int, snap_dbl);
  EXPECT_NE(AggregateQuerySnapshotHash(snap_int),
            AggregateQuerySnapshotHash(snap_dbl));
}
#endif  // !defined(__ANDROID__)

}  // namespace
}  // namespace firestore
}  // namespace firebase
