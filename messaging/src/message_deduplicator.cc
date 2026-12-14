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

#include "messaging/src/message_deduplicator.h"

#include <string>
#include <utility>

namespace firebase {
namespace messaging {
namespace internal {

MessageDeduplicator::MessageDeduplicator(size_t max_entries)
    : max_entries_(max_entries) {}

bool MessageDeduplicator::ShouldDeliver(std::string_view message_id,
                                        bool notification_opened) {
  if (message_id.empty() || max_entries_ == 0) {
    return true;
  }

  MutexLock lock(mutex_);
  std::string key(message_id);
  auto it = seen_.find(key);
  if (it != seen_.end()) {
    // Allow transitioning from a non-opened delivery (for example, foreground
    // receipt) to an opened delivery (user tapped the notification), while
    // suppressing duplicate deliveries with the same state or trailing
    // non-opened deliveries after an already-opened delivery.
    if (notification_opened && !it->second) {
      it->second = true;
      return true;
    }
    return false;
  }

  while (order_.size() >= max_entries_) {
    seen_.erase(order_.front());
    order_.pop_front();
  }

  seen_.emplace(key, notification_opened);
  order_.push_back(std::move(key));
  return true;
}

void MessageDeduplicator::Clear() {
  MutexLock lock(mutex_);
  seen_.clear();
  order_.clear();
}

}  // namespace internal
}  // namespace messaging
}  // namespace firebase
