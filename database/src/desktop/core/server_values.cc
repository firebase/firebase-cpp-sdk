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

#include <cstdint>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <string>

#include "app/src/include/firebase/variant.h"
#include "app/src/optional.h"
#include "app/src/path.h"
#include "database/src/desktop/core/compound_write.h"
#include "database/src/desktop/core/sync_tree.h"
#include "database/src/desktop/util_desktop.h"

namespace firebase {
namespace database {
namespace internal {

namespace {

const char kNameSubkeyServerValue[] = ".sv";
const char kNameOpTimestamp[] = "timestamp";
const char kNameOpIncrement[] = "increment";

// Defers looking up existing values from a SyncTree until actually needed
// (e.g., when resolving an increment server value).
class ValueProvider {
 public:
  virtual ~ValueProvider() = default;
  virtual std::unique_ptr<ValueProvider> GetImmediateChild(
      const std::string& child_key) const = 0;
  virtual Variant Node() const = 0;
};

class ExistingValueProvider : public ValueProvider {
 public:
  explicit ExistingValueProvider(const Variant& node) : node_(node) {}

  std::unique_ptr<ValueProvider> GetImmediateChild(
      const std::string& child_key) const override {
    if (node_.is_vector()) {
      // Match RTDB array-as-map key semantics: canonical non-negative base-10
      // integer indices without leading zeros, signs, or whitespace.
      if (!child_key.empty() && child_key[0] >= '0' && child_key[0] <= '9' &&
          !(child_key[0] == '0' && child_key.size() > 1)) {
        int64_t index = -1;
        if (ParseInteger(child_key.c_str(), &index) && index >= 0 &&
            static_cast<uint64_t>(index) <
                static_cast<uint64_t>(node_.vector().size())) {
          return std::make_unique<ExistingValueProvider>(
              node_.vector()[static_cast<size_t>(index)]);
        }
      }
      return std::make_unique<ExistingValueProvider>(GetNullVariant());
    }
    return std::make_unique<ExistingValueProvider>(
        VariantGetChild(&node_, child_key));
  }

  Variant Node() const override { return node_; }

 private:
  const Variant& node_;
};

class DeferredValueProvider : public ValueProvider {
 public:
  DeferredValueProvider(const SyncTree& sync_tree, const Path& path)
      : sync_tree_(sync_tree), path_(path) {}

  std::unique_ptr<ValueProvider> GetImmediateChild(
      const std::string& child_key) const override {
    return std::make_unique<DeferredValueProvider>(sync_tree_,
                                                   path_.GetChild(child_key));
  }

  Variant Node() const override {
    Optional<Variant> existing = sync_tree_.CalcCompleteEventCache(path_, {});
    return existing.has_value() ? *existing : Variant::Null();
  }

