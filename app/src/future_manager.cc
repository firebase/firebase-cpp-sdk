/*
 * Copyright 2016 Google LLC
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

#include "app/src/future_manager.h"

namespace firebase {

FutureManager::FutureManager() {}

FutureManager::~FutureManager() {
  {
    MutexLock lock(future_api_mutex_);
    // Move all future APIs to the orphaned list.
    for (auto i = future_apis_.begin(); i != future_apis_.end(); ++i) {
      orphaned_future_apis_.insert(i->second);
    }
    future_apis_.clear();
  }
  CleanupOrphanedFutureApis(/*force_delete_all=*/true);
}

void FutureManager::AllocFutureApi(void* owner, int num_fns) {
  ReferenceCountedFutureImpl* impl = new ReferenceCountedFutureImpl(num_fns);
  InsertFutureApi(owner, impl);
}

void FutureManager::InsertFutureApi(void* owner,
                                    ReferenceCountedFutureImpl* api) {
  bool should_cleanup = false;
  {
    MutexLock lock(future_api_mutex_);
    orphaned_future_apis_.erase(api);
    auto found = future_apis_.find(owner);
    if (found != future_apis_.end()) {
      // Orphan the existing API, and set the new one.
      orphaned_future_apis_.insert(found->second);
      future_apis_[owner] = api;
      should_cleanup = true;
    } else {
      future_apis_.insert(std::make_pair(owner, api));
    }
  }
  if (should_cleanup) {
    CleanupOrphanedFutureApis();
  }
}

void FutureManager::MoveFutureApi(void* prev_owner, void* new_owner) {
  bool should_cleanup = false;
  {
    MutexLock lock(future_api_mutex_);

    auto found = future_apis_.find(prev_owner);
    if (found != future_apis_.end()) {
      ReferenceCountedFutureImpl* future_api = found->second;
      future_apis_.erase(found);
      orphaned_future_apis_.erase(future_api);
      auto new_found = future_apis_.find(new_owner);
      if (new_found != future_apis_.end()) {
        orphaned_future_apis_.insert(new_found->second);
        future_apis_[new_owner] = future_api;
        should_cleanup = true;
      } else {
        future_apis_.insert(std::make_pair(new_owner, future_api));
      }
    }
  }
  if (should_cleanup) {
    CleanupOrphanedFutureApis();
  }
}

void FutureManager::ReleaseFutureApi(void* prev_owner) {
  bool should_cleanup = false;
  {
    MutexLock lock(future_api_mutex_);

    auto found = future_apis_.find(prev_owner);
    if (found != future_apis_.end()) {
      // Move the API to the orphaned list.
      orphaned_future_apis_.insert(found->second);
      future_apis_.erase(found);
      should_cleanup = true;
    }
  }
  if (should_cleanup) {
    CleanupOrphanedFutureApis();
  }
}

ReferenceCountedFutureImpl* FutureManager::GetFutureApi(void* owner) {
  MutexLock lock(future_api_mutex_);

  auto found = future_apis_.find(owner);
  if (found != future_apis_.end()) {
    return found->second;
  } else {
    return nullptr;
  }
}

void FutureManager::CleanupOrphanedFutureApis(bool force_delete_all) {
  std::vector<ReferenceCountedFutureImpl*> to_delete;
  {
    MutexLock lock(future_api_mutex_);
    for (auto api = orphaned_future_apis_.begin();
         api != orphaned_future_apis_.end(); ++api) {
      if (IsSafeToDeleteFutureApi(*api)) {
        to_delete.push_back(*api);
      } else if (force_delete_all) {
        // Deleting an API while it's running a callback (which could have
        // triggered the current call to `CleanupOrphanedFutureApis`) will lead
        // to a use-after-free. Instead, mark the API to be deleted once the
        // callback finishes.
        if ((*api)->IsRunningCallback()) {
          (*api)->MarkOrphaned();
        } else {
          to_delete.push_back(*api);
        }
      }
    }

    for (size_t i = 0; i < to_delete.size(); ++i) {
      orphaned_future_apis_.erase(to_delete[i]);
    }
  }

  // Register cleanup sentinels and delete detached APIs outside
  // future_api_mutex_ so payload destructors (for example, DataSnapshot
  // unregistering from CleanupNotifier) never acquire CleanupNotifier::mutex_
  // while holding future_api_mutex_.
  for (size_t i = 0; i < to_delete.size(); ++i) {
    auto* api = to_delete[i];
    // Deleting the API could result in the side effect of running
    // CleanupOrphanedFutureApis() again so make sure the API we're going to
    // delete has not already been destroyed.
    api->cleanup().cleanup_notifier().RegisterObject(
        &to_delete[i], [](void* object) {
          *(reinterpret_cast<ReferenceCountedFutureImpl**>(object)) = nullptr;
        });
  }

  for (size_t i = 0; i < to_delete.size(); ++i) {
    auto* api = to_delete[i];
    if (api) delete api;
  }
}

bool FutureManager::IsSafeToDeleteFutureApi(ReferenceCountedFutureImpl* api) {
  MutexLock lock(future_api_mutex_);
  return api ? api->IsSafeToDelete() && !api->IsReferencedExternally() : false;
}

// NOLINTNEXTLINE - allow namespace overridden
}  // namespace firebase
