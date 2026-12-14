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

#include "firebase/firestore/aggregate_field.h"

#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "firebase/firestore/field_path.h"
#include "firestore/src/common/macros.h"
#include "gtest/gtest.h"

namespace firebase {
namespace firestore {
namespace {

static_assert(!std::is_default_constructible<AggregateField>::value,
              "AggregateField must not be default-constructible.");

TEST(AggregateFieldTest, FactoryConstructionAndToString) {
  AggregateField count = AggregateField::Count();
  EXPECT_EQ(count.ToString(), "AggregateField(count)");

  AggregateField sum_str = AggregateField::Sum("score");
  EXPECT_EQ(sum_str.ToString(), "AggregateField(sum(score))");

  AggregateField sum_path = AggregateField::Sum(FieldPath({"nested", "score"}));
  EXPECT_EQ(sum_path.ToString(), "AggregateField(sum(nested.score))");

  AggregateField avg_str = AggregateField::Average("rating");
  EXPECT_EQ(avg_str.ToString(), "AggregateField(average(rating))");

  AggregateField avg_path =
      AggregateField::Average(FieldPath({"nested", "rating"}));
  EXPECT_EQ(avg_path.ToString(), "AggregateField(average(nested.rating))");

  std::ostringstream out;
  out << count << ", " << sum_str << ", " << avg_str;
  EXPECT_EQ(out.str(),
            "AggregateField(count), AggregateField(sum(score)), "
            "AggregateField(average(rating))");
}

TEST(AggregateFieldTest, EqualityAndInequality) {
  EXPECT_EQ(AggregateField::Count(), AggregateField::Count());
  EXPECT_FALSE(AggregateField::Count() != AggregateField::Count());

  EXPECT_EQ(AggregateField::Sum("a.b"),
            AggregateField::Sum(FieldPath({"a", "b"})));
  EXPECT_NE(AggregateField::Sum("a.b"),
            AggregateField::Sum(FieldPath({"a.b"})));

  EXPECT_EQ(AggregateField::Average("a.b"),
            AggregateField::Average(FieldPath({"a", "b"})));
  EXPECT_NE(AggregateField::Average("a.b"),
            AggregateField::Average(FieldPath({"a.b"})));

  EXPECT_NE(AggregateField::Sum("a"), AggregateField::Average("a"));
  EXPECT_NE(AggregateField::Count(), AggregateField::Sum("count"));
  EXPECT_NE(AggregateField::Count(), AggregateField::Average("count"));
  EXPECT_NE(AggregateField::Sum("a"), AggregateField::Sum("b"));
  EXPECT_NE(AggregateField::Average("a"), AggregateField::Average("b"));
}

TEST(AggregateFieldTest, HashingAndUnorderedContainers) {
  std::hash<AggregateField> hasher;

  EXPECT_EQ(hasher(AggregateField::Count()), hasher(AggregateField::Count()));
  EXPECT_EQ(hasher(AggregateField::Sum("a.b")),
            hasher(AggregateField::Sum(FieldPath({"a", "b"}))));
  EXPECT_EQ(hasher(AggregateField::Average("a.b")),
            hasher(AggregateField::Average(FieldPath({"a", "b"}))));
  EXPECT_EQ(hasher(AggregateField::Sum(FieldPath({"a.b"}))),
            hasher(AggregateField::Sum(FieldPath({"a.b"}))));

  std::unordered_set<AggregateField> fields;
  fields.insert(AggregateField::Count());
  fields.insert(AggregateField::Count());
  fields.insert(AggregateField::Sum("a.b"));
  fields.insert(AggregateField::Sum(FieldPath({"a", "b"})));
  fields.insert(AggregateField::Sum(FieldPath({"a.b"})));
  fields.insert(AggregateField::Average("a.b"));
  fields.insert(AggregateField::Average(FieldPath({"a", "b"})));
  fields.insert(AggregateField::Average(FieldPath({"a.b"})));
  EXPECT_EQ(fields.size(), 5u);

  std::unordered_map<AggregateField, std::string> labels;
  labels.emplace(AggregateField::Count(), "count");
  labels.emplace(AggregateField::Sum("a.b"), "sum_nested");
  labels.emplace(AggregateField::Sum(FieldPath({"a.b"})), "sum_dotted");
  labels.emplace(AggregateField::Average("x"), "avg_x");

  EXPECT_EQ(labels.at(AggregateField::Count()), "count");
  EXPECT_EQ(labels.at(AggregateField::Sum(FieldPath({"a", "b"}))),
            "sum_nested");
  EXPECT_EQ(labels.at(AggregateField::Sum(FieldPath({"a.b"}))), "sum_dotted");
  EXPECT_EQ(labels.at(AggregateField::Average("x")), "avg_x");
}

TEST(AggregateFieldTest, CopyAndMoveSemantics) {
  // Copy construction of Count (default-constructed FieldPath) and Sum/Average.
  AggregateField count = AggregateField::Count();
  AggregateField count_copy(count);
  EXPECT_EQ(count_copy, AggregateField::Count());

  AggregateField sum = AggregateField::Sum("price");
  AggregateField sum_copy(sum);
  EXPECT_EQ(sum_copy, AggregateField::Sum("price"));

  AggregateField avg = AggregateField::Average("rating");
  AggregateField avg_copy(avg);
  EXPECT_EQ(avg_copy, AggregateField::Average("rating"));

  // Copy assignment: Sum -> Count, Count -> Average, Average -> Count, self.
  sum_copy = count;
  EXPECT_EQ(sum_copy, AggregateField::Count());
  EXPECT_EQ(sum_copy.ToString(), "AggregateField(count)");

  sum_copy = avg;
  EXPECT_EQ(sum_copy, AggregateField::Average("rating"));
  EXPECT_EQ(sum_copy.ToString(), "AggregateField(average(rating))");

  avg_copy = count;
  EXPECT_EQ(avg_copy, AggregateField::Count());

  AggregateField& sum_alias = sum;
  sum = sum_alias;
  EXPECT_EQ(sum, AggregateField::Sum("price"));

  AggregateField& count_alias = count;
  count = count_alias;
  EXPECT_EQ(count, AggregateField::Count());

  // Move construction and moved-from state.
  AggregateField moved_count_src = AggregateField::Count();
  AggregateField moved_count_dst(std::move(moved_count_src));
  EXPECT_EQ(moved_count_dst, AggregateField::Count());
  EXPECT_NE(moved_count_src, AggregateField::Count());
  EXPECT_EQ(moved_count_src.ToString(), "AggregateField(invalid)");
  AggregateField copy_of_moved_count(moved_count_src);
  EXPECT_EQ(copy_of_moved_count, moved_count_src);
  EXPECT_EQ(copy_of_moved_count.ToString(), "AggregateField(invalid)");
  EXPECT_EQ(std::hash<AggregateField>{}(moved_count_src),
            std::hash<AggregateField>{}(copy_of_moved_count));

  AggregateField moved_sum_src = AggregateField::Sum("moved_sum");
  AggregateField moved_sum_dst(std::move(moved_sum_src));
  EXPECT_EQ(moved_sum_dst, AggregateField::Sum("moved_sum"));
  EXPECT_NE(moved_sum_src, AggregateField::Sum("moved_sum"));
  EXPECT_EQ(moved_sum_src.ToString(), "AggregateField(invalid)");
  EXPECT_EQ(moved_sum_src, moved_count_src);
  // Copying from a moved-from AggregateField must not crash.
  AggregateField copy_of_moved(moved_sum_src);
  EXPECT_EQ(copy_of_moved, moved_sum_src);
  EXPECT_EQ(copy_of_moved.ToString(), "AggregateField(invalid)");
  EXPECT_EQ(std::hash<AggregateField>{}(moved_sum_src),
            std::hash<AggregateField>{}(copy_of_moved));

  AggregateField moved_avg_src = AggregateField::Average("moved_avg");
  AggregateField moved_avg_dst = AggregateField::Count();
  moved_avg_dst = std::move(moved_avg_src);
  EXPECT_EQ(moved_avg_dst, AggregateField::Average("moved_avg"));
  EXPECT_EQ(moved_avg_src.ToString(), "AggregateField(invalid)");

  // Move assignment: Sum("a") = std::move(Count()) must leave destination equal
  // to Count() with matching hash, and source invalid (not Count() with "a").
  AggregateField sum_assigned_from_count = AggregateField::Sum("a");
  AggregateField count_move_src = AggregateField::Count();
  sum_assigned_from_count = std::move(count_move_src);
  EXPECT_EQ(sum_assigned_from_count, AggregateField::Count());
  EXPECT_EQ(sum_assigned_from_count.ToString(), "AggregateField(count)");
  EXPECT_EQ(std::hash<AggregateField>{}(sum_assigned_from_count),
            std::hash<AggregateField>{}(AggregateField::Count()));
  EXPECT_NE(count_move_src, AggregateField::Count());
  EXPECT_EQ(count_move_src.ToString(), "AggregateField(invalid)");
  EXPECT_EQ(count_move_src, moved_count_src);
  EXPECT_EQ(std::hash<AggregateField>{}(count_move_src),
            std::hash<AggregateField>{}(moved_count_src));

  // Move assignment: Sum("a") = std::move(Average("b")) must leave destination
  // equal to Average("b"), and source invalid (not Average("a")).
  AggregateField sum_assigned_from_avg = AggregateField::Sum("a");
  AggregateField avg_move_src = AggregateField::Average("b");
  sum_assigned_from_avg = std::move(avg_move_src);
  EXPECT_EQ(sum_assigned_from_avg, AggregateField::Average("b"));
  EXPECT_EQ(sum_assigned_from_avg.ToString(), "AggregateField(average(b))");
  EXPECT_EQ(std::hash<AggregateField>{}(sum_assigned_from_avg),
            std::hash<AggregateField>{}(AggregateField::Average("b")));
  EXPECT_NE(avg_move_src, AggregateField::Average("b"));
  EXPECT_NE(avg_move_src, AggregateField::Average("a"));
  EXPECT_NE(avg_move_src, AggregateField::Sum("a"));
  EXPECT_EQ(avg_move_src.ToString(), "AggregateField(invalid)");
  EXPECT_EQ(avg_move_src, moved_count_src);
  EXPECT_EQ(std::hash<AggregateField>{}(avg_move_src),
            std::hash<AggregateField>{}(moved_count_src));

  // Self-move assignment must preserve the object safely.
  AggregateField self_move_sum = AggregateField::Sum("self_sum");
  AggregateField& self_move_sum_ref = self_move_sum;
  self_move_sum = std::move(self_move_sum_ref);
  EXPECT_EQ(self_move_sum, AggregateField::Sum("self_sum"));

  AggregateField self_move_count = AggregateField::Count();
  AggregateField& self_move_count_ref = self_move_count;
  self_move_count = std::move(self_move_count_ref);
  EXPECT_EQ(self_move_count, AggregateField::Count());

  // Assigning valid field onto moved-from field restores it.
  moved_sum_src = AggregateField::Sum("restored");
  EXPECT_EQ(moved_sum_src, AggregateField::Sum("restored"));
  EXPECT_EQ(moved_sum_src.ToString(), "AggregateField(sum(restored))");

  // Assigning moved-from field onto a valid Sum releases the old FieldPath.
  AggregateField another_moved = AggregateField::Average("temp");
  AggregateField sink(std::move(another_moved));
  (void)sink;
  moved_sum_src = another_moved;
  EXPECT_EQ(moved_sum_src.ToString(), "AggregateField(invalid)");
}

#if FIRESTORE_HAVE_EXCEPTIONS
TEST(AggregateFieldTest, InvalidFieldPathsThrowInvalidArgument) {
  const std::string invalid_paths[] = {
      "", "a..b", ".a", "a.", "a~b", "a*b", "a/b", "a[b]", "a]b",
  };

  for (const std::string& path : invalid_paths) {
    SCOPED_TRACE("path=" + path);
    EXPECT_THROW(AggregateField::Sum(path), std::invalid_argument);
    EXPECT_THROW(AggregateField::Average(path), std::invalid_argument);
  }

  FieldPath invalid_field_path;
  EXPECT_THROW(AggregateField::Sum(invalid_field_path), std::invalid_argument);
  EXPECT_THROW(AggregateField::Average(invalid_field_path),
               std::invalid_argument);
}
#endif  // FIRESTORE_HAVE_EXCEPTIONS

}  // namespace
}  // namespace firestore
}  // namespace firebase