 private:
  const SyncTree& sync_tree_;
  Path path_;
};

Optional<Variant> ResolveScalarDeferredValue(const Variant& op,
                                             const Variant& server_values) {
  if (op.is_string() && strcmp(op.string_value(), kNameOpTimestamp) == 0) {
    const Variant* resolved = GetInternalVariant(&server_values, op);
    if (resolved != nullptr) {
      return Optional<Variant>(*resolved);
    }
  }
  return Optional<Variant>();
}

Optional<Variant> ResolveComplexDeferredValue(const Variant& op,
                                              const ValueProvider& existing) {
  if (!op.is_map()) {
    return Optional<Variant>();
  }
  const Variant* incr =
      MapGet(&op.map(), Variant::FromStaticString(kNameOpIncrement));
  if (incr == nullptr || !incr->is_numeric()) {
    return Optional<Variant>();
  }

  // Incrementing a non-number sets the value to the incremented amount.
  Variant existing_node = existing.Node();
  const Variant* existing_val = GetVariantValue(&existing_node);
  if (!existing_val->is_numeric()) {
    return Optional<Variant>(*incr);
  }

  if (incr->is_int64() && existing_val->is_int64()) {
    int64_t delta = incr->int64_value();
    int64_t base = existing_val->int64_value();
    bool overflow =
        (delta > 0 && base > std::numeric_limits<int64_t>::max() - delta) ||
        (delta < 0 && base < std::numeric_limits<int64_t>::min() - delta);
    if (!overflow) {
      return Optional<Variant>(Variant::FromInt64(base + delta));
    }
  }

  double delta_double = incr->is_int64()
                            ? static_cast<double>(incr->int64_value())
                            : incr->double_value();
  double base_double = existing_val->is_int64()
                           ? static_cast<double>(existing_val->int64_value())
                           : existing_val->double_value();
  return Optional<Variant>(Variant::FromDouble(base_double + delta_double));
}

Variant ResolveDeferredLeafValue(const Variant& value,
                                 const ValueProvider& existing,
                                 const Variant& server_values) {
  const Variant* op = GetInternalVariant(&value, kNameSubkeyServerValue);
  if (op == nullptr) {
    return value;
  }
  Optional<Variant> resolved;
  if (op->is_string()) {
    resolved = ResolveScalarDeferredValue(*op, server_values);
  } else if (op->is_map()) {
    resolved = ResolveComplexDeferredValue(*op, existing);
  }
  return resolved.has_value() ? *resolved : value;
}

Variant ResolveDeferredValueSnapshotInternal(const Variant& data,
                                             const ValueProvider& existing,
                                             const Variant& server_values) {
  Variant raw_priority = GetVariantPriority(data);
  Variant priority = ResolveDeferredLeafValue(
      raw_priority, *existing.GetImmediateChild(kPriorityKey), server_values);

  // If this node itself is a deferred server value (possibly with a
  // ".priority" sibling or ".value" wrapper), resolve it as a leaf.
  if (GetInternalVariant(&data, kNameSubkeyServerValue) != nullptr) {
    Variant resolved = ResolveDeferredLeafValue(*GetVariantValue(&data),
                                                existing, server_values);
    return CombineValueAndPriority(resolved, priority);
  }

  if (VariantIsLeaf(data)) {
    return CombineValueAndPriority(*GetVariantValue(&data), priority);
  }

  const Variant* value = GetVariantValue(&data);
  if (value->is_map()) {
    Variant new_data = Variant::EmptyMap();
    for (const auto& kvp : value->map()) {
      if (kvp.first.is_string() && IsPriorityKey(kvp.first.string_value())) {
        continue;
      }
      std::string child_key = kvp.first.is_string()
                                  ? kvp.first.string_value()
                                  : kvp.first.AsString().string_value();
      new_data.map()[kvp.first] = ResolveDeferredValueSnapshotInternal(
          kvp.second, *existing.GetImmediateChild(child_key), server_values);
    }
    return CombineValueAndPriority(new_data, priority);
  }

  return CombineValueAndPriority(data, priority);
}

}  // namespace

Variant GenerateServerValues(int64_t server_time_offset) {
  Variant server_values = Variant::EmptyMap();
  int64_t corrected_time =
      static_cast<int64_t>(time(nullptr)) * 1000L + server_time_offset;
  server_values.map()[kNameOpTimestamp] = Variant::FromInt64(corrected_time);
  return server_values;
}

Variant ResolveDeferredValue(const Variant& value, const Variant& existing,
                             const Variant& server_values) {
  return ResolveDeferredLeafValue(value, ExistingValueProvider(existing),
                                  server_values);
}

SparseSnapshotTree ResolveDeferredValueTree(const SparseSnapshotTree& tree,
                                            const SyncTree& sync_tree,
                                            const Variant& server_values) {
  SparseSnapshotTree resolved_tree;
  tree.ForEachTree(Path(), [&resolved_tree, &sync_tree, &server_values](
                               const Path& prefix_path, const Variant& node) {
    resolved_tree.Remember(
        prefix_path, ResolveDeferredValueSnapshot(node, sync_tree, prefix_path,
                                                  server_values));
  });
  return resolved_tree;
}

Variant ResolveDeferredValueSnapshot(const Variant& data,
                                     const Variant& existing,
                                     const Variant& server_values) {
  return ResolveDeferredValueSnapshotInternal(
      data, ExistingValueProvider(existing), server_values);
}

Variant ResolveDeferredValueSnapshot(const Variant& data,
                                     const SyncTree& sync_tree,
                                     const Path& path,
                                     const Variant& server_values) {
  return ResolveDeferredValueSnapshotInternal(
      data, DeferredValueProvider(sync_tree, path), server_values);
}

CompoundWrite ResolveDeferredValueMerge(const CompoundWrite& merge,
                                        const SyncTree& sync_tree,
                                        const Path& path,
                                        const Variant& server_values) {
  return merge.write_tree().Fold(
      Path(),
      [&sync_tree, &path, &server_values](const Path& child_path,
                                          const Variant& child,
                                          const CompoundWrite& accum) {
        return accum.AddWrite(
            child_path,
            ResolveDeferredValueSnapshot(
                child, sync_tree, path.GetChild(child_path), server_values));
      },
      CompoundWrite());
}

}  // namespace internal
}  // namespace database
}  // namespace firebase
