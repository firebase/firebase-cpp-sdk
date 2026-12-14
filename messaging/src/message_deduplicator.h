// Copyright 2026 Google LLC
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

#ifndef FIREBASE_MESSAGING_SRC_MESSAGE_DEDUPLICATOR_H_
#define FIREBASE_MESSAGING_SRC_MESSAGE_DEDUPLICATOR_H_

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>

#include "app/src/include/firebase/internal/mutex.h"

namespace firebase {
namespace messaging {
namespace internal {

// Thread-safe, bounded cache that deduplicates delivered messages by their
// message ID while still allowing a previously received non-opened message to
// be delivered again when the user opens (taps) the notification.
//
// Messages with an empty message_id are never deduplicated.
class MessageDeduplicator {
 public:
  static constexpr size_t kDefaultMaxEntries = 128;

  explicit MessageDeduplicator(size_t max_entries = kDefaultMaxEntries);

  MessageDeduplicator(const MessageDeduplicator&) = delete;
  MessageDeduplicator& operator=(const MessageDeduplicator&) = delete;

  // Returns true if the message should be delivered to the listener, recording
  // it in the cache. Returns false if it is a duplicate of a message already
  // recorded in the cache.
  bool ShouldDeliver(std::string_view message_id, bool notification_opened);

  // Removes all recorded message IDs from the cache.
  void Clear();

 private:
  const size_t max_entries_;
  Mutex mutex_;
  // Maps message_id -> whether an opened (tapped) delivery has already been
  // recorded for that message_id.
  std::unordered_map<std::string, bool> seen_;
  // FIFO insertion order of keys currently present in seen_.
  std::deque<std::string> order_;
};

}  // namespace internal
}  // namespace messaging
}  // namespace firebase

#endif  // FIREBASE_MESSAGING_SRC_MESSAGE_DEDUPLICATOR_H_
