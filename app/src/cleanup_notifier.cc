/*
 * Copyright 2018 Google LLC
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

#include "app/src/cleanup_notifier.h"

#include <assert.h>

#include <algorithm>

namespace firebase {

Mutex* CleanupNotifier::cleanup_notifiers_by_owner_mutex_ = new Mutex();
std::map<void*, CleanupNotifier*>* CleanupNotifier::cleanup_notifiers_by_owner_;

CleanupNotifier::CleanupNotifier()
    : cleaned_up_(false),
      active_cleanup_count_(0),
      active_callback_object_(nullptr) {
  MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
  if (!cleanup_notifiers_by_owner_) {
    cleanup_notifiers_by_owner_ = new std::map<void*, CleanupNotifier*>();
  }
}

CleanupNotifier::~CleanupNotifier() {
  CleanupAll();
  UnregisterAllOwners();
  {
    MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
    if (cleanup_notifiers_by_owner_ && cleanup_notifiers_by_owner_->empty()) {
      delete cleanup_notifiers_by_owner_;
      cleanup_notifiers_by_owner_ = nullptr;
    }
  }
}

void CleanupNotifier::RegisterObject(void* object, CleanupCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto i = callbacks_.find(object);
  if (i != callbacks_.end()) {
    i->second = callback;
  } else {
    callbacks_.insert(std::make_pair(object, callback));
  }
}

void CleanupNotifier::UnregisterObject(void* object) {
  std::unique_lock<std::mutex> lock(mutex_);
  const std::thread::id self = std::this_thread::get_id();
  cv_.wait(lock, [this, object, self]() {
    return active_callback_object_ != object || active_callback_thread_ == self;
  });
  callbacks_.erase(object);
}

bool CleanupNotifier::UnregisterObjectNoWait(void* object) {
  std::lock_guard<std::mutex> lock(mutex_);
  return callbacks_.erase(object) > 0;
}

void CleanupNotifier::CleanupAll() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (cleaned_up_) {
    return;
  }
  const std::thread::id self = std::this_thread::get_id();
  if (active_cleanup_count_ > 0) {
    if (active_callback_thread_ == self) {
      // Re-entrant call from inside an active callback on the same thread; the
      // outer CleanupAll() loop will continue draining remaining entries.
      return;
    }
    cv_.wait(lock, [this]() { return active_cleanup_count_ == 0; });
    if (cleaned_up_) {
      return;
    }
  }
  ++active_cleanup_count_;
  while (!callbacks_.empty()) {
    auto it = callbacks_.begin();
    void* object = it->first;
    CleanupCallback callback = it->second;
    callbacks_.erase(it);
    active_callback_object_ = object;
    active_callback_thread_ = self;
    lock.unlock();

    callback(object);

    lock.lock();
    active_callback_object_ = nullptr;
    active_callback_thread_ = std::thread::id();
    cv_.notify_all();
  }
  --active_cleanup_count_;
  cleaned_up_ = true;
  cv_.notify_all();
}

void CleanupNotifier::UnregisterAllOwners() {
  MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
  while (owners_.begin() != owners_.end()) {
    UnregisterOwner(this, owners_[0]);
  }
}

void CleanupNotifier::RegisterOwner(CleanupNotifier* notifier, void* owner) {
  MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
  assert(cleanup_notifiers_by_owner_);
  auto it = cleanup_notifiers_by_owner_->find(owner);
  if (it != cleanup_notifiers_by_owner_->end()) UnregisterOwner(it);
  (*cleanup_notifiers_by_owner_)[owner] = notifier;
  notifier->owners_.push_back(owner);
}

void CleanupNotifier::UnregisterOwner(CleanupNotifier* notifier, void* owner) {
  MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
  assert(cleanup_notifiers_by_owner_);
  auto it = cleanup_notifiers_by_owner_->find(owner);
  if (it != cleanup_notifiers_by_owner_->end()) UnregisterOwner(it);
}

void CleanupNotifier::UnregisterOwner(
    std::map<void*, CleanupNotifier*>::iterator it) {
  MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
  assert(cleanup_notifiers_by_owner_);
  void* owner = it->first;
  CleanupNotifier* notifier = it->second;
  cleanup_notifiers_by_owner_->erase(it);
  auto* owners = &notifier->owners_;
  auto owner_it = std::find(owners->begin(), owners->end(), owner);
  assert(owner_it != owners->end());
  owners->erase(owner_it);
}

CleanupNotifier* CleanupNotifier::FindByOwner(void* owner) {
  MutexLock lock(*cleanup_notifiers_by_owner_mutex_);
  if (!cleanup_notifiers_by_owner_) return nullptr;
  auto it = cleanup_notifiers_by_owner_->find(owner);
  return it != cleanup_notifiers_by_owner_->end() ? it->second : nullptr;
}

// NOLINTNEXTLINE - allow namespace overridden
}  // namespace firebase
