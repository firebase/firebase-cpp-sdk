// Copyright 2019 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "database/src/desktop/core/server_values.h"

#include <ctime>
#include <limits>
#include <map>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "app/src/include/firebase/internal/type_traits.h"
#include "app/src/path.h"
#include "database/src/desktop/core/listen_provider.h"
#include "database/src/desktop/core/sync_tree.h"
#include "database/src/desktop/core/write_tree.h"
#include "database/src/desktop/persistence/noop_persistence_manager.h"
#include "database/src/include/firebase/database/common.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {
namespace {

// We expect the result of GenerateServerValues to be pretty close to the
// current time. It might be off by a second or so, but much more than that
// might indicate an issue.
const int kEpsilonMs = 3000;

class NoopListenProvider : public ListenProvider {
 public:
  void StartListening(const QuerySpec& /*query_spec*/,
                      const Tag& /*tag*/) override {}
  void StopListening(const QuerySpec& /*query_spec*/,
                     const Tag& /*tag*/) override {}
};

SyncTree CreateTestSyncTree() {
  return SyncTree(std::make_unique<WriteTree>(),
                  std::make_unique<NoopPersistenceManager>(),
                  std::make_unique<NoopListenProvider>());
}

template <typename T, typename = void>
struct CanCallServerIncrement : std::false_type {};

template <typename T>
struct CanCallServerIncrement<
    T, typename firebase::enable_if<firebase::is_same<
           decltype(ServerIncrement(std::declval<T>())), Variant>::value>::type>
    : std::true_type {};

TEST(ServerValues, ServerTimestamp) {
  EXPECT_EQ(ServerTimestamp(), Variant(std::map<Variant, Variant>{
                                   std::make_pair(".sv", "timestamp"),
                               }));
}

TEST(ServerValues, ServerIncrementInt64) {
  Variant pos = ServerIncrement(42);
  Variant expected_pos(std::map<Variant, Variant>{
      std::make_pair(".sv",
                     std::map<Variant, Variant>{
                         std::make_pair("increment", Variant::FromInt64(42)),
                     }),
  });
  EXPECT_EQ(pos, expected_pos);
  EXPECT_TRUE(pos.map()[".sv"].map()["increment"].is_int64());

  Variant neg = ServerIncrement(-7);
  EXPECT_TRUE(neg.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(neg.map()[".sv"].map()["increment"].int64_value(), -7);

  Variant zero = ServerIncrement(0);
  EXPECT_TRUE(zero.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(zero.map()[".sv"].map()["increment"].int64_value(), 0);
}

TEST(ServerValues, ServerIncrementOverloads) {
  Variant from_short = ServerIncrement(static_cast<short>(3));
  EXPECT_TRUE(from_short.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(from_short.map()[".sv"].map()["increment"].int64_value(), 3);

  Variant from_int32 = ServerIncrement(static_cast<int32_t>(-11));
  EXPECT_TRUE(from_int32.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(from_int32.map()[".sv"].map()["increment"].int64_value(), -11);

  Variant from_uint32 = ServerIncrement(static_cast<uint32_t>(17));
  EXPECT_TRUE(from_uint32.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(from_uint32.map()[".sv"].map()["increment"].int64_value(), 17);

  Variant from_long = ServerIncrement(19L);
  EXPECT_TRUE(from_long.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(from_long.map()[".sv"].map()["increment"].int64_value(), 19);

  Variant from_llong = ServerIncrement(23LL);
  EXPECT_TRUE(from_llong.map()[".sv"].map()["increment"].is_int64());
  EXPECT_EQ(from_llong.map()[".sv"].map()["increment"].int64_value(), 23);

  Variant from_float = ServerIncrement(1.5f);
  EXPECT_TRUE(from_float.map()[".sv"].map()["increment"].is_double());
  EXPECT_DOUBLE_EQ(from_float.map()[".sv"].map()["increment"].double_value(),
                   1.5);

  EXPECT_FALSE(CanCallServerIncrement<bool>::value);
  EXPECT_FALSE(CanCallServerIncrement<char>::value);
}

TEST(ServerValues, ServerIncrementDouble) {
  Variant pos = ServerIncrement(3.14);
  Variant expected_pos(std::map<Variant, Variant>{
      std::make_pair(".sv",
                     std::map<Variant, Variant>{
                         std::make_pair("increment", Variant::FromDouble(3.14)),
                     }),
  });
  EXPECT_EQ(pos, expected_pos);
  EXPECT_TRUE(pos.map()[".sv"].map()["increment"].is_double());

  Variant neg = ServerIncrement(-2.5);
  EXPECT_TRUE(neg.map()[".sv"].map()["increment"].is_double());
  EXPECT_DOUBLE_EQ(neg.map()[".sv"].map()["increment"].double_value(), -2.5);

  Variant zero = ServerIncrement(0.0);
  EXPECT_TRUE(zero.map()[".sv"].map()["increment"].is_double());
  EXPECT_DOUBLE_EQ(zero.map()[".sv"].map()["increment"].double_value(), 0.0);
}

TEST(ServerValues, GenerateServerValues) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;

  Variant result = GenerateServerValues(0);

  EXPECT_TRUE(result.is_map());
  EXPECT_EQ(result.map().size(), 1);
  EXPECT_NE(result.map().find("timestamp"), result.map().end());
  EXPECT_TRUE(result.map()["timestamp"].is_int64());
  EXPECT_NEAR(result.map()["timestamp"].int64_value(), current_time_ms,
              kEpsilonMs);
}

TEST(ServerValues, GenerateServerValuesWithTimeOffset) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;

  Variant result = GenerateServerValues(5000);

  EXPECT_TRUE(result.is_map());
  EXPECT_EQ(result.map().size(), 1);
  EXPECT_NE(result.map().find("timestamp"), result.map().end());
  EXPECT_TRUE(result.map()["timestamp"].is_int64());
  EXPECT_NEAR(result.map()["timestamp"].int64_value(), current_time_ms + 5000,
              kEpsilonMs);
}

TEST(ServerValues, ResolveDeferredValueNull) {
  Variant null_variant = Variant::Null();
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValue(null_variant, Variant::Null(), server_values);

  EXPECT_EQ(result, Variant::Null());
}

TEST(ServerValues, ResolveDeferredValueInt64) {
  Variant int_variant = Variant::FromInt64(12345);
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValue(int_variant, Variant::Null(), server_values);

  EXPECT_EQ(result, Variant::FromInt64(12345));
}

TEST(ServerValues, ResolveDeferredValueDouble) {
  Variant double_variant = Variant::FromDouble(3.14);
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValue(double_variant, Variant::Null(), server_values);

  EXPECT_EQ(result, Variant::FromDouble(3.14));
}

TEST(ServerValues, ResolveDeferredValueBool) {
  Variant bool_variant = Variant::FromBool(true);
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValue(bool_variant, Variant::Null(), server_values);

  EXPECT_EQ(result, Variant::FromBool(true));
}

TEST(ServerValues, ResolveDeferredValueStaticString) {
  Variant static_string_variant = Variant::FromStaticString("Test");
  Variant server_values = GenerateServerValues(0);

  Variant result = ResolveDeferredValue(static_string_variant, Variant::Null(),
                                        server_values);

  EXPECT_EQ(result, Variant::FromStaticString("Test"));
}

TEST(ServerValues, ResolveDeferredValueMutableString) {
  Variant mutable_string_variant = Variant::FromMutableString("Test");
  Variant server_values = GenerateServerValues(0);

  Variant result = ResolveDeferredValue(mutable_string_variant, Variant::Null(),
                                        server_values);

  EXPECT_EQ(result, Variant::FromMutableString("Test"));
}

TEST(ServerValues, ResolveDeferredValueVector) {
  Variant vector_variant = std::vector<Variant>{1, 2, 3, 4};
  Variant server_values = GenerateServerValues(0);
  Variant expected_vector_variant = vector_variant;

  Variant result = ResolveDeferredValueSnapshot(vector_variant, Variant::Null(),
                                                server_values);

  EXPECT_EQ(result, expected_vector_variant);
}

TEST(ServerValues, ResolveDeferredValueSimpleMap) {
  Variant simple_map_variant = std::map<Variant, Variant>{
      std::make_pair("aaa", 100),
      std::make_pair("bbb", 200),
      std::make_pair("ccc", 300),
  };
  Variant server_values = GenerateServerValues(0);
  Variant expected_simple_map_variant = simple_map_variant;

  Variant result =
      ResolveDeferredValue(simple_map_variant, Variant::Null(), server_values);

  EXPECT_EQ(result, expected_simple_map_variant);
}

TEST(ServerValues, ResolveDeferredValueNestedMap) {
  Variant nested_map_variant = std::map<Variant, Variant>{
      std::make_pair("aaa", 100),
      std::make_pair("bbb", 200),
      std::make_pair("ccc",
                     std::map<Variant, Variant>{
                         std::make_pair("ddd", 300),
                         std::make_pair("eee", 400),
                         std::make_pair("fff", 500),
                     }),
  };
  Variant expected_nested_map_variant = nested_map_variant;
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValue(nested_map_variant, Variant::Null(), server_values);

  EXPECT_EQ(result, expected_nested_map_variant);
}

TEST(ServerValues, ResolveDeferredValueTimestamp) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;
  Variant timestamp = ServerTimestamp();
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValue(timestamp, Variant::Null(), server_values);

  EXPECT_TRUE(result.is_int64());
  EXPECT_NEAR(result.int64_value(), current_time_ms, kEpsilonMs);
}

TEST(ServerValues, ResolveDeferredValueIncrementNullOrNonNumeric) {
  Variant server_values = GenerateServerValues(0);
  Variant int_delta = ServerIncrement(5);
  Variant double_delta = ServerIncrement(2.5);

  // Missing/null existing value resolves to delta.
  Variant res_null_int =
      ResolveDeferredValue(int_delta, Variant::Null(), server_values);
  EXPECT_TRUE(res_null_int.is_int64());
  EXPECT_EQ(res_null_int.int64_value(), 5);

  Variant res_null_double =
      ResolveDeferredValue(double_delta, Variant::Null(), server_values);
  EXPECT_TRUE(res_null_double.is_double());
  EXPECT_DOUBLE_EQ(res_null_double.double_value(), 2.5);

  // Non-numeric existing values (string, bool, map) resolve to delta.
  Variant res_str = ResolveDeferredValue(
      int_delta, Variant::FromStaticString("42"), server_values);
  EXPECT_TRUE(res_str.is_int64());
  EXPECT_EQ(res_str.int64_value(), 5);

  Variant res_bool =
      ResolveDeferredValue(int_delta, Variant::FromBool(true), server_values);
  EXPECT_TRUE(res_bool.is_int64());
  EXPECT_EQ(res_bool.int64_value(), 5);

  Variant existing_map = std::map<Variant, Variant>{
      std::make_pair("child", 10),
  };
  Variant res_map =
      ResolveDeferredValue(double_delta, existing_map, server_values);
  EXPECT_TRUE(res_map.is_double());
  EXPECT_DOUBLE_EQ(res_map.double_value(), 2.5);
}

TEST(ServerValues, ResolveDeferredValueIncrementInt64) {
  Variant server_values = GenerateServerValues(0);
  const int64_t kMax = std::numeric_limits<int64_t>::max();
  const int64_t kMin = std::numeric_limits<int64_t>::min();

  // Standard positive and negative int64 additions.
  Variant res_pos = ResolveDeferredValue(ServerIncrement(5),
                                         Variant::FromInt64(10), server_values);
  EXPECT_TRUE(res_pos.is_int64());
  EXPECT_EQ(res_pos.int64_value(), 15);

  Variant res_neg = ResolveDeferredValue(ServerIncrement(-15),
                                         Variant::FromInt64(10), server_values);
  EXPECT_TRUE(res_neg.is_int64());
  EXPECT_EQ(res_neg.int64_value(), -5);

  // Exact boundaries without overflow stay int64.
  Variant res_max = ResolveDeferredValue(
      ServerIncrement(5), Variant::FromInt64(kMax - 5), server_values);
  EXPECT_TRUE(res_max.is_int64());
  EXPECT_EQ(res_max.int64_value(), kMax);

  Variant res_min = ResolveDeferredValue(
      ServerIncrement(-5), Variant::FromInt64(kMin + 5), server_values);
  EXPECT_TRUE(res_min.is_int64());
  EXPECT_EQ(res_min.int64_value(), kMin);

  Variant res_cancel = ResolveDeferredValue(
      ServerIncrement(kMin), Variant::FromInt64(kMax), server_values);
  EXPECT_TRUE(res_cancel.is_int64());
  EXPECT_EQ(res_cancel.int64_value(), -1);

  Variant res_zero_max = ResolveDeferredValue(
      ServerIncrement(0), Variant::FromInt64(kMax), server_values);
  EXPECT_TRUE(res_zero_max.is_int64());
  EXPECT_EQ(res_zero_max.int64_value(), kMax);
}

TEST(ServerValues, ResolveDeferredValueIncrementInt64OverflowToDouble) {
  Variant server_values = GenerateServerValues(0);
  const int64_t kMax = std::numeric_limits<int64_t>::max();
  const int64_t kMin = std::numeric_limits<int64_t>::min();

  Variant pos_overflow = ResolveDeferredValue(
      ServerIncrement(1), Variant::FromInt64(kMax), server_values);
  EXPECT_TRUE(pos_overflow.is_double());
  EXPECT_DOUBLE_EQ(pos_overflow.double_value(),
                   static_cast<double>(kMax) + 1.0);

  Variant neg_overflow = ResolveDeferredValue(
      ServerIncrement(-1), Variant::FromInt64(kMin), server_values);
  EXPECT_TRUE(neg_overflow.is_double());
  EXPECT_DOUBLE_EQ(neg_overflow.double_value(),
                   static_cast<double>(kMin) - 1.0);

  Variant min_plus_min = ResolveDeferredValue(
      ServerIncrement(kMin), Variant::FromInt64(kMin), server_values);
  EXPECT_TRUE(min_plus_min.is_double());
  EXPECT_DOUBLE_EQ(min_plus_min.double_value(),
                   static_cast<double>(kMin) + static_cast<double>(kMin));
}

TEST(ServerValues, ResolveDeferredValueIncrementDoubleAndMixed) {
  Variant server_values = GenerateServerValues(0);

  // int64 + double -> double
  Variant int_plus_double = ResolveDeferredValue(
      ServerIncrement(2.5), Variant::FromInt64(10), server_values);
  EXPECT_TRUE(int_plus_double.is_double());
  EXPECT_DOUBLE_EQ(int_plus_double.double_value(), 12.5);

  // int64 + 0.0 -> double
  Variant int_plus_zero_double = ResolveDeferredValue(
      ServerIncrement(0.0), Variant::FromInt64(10), server_values);
  EXPECT_TRUE(int_plus_zero_double.is_double());
  EXPECT_DOUBLE_EQ(int_plus_zero_double.double_value(), 10.0);

  // double + int64 -> double
  Variant double_plus_int = ResolveDeferredValue(
      ServerIncrement(3), Variant::FromDouble(10.5), server_values);
  EXPECT_TRUE(double_plus_int.is_double());
  EXPECT_DOUBLE_EQ(double_plus_int.double_value(), 13.5);

  // double + double -> double
  Variant double_plus_double = ResolveDeferredValue(
      ServerIncrement(-3.25), Variant::FromDouble(10.5), server_values);
  EXPECT_TRUE(double_plus_double.is_double());
  EXPECT_DOUBLE_EQ(double_plus_double.double_value(), 7.25);
}

TEST(ServerValues, ResolveDeferredValueUnknownOpsUnchanged) {
  Variant server_values = GenerateServerValues(0);

  Variant unknown_scalar(std::map<Variant, Variant>{
      std::make_pair(".sv", "unknown_op"),
  });
  EXPECT_EQ(ResolveDeferredValue(unknown_scalar, Variant::FromInt64(10),
                                 server_values),
            unknown_scalar);

  Variant unknown_complex(std::map<Variant, Variant>{
      std::make_pair(".sv",
                     std::map<Variant, Variant>{
                         std::make_pair("unknown_op", 5),
                     }),
  });
  EXPECT_EQ(ResolveDeferredValue(unknown_complex, Variant::FromInt64(10),
                                 server_values),
            unknown_complex);

  Variant non_numeric_increment(std::map<Variant, Variant>{
      std::make_pair(".sv",
                     std::map<Variant, Variant>{
                         std::make_pair("increment", "not_a_number"),
                     }),
  });
  EXPECT_EQ(ResolveDeferredValue(non_numeric_increment, Variant::FromInt64(10),
                                 server_values),
            non_numeric_increment);
}

TEST(ServerValues, ResolveDeferredValueSnapshot) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;
  Variant nested_map_variant = std::map<Variant, Variant>{
      std::make_pair("aaa", 100),
      std::make_pair("bbb", 200),
      std::make_pair("ccc",
                     std::map<Variant, Variant>{
                         std::make_pair("ddd", 300),
                         std::make_pair("eee", 400),
                         std::make_pair("fff", ServerTimestamp()),
                     }),
  };
  Variant server_values = GenerateServerValues(0);

  Variant result = ResolveDeferredValueSnapshot(nested_map_variant,
                                                Variant::Null(), server_values);

  EXPECT_EQ(result.map()["aaa"].int64_value(), 100);
  EXPECT_EQ(result.map()["bbb"].int64_value(), 200);
  EXPECT_EQ(result.map()["ccc"].map()["ddd"].int64_value(), 300);
  EXPECT_EQ(result.map()["ccc"].map()["eee"].int64_value(), 400);
  EXPECT_NEAR(result.map()["ccc"].map()["fff"].int64_value(), current_time_ms,
              kEpsilonMs);
}

TEST(ServerValues, ResolveDeferredValueSnapshotNestedIncrement) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;
  Variant existing = std::map<Variant, Variant>{
      std::make_pair("count", Variant::FromInt64(10)),
      std::make_pair(
          "nested",
          std::map<Variant, Variant>{
              std::make_pair("score", Variant::FromDouble(2.5)),
              std::make_pair("label", Variant::FromStaticString("old")),
          }),
  };
  Variant new_data = std::map<Variant, Variant>{
      std::make_pair("count", ServerIncrement(7)),
      std::make_pair("nested",
                     std::map<Variant, Variant>{
                         std::make_pair("score", ServerIncrement(3)),
                         std::make_pair("label", ServerIncrement(4)),
                         std::make_pair("fresh", ServerIncrement(1.5)),
                         std::make_pair("ts", ServerTimestamp()),
                     }),
  };
  Variant server_values = GenerateServerValues(0);

  Variant result =
      ResolveDeferredValueSnapshot(new_data, existing, server_values);

  EXPECT_TRUE(result.map()["count"].is_int64());
  EXPECT_EQ(result.map()["count"].int64_value(), 17);
  EXPECT_TRUE(result.map()["nested"].map()["score"].is_double());
  EXPECT_DOUBLE_EQ(result.map()["nested"].map()["score"].double_value(), 5.5);
  EXPECT_TRUE(result.map()["nested"].map()["label"].is_int64());
  EXPECT_EQ(result.map()["nested"].map()["label"].int64_value(), 4);
  EXPECT_TRUE(result.map()["nested"].map()["fresh"].is_double());
  EXPECT_DOUBLE_EQ(result.map()["nested"].map()["fresh"].double_value(), 1.5);
  EXPECT_NEAR(result.map()["nested"].map()["ts"].int64_value(), current_time_ms,
              kEpsilonMs);
}

TEST(ServerValues, ResolveDeferredValueSnapshotPriorities) {
  Variant server_values = GenerateServerValues(0);

  // Leaf increment with explicit ".priority" sibling over existing leaf with
  // priority.
  Variant existing_leaf_with_prio = std::map<Variant, Variant>{
      std::make_pair(".value", Variant::FromInt64(10)),
      std::make_pair(".priority", "old_prio"),
  };
  Variant increment_with_prio = ServerIncrement(5);
  increment_with_prio.map()[".priority"] = "new_prio";
  Variant resolved_leaf = ResolveDeferredValueSnapshot(
      increment_with_prio, existing_leaf_with_prio, server_values);
  EXPECT_EQ(resolved_leaf, Variant(std::map<Variant, Variant>{
                               std::make_pair(".value", Variant::FromInt64(15)),
                               std::make_pair(".priority", "new_prio"),
                           }));

  // Leaf increment wrapped inside ".value" with ".priority" (as produced by
  // DisconnectionHandler::SetValueAndPriority).
  Variant wrapped_increment = std::map<Variant, Variant>{
      std::make_pair(".value", ServerIncrement(6)),
      std::make_pair(".priority", "wrapped_prio"),
  };
  Variant resolved_wrapped = ResolveDeferredValueSnapshot(
      wrapped_increment, Variant::FromInt64(20), server_values);
  EXPECT_EQ(resolved_wrapped,
            Variant(std::map<Variant, Variant>{
                std::make_pair(".value", Variant::FromInt64(26)),
                std::make_pair(".priority", "wrapped_prio"),
            }));

  // Leaf increment without priority clears existing priority while still
  // incrementing existing ".value".
  Variant resolved_no_prio = ResolveDeferredValueSnapshot(
      ServerIncrement(5), existing_leaf_with_prio, server_values);
  EXPECT_TRUE(resolved_no_prio.is_int64());
  EXPECT_EQ(resolved_no_prio.int64_value(), 15);

  // Deferred increment inside ".priority" resolves against existing priority.
  Variant existing_numeric_prio = std::map<Variant, Variant>{
      std::make_pair(".value", Variant::FromInt64(10)),
      std::make_pair(".priority", Variant::FromInt64(3)),
  };
  Variant both_increment = ServerIncrement(5);
  both_increment.map()[".priority"] = ServerIncrement(2);
  Variant resolved_both = ResolveDeferredValueSnapshot(
      both_increment, existing_numeric_prio, server_values);
  EXPECT_EQ(resolved_both,
            Variant(std::map<Variant, Variant>{
                std::make_pair(".value", Variant::FromInt64(15)),
                std::make_pair(".priority", Variant::FromInt64(5)),
            }));

  // Map with child increment preserves map ".priority".
  Variant map_with_prio = std::map<Variant, Variant>{
      std::make_pair("a", ServerIncrement(4)),
      std::make_pair(".priority", "map_prio"),
  };
  Variant existing_map = std::map<Variant, Variant>{
      std::make_pair("a", Variant::FromInt64(20)),
  };
  Variant resolved_map =
      ResolveDeferredValueSnapshot(map_with_prio, existing_map, server_values);
  EXPECT_EQ(resolved_map, Variant(std::map<Variant, Variant>{
                              std::make_pair("a", Variant::FromInt64(24)),
                              std::make_pair(".priority", "map_prio"),
                          }));
}

TEST(ServerValues, ResolveDeferredValueSnapshotExistingVector) {
  Variant server_values = GenerateServerValues(0);
  Variant existing_vector = std::vector<Variant>{
      Variant::FromInt64(10),
      Variant::FromDouble(2.5),
      Variant::FromStaticString("text"),
  };

  // Resolving a map with no server values over an existing vector must not
  // crash.
  Variant plain_map = std::map<Variant, Variant>{
      std::make_pair("0", Variant::FromInt64(99)),
      std::make_pair("1", Variant::FromInt64(88)),
  };
  EXPECT_EQ(
      ResolveDeferredValueSnapshot(plain_map, existing_vector, server_values),
      plain_map);

  // Resolving increments over canonical array indices uses the vector elements,
  // while out-of-bounds, leading-zero, signed, and non-numeric keys resolve to
  // delta.
  Variant increment_map = std::map<Variant, Variant>{
      std::make_pair("0", ServerIncrement(5)),
      std::make_pair("1", ServerIncrement(1.25)),
      std::make_pair("2", ServerIncrement(4)),
      std::make_pair("5", ServerIncrement(6)),
      std::make_pair("4294967296", ServerIncrement(14)),
      std::make_pair("01", ServerIncrement(7)),
      std::make_pair("+1", ServerIncrement(8)),
      std::make_pair("-1", ServerIncrement(9)),
      std::make_pair("abc", ServerIncrement(11)),
      std::make_pair(".priority", ServerIncrement(12)),
  };
  Variant resolved = ResolveDeferredValueSnapshot(
      increment_map, existing_vector, server_values);
  EXPECT_EQ(resolved.map()["0"], Variant::FromInt64(15));
  EXPECT_DOUBLE_EQ(resolved.map()["1"].double_value(), 3.75);
  EXPECT_EQ(resolved.map()["2"], Variant::FromInt64(4));
  EXPECT_EQ(resolved.map()["5"], Variant::FromInt64(6));
  EXPECT_EQ(resolved.map()["4294967296"], Variant::FromInt64(14));
  EXPECT_EQ(resolved.map()["01"], Variant::FromInt64(7));
  EXPECT_EQ(resolved.map()["+1"], Variant::FromInt64(8));
  EXPECT_EQ(resolved.map()["-1"], Variant::FromInt64(9));
  EXPECT_EQ(resolved.map()["abc"], Variant::FromInt64(11));
  EXPECT_EQ(resolved.map()[".priority"], Variant::FromInt64(12));

  // Top-level increment directly against a vector replaces it with delta.
  EXPECT_EQ(ResolveDeferredValueSnapshot(ServerIncrement(13), existing_vector,
                                         server_values),
            Variant::FromInt64(13));
}

TEST(ServerValues, ResolveDeferredValueMerge) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;
  Variant merge(std::map<Variant, Variant>{
      std::make_pair("aaa", 100),
      std::make_pair("bbb", 200),
      std::make_pair("ccc/ddd", 300),
      std::make_pair("ccc/eee", ServerTimestamp()),
  });
  CompoundWrite write = CompoundWrite::FromVariantMerge(merge);
  Variant server_values = GenerateServerValues(0);
  SyncTree sync_tree = CreateTestSyncTree();

  CompoundWrite result =
      ResolveDeferredValueMerge(write, sync_tree, Path(), server_values);

  EXPECT_EQ(*result.write_tree().GetValueAt(Path("aaa")), 100);
  EXPECT_EQ(*result.write_tree().GetValueAt(Path("bbb")), 200);
  EXPECT_EQ(*result.write_tree().GetValueAt(Path("ccc/ddd")), 300);
  EXPECT_NEAR(result.write_tree().GetValueAt(Path("ccc/eee"))->int64_value(),
              current_time_ms, kEpsilonMs);
}

TEST(ServerValues, ResolveDeferredValueMergeIncrement) {
  int64_t current_time_ms = static_cast<int64_t>(time(nullptr)) * 1000L;
  SyncTree sync_tree = CreateTestSyncTree();
  Path base_path("users/u1");
  sync_tree.SetKeepSynchronized(QuerySpec(base_path), true);
  sync_tree.ApplyServerOverwrite(
      base_path,
      Variant(std::map<Variant, Variant>{
          std::make_pair("score", Variant::FromInt64(100)),
          std::make_pair("stats",
                         std::map<Variant, Variant>{
                             std::make_pair("wins", Variant::FromInt64(5)),
                             std::make_pair("rating", Variant::FromDouble(4.5)),
                         }),
          std::make_pair("tag", "bronze"),
      }));

  Variant merge(std::map<Variant, Variant>{
      std::make_pair("score", ServerIncrement(15)),
      std::make_pair("stats/wins", ServerIncrement(2)),
      std::make_pair("stats/rating", ServerIncrement(0.25)),
      std::make_pair("tag", ServerIncrement(1)),
      std::make_pair("new_counter", ServerIncrement(8)),
      std::make_pair("updated_at", ServerTimestamp()),
  });
  CompoundWrite write = CompoundWrite::FromVariantMerge(merge);
  Variant server_values = GenerateServerValues(0);

  CompoundWrite result =
      ResolveDeferredValueMerge(write, sync_tree, base_path, server_values);

  EXPECT_EQ(*result.write_tree().GetValueAt(Path("score")),
            Variant::FromInt64(115));
  EXPECT_EQ(*result.write_tree().GetValueAt(Path("stats/wins")),
            Variant::FromInt64(7));
  EXPECT_DOUBLE_EQ(
      result.write_tree().GetValueAt(Path("stats/rating"))->double_value(),
      4.75);
  EXPECT_EQ(*result.write_tree().GetValueAt(Path("tag")),
            Variant::FromInt64(1));
  EXPECT_EQ(*result.write_tree().GetValueAt(Path("new_counter")),
            Variant::FromInt64(8));
  EXPECT_NEAR(result.write_tree().GetValueAt(Path("updated_at"))->int64_value(),
              current_time_ms, kEpsilonMs);
}

TEST(ServerValues, ResolveDeferredValueSnapshotConsecutivePendingIncrements) {
  SyncTree sync_tree = CreateTestSyncTree();
  Path path("counters/visits");
  sync_tree.SetKeepSynchronized(QuerySpec(path), true);
  sync_tree.ApplyServerOverwrite(path, Variant::FromInt64(10));

  Variant server_values = GenerateServerValues(0);
  Variant first_unresolved = ServerIncrement(5);
  Variant first_resolved = ResolveDeferredValueSnapshot(
      first_unresolved, sync_tree, path, server_values);
  EXPECT_EQ(first_resolved, Variant::FromInt64(15));

  sync_tree.ApplyUserOverwrite(path, first_unresolved, first_resolved,
                               /*write_id=*/1, kOverwriteVisible,
                               kDoNotPersist);

  Variant second_unresolved = ServerIncrement(7);
  Variant second_resolved = ResolveDeferredValueSnapshot(
      second_unresolved, sync_tree, path, server_values);
  EXPECT_EQ(second_resolved, Variant::FromInt64(22));
}

TEST(ServerValues, ResolveDeferredValueTreeIncrement) {
  SyncTree sync_tree = CreateTestSyncTree();
  sync_tree.SetKeepSynchronized(QuerySpec(Path("presence/u1")), true);
  sync_tree.ApplyServerOverwrite(
      Path("presence/u1"),
      Variant(std::map<Variant, Variant>{
          std::make_pair("sessions", Variant::FromInt64(3)),
      }));
  sync_tree.SetKeepSynchronized(QuerySpec(Path("stats/total")), true);
  sync_tree.ApplyServerOverwrite(Path("stats/total"), Variant::FromInt64(42));

  SparseSnapshotTree on_disconnect;
  on_disconnect.Remember(Path("presence/u1/sessions"), ServerIncrement(-1));
  on_disconnect.Remember(Path("stats/total"), ServerIncrement(-5));
  on_disconnect.Remember(Path("stats/missing"), ServerIncrement(9));

  Variant server_values = GenerateServerValues(0);
  SparseSnapshotTree resolved =
      ResolveDeferredValueTree(on_disconnect, sync_tree, server_values);

  std::map<Path, Variant> collected;
  resolved.ForEachTree(
      Path(), [&collected](const Path& prefix_path, const Variant& node) {
        collected[prefix_path] = node;
      });
  ASSERT_EQ(collected.size(), 3);
  EXPECT_EQ(collected[Path("presence/u1/sessions")], Variant::FromInt64(2));
  EXPECT_EQ(collected[Path("stats/total")], Variant::FromInt64(37));
  EXPECT_EQ(collected[Path("stats/missing")], Variant::FromInt64(9));
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
