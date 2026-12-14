/*
 * Copyright 2021 Google LLC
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

#ifndef FIREBASE_FIRESTORE_SRC_MAIN_PROMISE_MAIN_H_
#define FIREBASE_FIRESTORE_SRC_MAIN_PROMISE_MAIN_H_

#include <memory>
#include <mutex>  // NOLINT(build/c++11)
#include <utility>

#include "Firestore/core/src/util/status.h"
#include "Firestore/core/src/util/statusor.h"
#include "absl/meta/type_traits.h"
#include "app/src/cleanup_notifier.h"
#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "firebase/firestore/firestore_errors.h"
#include "firestore/src/common/hard_assert_common.h"

#if defined(__ANDROID__)
#error "This header should not be used on Android."
#endif

namespace firebase {
namespace firestore {

// Simplifies working with a Firebase future.
//
// `Promise` preallocates a result in its constructor and keeps track of the
// handle. Copies share the same underlying state and cleanup registration, so
// `Promise` can be freely copied and moved across threads without racing
// against `CleanupNotifier::CleanupAll()`. The given
// `ReferenceCountedFutureImpl` is presumed to stay valid for the whole lifetime
// of this `Promise` (until cleanup runs).
//
// `Promise` guarantees that it refers to a valid future backed by `LastResults`
// array until cleaned up.
template <typename ResultT>
class Promise {
 public:
  // Creates a future backed by `LastResults` cache.
  Promise(CleanupNotifier* cleanup,
          ReferenceCountedFutureImpl* future_api,
          int identifier)
      : state_(std::make_shared<State>(cleanup, future_api, identifier)) {}

  ~Promise() = default;

  Promise(const Promise& rhs) = default;
  Promise(Promise&& rhs) noexcept = default;
  Promise& operator=(const Promise& rhs) = default;
  Promise& operator=(Promise&& rhs) noexcept = default;

  // This is only a template function to enable SFINAE. The `Promise` will have
  // either `SetValue(ResultT)` or `SetValue()` defined, based on whether
  // `ResultT` is `void`.
  //
  // Note that `DummyT` is necessary because SFINAE only applies if template
  // arguments are being substituted during _instantiation_. If `ResultT` were
  // used directly, the unnamed template argument would have been known at the
  // point of declaration, and SFINAE wouldn't apply, resulting in an error.
  template <typename DummyT = ResultT,
            typename = absl::enable_if_t<!std::is_void<DummyT>::value>>
  void SetValue(DummyT result) {
    ActiveState active = AcquireActive();
    if (active.future_api == nullptr) {
      return;
    }
    active.future_api->Complete(*active.handle, NoError(), /*error_message=*/"",
                                [&](ResultT* value) {
                                  // Future API doesn't support moving the
                                  // value, use callback to achieve this.
                                  *value = std::move(result);
                                });
  }

  template <typename DummyT = ResultT,
            typename = absl::enable_if_t<std::is_void<DummyT>::value>>
  void SetValue() {
    ActiveState active = AcquireActive();
    if (active.future_api == nullptr) {
      return;
    }
    active.future_api->Complete(*active.handle, NoError());
  }

  void SetError(const util::Status& status) {
    SIMPLE_HARD_ASSERT(
        !status.ok(),
        "To fulfill a promise with 'ok' status, use Promise::SetValue.");
    ActiveState active = AcquireActive();
    if (active.future_api == nullptr) {
      return;
    }
    active.future_api->Complete(*active.handle, status.code(),
                                status.error_message().c_str());
  }

  Future<ResultT> future() {
    ActiveState active = AcquireActive();
    if (active.future_api == nullptr) {
      return Future<ResultT>{};
    }
    return Future<ResultT>{active.future_api, active.handle->get()};
  }

 private:
  struct ActiveState {
    ReferenceCountedFutureImpl* future_api = nullptr;
    std::shared_ptr<SafeFutureHandle<ResultT>> handle;
  };

  struct State {
    State(CleanupNotifier* cleanup_notifier,
          ReferenceCountedFutureImpl* api,
          int identifier)
        : cleanup(NOT_NULL(cleanup_notifier)),
          future_api(NOT_NULL(api)),
          handle(std::make_shared<SafeFutureHandle<ResultT>>(
              future_api->SafeAlloc<ResultT>(identifier))) {
      cleanup->RegisterObject(this, &State::OnCleanup);
    }

    ~State() {
      std::shared_ptr<SafeFutureHandle<ResultT>> handle_to_release;
      CleanupNotifier* cleanup_to_unregister = nullptr;
      {
        std::lock_guard<std::mutex> lock(mutex);
        cleanup_to_unregister = cleanup;
        cleanup = nullptr;
        future_api = nullptr;
        handle_to_release = std::move(handle);
      }
      if (cleanup_to_unregister != nullptr) {
        cleanup_to_unregister->UnregisterObject(this);
      }
    }

    State(const State&) = delete;
    State& operator=(const State&) = delete;

    ActiveState Acquire() {
      std::lock_guard<std::mutex> lock(mutex);
      if (cleanup == nullptr) {
        return {};
      }
      return ActiveState{future_api, handle};
    }

    // Note: `CleanupFn` is not used because `Promise` is a header-only class,
    // to avoid a circular dependency between headers.
    static void OnCleanup(void* raw_this) {
      auto* self = static_cast<State*>(raw_this);
      std::shared_ptr<SafeFutureHandle<ResultT>> handle_to_release;
      {
        std::lock_guard<std::mutex> lock(self->mutex);
        self->cleanup = nullptr;
        self->future_api = nullptr;
        handle_to_release = std::move(self->handle);
      }
    }

    // Leaf lock guarding `cleanup`, `future_api`, and `handle`. Do not acquire
    // `CleanupNotifier::mutex_` or `ReferenceCountedFutureImpl::mutex_` (or
    // destroy `handle`) while holding `mutex`, so lock ordering stays strictly
    // acyclic (`CleanupNotifier::mutex_` -> `State::mutex`).
    std::mutex mutex;
    CleanupNotifier* cleanup = nullptr;
    ReferenceCountedFutureImpl* future_api = nullptr;
    std::shared_ptr<SafeFutureHandle<ResultT>> handle;
  };

  Promise() = default;

  ActiveState AcquireActive() {
    if (!state_) {
      return {};
    }
    return state_->Acquire();
  }

  int NoError() const { return static_cast<int>(Error::kErrorOk); }

  std::shared_ptr<State> state_;
};

}  // namespace firestore
}  // namespace firebase

#endif  // FIREBASE_FIRESTORE_SRC_MAIN_PROMISE_MAIN_H_
