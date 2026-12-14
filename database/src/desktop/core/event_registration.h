// Copyright 2018 Google LLC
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

#ifndef FIREBASE_DATABASE_SRC_DESKTOP_CORE_EVENT_REGISTRATION_H_
#define FIREBASE_DATABASE_SRC_DESKTOP_CORE_EVENT_REGISTRATION_H_

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "app/src/assert.h"
#include "app/src/path.h"
#include "database/src/common/query_spec.h"
#include "database/src/desktop/view/change.h"
#include "database/src/desktop/view/event_type.h"
#include "firebase/database/common.h"

namespace firebase {
namespace database {
namespace internal {

struct Event;

// An EventRegistration is an abstract class that can contain any kind of event
// listener, even no listener at all. Any time a change is made the change will
// be passed to all event registrations at that location to see which if any
// should respond to it, and if so, it will generate an appropriate event that
// can be used to fire the event later.
class EventRegistration
    : public std::enable_shared_from_this<EventRegistration> {
 public:
  // Indicates whether this EventRegistration has been removed from the
  // database. A removed EventRegistration will not fire any incoming Events.
  enum Status {
    kRemoved,
    kActive,
  };

  enum class ListenerKind {
    kValue,
    kChild,
    kInternal,
  };

  explicit EventRegistration(const QuerySpec& query_spec)
      : query_spec_(query_spec) {}

  virtual ~EventRegistration();

  // Determine if this event registration should respond to the given event
  // type.
  virtual bool RespondsTo(EventType event_type) = 0;

  // Create an event that we can later respond to with FireEvent.
  virtual Event GenerateEvent(const Change& change,
                              const QuerySpec& query_spec) = 0;

  // Returns true if this EventRegistration contains the given listener.
  // Notes: This takes a void* because ValueListener and ChildListener do not
  // share a common base class.
  virtual bool MatchesListener(const void* listener_ptr) const = 0;

  virtual ListenerKind listener_kind() const = 0;
  virtual const void* listener_key() const = 0;

  // Execute the event. Generally this means consuming the Event data and using
  // it to trigger a Listener.
  void SafelyFireEvent(const Event& event);

  // Cancel the event, passing along the given error code.
  void SafelyFireCancelEvent(Error error);

  // Marks status_ = kRemoved without blocking.
  void MarkRemoved();

  // Atomically sets status_ = kRemoved and returns true if any thread
  // (including the calling thread) is currently inside a guarded callback.
  bool MarkRemovedAndHasAnyActiveCallback();

  // Returns true if any thread is currently inside a guarded callback.
  bool HasAnyActiveCallback() const;

  // Marks status_ = kRemoved and blocks until every thread OTHER than
  // std::this_thread::get_id() exits SafelyFireEvent / SafelyFireCancelEvent.
  void CancelAndWait();

  // Returns the current status of this EventRegistration, indicating whether
  // this registration has been removed from the database or not.
  Status status() const;

  bool IsRemoved() const;

  const QuerySpec& query_spec() const { return query_spec_; }

  bool is_user_initiated() const { return is_user_initiated_; }

  void set_is_user_initiated(bool is_user_initiated) {
    is_user_initiated_ = is_user_initiated;
  }

 protected:
  // Exception-free self-pointer lookup (-fno-exceptions safe).
  std::shared_ptr<EventRegistration> SelfSharedPtr() {
    std::shared_ptr<EventRegistration> self = weak_from_this().lock();
    FIREBASE_DEV_ASSERT_MESSAGE(
        self != nullptr, "EventRegistration must be owned by std::shared_ptr.");
    return self;
  }

  virtual void FireEvent(const Event& event) = 0;

  virtual void FireCancelEvent(Error error) = 0;

 private:
  template <typename Fn>
  void RunGuardedCallback(Fn&& fn);

  mutable std::mutex state_mutex_;
  std::condition_variable state_cv_;
  Status status_ = kActive;
  std::vector<std::thread::id> active_callback_threads_;

  QuerySpec query_spec_;

  bool is_user_initiated_ = false;
};

}  // namespace internal
}  // namespace database
}  // namespace firebase

#endif  // FIREBASE_DATABASE_SRC_DESKTOP_CORE_EVENT_REGISTRATION_H_
