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

#ifndef FIREBASE_APP_SRC_SCENE_EVENT_POLICY_H_
#define FIREBASE_APP_SRC_SCENE_EVENT_POLICY_H_

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace firebase {
namespace util {
namespace internal {

static constexpr size_t kMaxSceneEventHandlers = 64;

enum class SceneEventKind {
  kOpenUrl,
  kContinueUserActivity,
};

struct DedupEntry {
  SceneEventKind kind = SceneEventKind::kOpenUrl;
  std::string key;
  std::chrono::steady_clock::time_point timestamp{};
};

// Fixed-window overlap cache suppressing async willConnectToSession: ->
// openURLContexts: / continueUserActivity: duplicates within 500 ms.
class SceneEventDedupCache {
 public:
  static constexpr std::chrono::milliseconds kDefaultWindow{500};
  static constexpr size_t kMaxEntries = 32;

  inline bool IsSuppressed(SceneEventKind kind, std::string_view key,
                           std::chrono::steady_clock::time_point now) const;
  inline void Record(SceneEventKind kind, std::string_view key,
                     std::chrono::steady_clock::time_point now);
  inline void Reset();
  inline size_t Size() const { return entries_.size(); }

 private:
  std::vector<DedupEntry> entries_;
};

inline bool SceneEventDedupCache::IsSuppressed(
    SceneEventKind kind, std::string_view key,
    std::chrono::steady_clock::time_point now) const {
  if (key.empty()) {
    return false;
  }
  for (const auto& entry : entries_) {
    if (entry.kind == kind && entry.key == key) {
      return now >= entry.timestamp && (now - entry.timestamp) < kDefaultWindow;
    }
  }
  return false;
}

inline void SceneEventDedupCache::Record(
    SceneEventKind kind, std::string_view key,
    std::chrono::steady_clock::time_point now) {
  if (key.empty()) {
    return;
  }
  for (auto& entry : entries_) {
    if (entry.kind == kind && entry.key == key) {
      entry.timestamp = now;
      return;
    }
  }
  if (entries_.size() >= kMaxEntries) {
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [now](const DedupEntry& entry) {
                                    return now >= entry.timestamp &&
                                           (now - entry.timestamp) >=
                                               kDefaultWindow;
                                  }),
                   entries_.end());
    if (entries_.size() >= kMaxEntries) {
      entries_.erase(entries_.begin());
    }
  }
  entries_.push_back(DedupEntry{kind, std::string(key), now});
}

inline void SceneEventDedupCache::Reset() { entries_.clear(); }

// Bounded two-phase lock-safe FIFO buffer tracking per-handler delivery via
// bitmasks and returning evicted/retired payloads so callers destroy ARC ObjC
// objects strictly after releasing os_unfair_lock.
template <typename Payload>
class ColdLaunchEventBuffer {
 public:
  static constexpr size_t kMaxPendingEvents = 16;

  struct PendingEntry {
    uint64_t id = 0;
    Payload payload;
  };

  bool Push(Payload payload, uint64_t already_delivered_mask,
            uint64_t required_handlers_mask, Payload* evicted_out = nullptr) {
    if (required_handlers_mask == 0 ||
        (already_delivered_mask & required_handlers_mask) ==
            required_handlers_mask) {
      return false;
    }
    if (entries_.size() >= kMaxPendingEvents) {
      if (evicted_out != nullptr) {
        *evicted_out = std::move(entries_.front().payload);
      }
      entries_.erase(entries_.begin());
    }
    entries_.push_back(Entry{next_id_++, std::move(payload),
                             already_delivered_mask, /*in_flight_mask=*/0,
                             required_handlers_mask});
    return true;
  }

  std::vector<PendingEntry> PendingForHandler(uint64_t handler_bit) const {
    std::vector<PendingEntry> pending;
    if (handler_bit == 0) {
      return pending;
    }
    for (const auto& entry : entries_) {
      if ((entry.required_handlers_mask & handler_bit) != 0 &&
          (entry.delivered_mask & handler_bit) == 0 &&
          (entry.in_flight_mask & handler_bit) == 0) {
        pending.push_back(PendingEntry{entry.id, entry.payload});
      }
    }
    return pending;
  }

  std::vector<PendingEntry> ClaimPendingForHandler(uint64_t handler_bit) {
    std::vector<PendingEntry> claimed;
    if (handler_bit == 0) {
      return claimed;
    }
    for (auto& entry : entries_) {
      if ((entry.required_handlers_mask & handler_bit) != 0 &&
          (entry.delivered_mask & handler_bit) == 0 &&
          (entry.in_flight_mask & handler_bit) == 0) {
        entry.in_flight_mask |= handler_bit;
        claimed.push_back(PendingEntry{entry.id, entry.payload});
      }
    }
    return claimed;
  }

  void CompleteDelivery(const std::vector<uint64_t>& claimed_ids,
                        const std::vector<uint64_t>& delivered_ids,
                        uint64_t handler_bit,
                        std::vector<Payload>* retired_out = nullptr) {
    if (handler_bit == 0 || (claimed_ids.empty() && delivered_ids.empty())) {
      return;
    }
    for (uint64_t id : claimed_ids) {
      for (auto& entry : entries_) {
        if (entry.id == id) {
          entry.in_flight_mask &= ~handler_bit;
          break;
        }
      }
    }
    for (uint64_t id : delivered_ids) {
      for (auto& entry : entries_) {
        if (entry.id == id) {
          entry.in_flight_mask &= ~handler_bit;
          entry.delivered_mask |= handler_bit;
          break;
        }
      }
    }
    RetireCompletedEntries(retired_out);
  }

  void MarkDelivered(const std::vector<uint64_t>& ids, uint64_t handler_bit,
                     std::vector<Payload>* retired_out = nullptr) {
    CompleteDelivery(ids, ids, handler_bit, retired_out);
  }

  size_t Size() const { return entries_.size(); }

  void Clear(std::vector<Payload>* retired_out = nullptr) {
    if (retired_out != nullptr) {
      retired_out->reserve(retired_out->size() + entries_.size());
      for (auto& entry : entries_) {
        retired_out->push_back(std::move(entry.payload));
      }
    }
    entries_.clear();
  }

 private:
  struct Entry {
    uint64_t id = 0;
    Payload payload;
    uint64_t delivered_mask = 0;
    uint64_t in_flight_mask = 0;
    uint64_t required_handlers_mask = 0;
  };

  void RetireCompletedEntries(std::vector<Payload>* retired_out) {
    auto write_it = entries_.begin();
    for (auto read_it = entries_.begin(); read_it != entries_.end();
         ++read_it) {
      if ((read_it->delivered_mask & read_it->required_handlers_mask) ==
          read_it->required_handlers_mask) {
        if (retired_out != nullptr) {
          retired_out->push_back(std::move(read_it->payload));
        }
      } else {
        if (write_it != read_it) {
          *write_it = std::move(*read_it);
        }
        ++write_it;
      }
    }
    entries_.erase(write_it, entries_.end());
  }

  uint64_t next_id_ = 1;
  std::vector<Entry> entries_;
};

// Builds candidate Objective-C runtime class names for an Info.plist
// UISceneDelegateClassName value, appending a Swift C99ext module-qualified
// candidate (<SanitizedModule>.<Class>) when raw_class_name is unqualified.
inline std::vector<std::string> BuildSceneDelegateClassCandidates(
    std::string_view raw_class_name, std::string_view executable_name) {
  if (raw_class_name.empty()) {
    return {};
  }
  std::vector<std::string> candidates;
  candidates.emplace_back(raw_class_name);
  if (raw_class_name.find('.') != std::string_view::npos ||
      executable_name.empty()) {
    return candidates;
  }

  std::string sanitized_module;
  sanitized_module.reserve(executable_name.size());
  for (char ch : executable_name) {
    const unsigned char c = static_cast<unsigned char>(ch);
    const bool is_ascii_letter =
        (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    const bool is_ascii_digit = (c >= '0' && c <= '9');
    if (is_ascii_letter || is_ascii_digit || c == '_') {
      sanitized_module.push_back(ch);
    } else {
      sanitized_module.push_back('_');
    }
  }
  if (!sanitized_module.empty()) {
    const unsigned char first = static_cast<unsigned char>(sanitized_module[0]);
    if (first >= '0' && first <= '9') {
      sanitized_module[0] = '_';
    }
  }

  std::string qualified;
  qualified.reserve(sanitized_module.size() + 1 + raw_class_name.size());
  qualified.append(sanitized_module);
  qualified.push_back('.');
  qualified.append(raw_class_name.data(), raw_class_name.size());
  candidates.push_back(std::move(qualified));
  return candidates;
}

}  // namespace internal
}  // namespace util
}  // namespace firebase

#endif  // FIREBASE_APP_SRC_SCENE_EVENT_POLICY_H_
