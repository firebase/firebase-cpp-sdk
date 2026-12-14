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

#include "app/src/reference_counted_future_impl.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "app/src/assert.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/intrusive_list.h"
#include "app/src/log.h"
#include "app/src/no_destructor.h"

// Set this to 1 to enable verbose logging in this module.
#if !defined(FIREBASE_FUTURE_TRACE_ENABLE)
#define FIREBASE_FUTURE_TRACE_ENABLE 0
#endif  // !defined(FIREBASE_FUTURE_TRACE_ENABLE)

#if FIREBASE_FUTURE_TRACE_ENABLE
#define FIREBASE_FUTURE_TRACE(...) LogDebug(__VA_ARGS__)
#else
#define FIREBASE_FUTURE_TRACE(...)
#endif  // FIREBASE_FUTURE_TRACE_ENABLE

namespace firebase {

// See warning at the top of FutureBase's declaration for details.
static_assert(sizeof(FutureBase) == sizeof(Future<int>),
              "Future should not introduce virtual functions or data members.");
static_assert(sizeof(std::atomic<detail::FutureApiInterface*>) ==
                  sizeof(detail::FutureApiInterface*),
              "FutureHandle::api_ must match raw pointer size.");
static_assert(alignof(std::atomic<detail::FutureApiInterface*>) ==
                  alignof(detail::FutureApiInterface*),
              "FutureHandle::api_ must match raw pointer alignment.");

typedef void DataDeleteFn(void* data_to_delete);
typedef std::pair<FutureHandleId, FutureBackingData*> BackingPair;

const FutureHandle& ReferenceCountedFutureImpl::InvalidHandle() {
  static const NoDestructor<FutureHandle> invalid_handle(kInvalidFutureHandle);
  return *invalid_handle;
}

namespace {

constexpr size_t kLifecycleStripeCount = 64;

struct alignas(64) FutureHandleLifecycleStripe {
  std::mutex mutex;
  std::condition_variable cv;
};

struct alignas(64) FutureBaseLifecycleStripe {
  std::mutex mutex;
  std::condition_variable cv;
  // Set of FutureBase* currently being invalidated in
  // ~ReferenceCountedFutureImpl(). Prevents concurrent ~FutureBase() from
  // freeing target->mutex_ while ~ReferenceCountedFutureImpl() acquires it.
  std::unordered_set<FutureBase*> cleaning_futures;
};

inline size_t LifecycleStripeIndex(const detail::FutureApiInterface* api) {
  uintptr_t v = reinterpret_cast<uintptr_t>(api) >> 4;
  v ^= v >> 16;
  return static_cast<size_t>(v & (kLifecycleStripeCount - 1));
}

FutureHandleLifecycleStripe& GetFutureHandleLifecycleStripe(
    const detail::FutureApiInterface* api) {
  static NoDestructor<
      std::array<FutureHandleLifecycleStripe, kLifecycleStripeCount>>
      stripes;
  return (*stripes)[LifecycleStripeIndex(api)];
}

FutureBaseLifecycleStripe& GetFutureBaseLifecycleStripe(
    const detail::FutureApiInterface* api) {
  static NoDestructor<
      std::array<FutureBaseLifecycleStripe, kLifecycleStripeCount>>
      stripes;
  return (*stripes)[LifecycleStripeIndex(api)];
}

struct CallbackThreadFrame {
  const ReferenceCountedFutureImpl* api;
  CallbackThreadFrame* prev;
};

// Trivial raw pointer: emits zero __cxa_thread_atexit symbols.
thread_local CallbackThreadFrame* g_active_callback_frame = nullptr;

bool IsOnCallbackThread(const ReferenceCountedFutureImpl* api) {
  for (CallbackThreadFrame* f = g_active_callback_frame; f != nullptr;
       f = f->prev) {
    if (f->api == api) {
      return true;
    }
  }
  return false;
}

struct DetachedFuturePayload {
  void* data = nullptr;
  DataDeleteFn* delete_fn = nullptr;

  DetachedFuturePayload(void* payload_data, DataDeleteFn* payload_delete_fn)
      : data(payload_data), delete_fn(payload_delete_fn) {}

  ~DetachedFuturePayload() {
    if (delete_fn != nullptr) {
      delete_fn(data);
    }
  }

  DetachedFuturePayload(const DetachedFuturePayload&) = delete;
  DetachedFuturePayload& operator=(const DetachedFuturePayload&) = delete;

  DetachedFuturePayload(DetachedFuturePayload&& other) noexcept
      : data(other.data), delete_fn(other.delete_fn) {
    other.data = nullptr;
    other.delete_fn = nullptr;
  }

  DetachedFuturePayload& operator=(DetachedFuturePayload&& other) noexcept {
    if (this != &other) {
      if (delete_fn != nullptr) {
        delete_fn(data);
      }
      data = other.data;
      delete_fn = other.delete_fn;
      other.data = nullptr;
      other.delete_fn = nullptr;
    }
    return *this;
  }
};

// This class manages proxies to a Future.
// Every method holds `mutex_` strictly to mutate or snapshot FutureHandleIds,
// never copying FutureHandle or invoking ReferenceCountedFutureImpl under
// `mutex_` so `mutex_` remains a strict leaf lock.
class FutureProxyManager {
 public:
  FutureProxyManager() = default;
  ~FutureProxyManager() = default;

  void RegisterClient(FutureHandleId client_id) {
    MutexLock lock(mutex_);
    clients_.push_back(client_id);
  }

  struct UnregisterData {
    UnregisterData(FutureHandleId subject_id_in, FutureHandleId client_id_in)
        : subject_id(subject_id_in), client_id(client_id_in) {}
    FutureHandleId subject_id;
    FutureHandleId client_id;
  };

  // Sentinel context_data_delete_fn identifying internal proxy client metadata.
  static void UnregisterCallback(void* data) {
    delete static_cast<UnregisterData*>(data);
  }

  bool UnregisterClient(FutureHandleId client_id) {
    MutexLock lock(mutex_);
    for (FutureHandleId& id : clients_) {
      if (id == client_id) {
        id = kInvalidFutureHandle;
        return true;
      }
    }
    return false;
  }

  std::vector<FutureHandleId> SnapshotClientIds() const {
    MutexLock lock(mutex_);
    return clients_;
  }

  std::vector<FutureHandleId> TakeClientIds() {
    MutexLock lock(mutex_);
    std::vector<FutureHandleId> ids;
    ids.swap(clients_);
    return ids;
  }

 private:
  std::vector<FutureHandleId> clients_;
  // Leaf mutex protecting clients_.
  mutable Mutex mutex_;
};

struct CompletionCallbackData {
  // Pointers to the next and previous nodes in the list.
  intrusive_list_node node;

  // The function to call once the future is marked completed.
  FutureBase::CompletionCallback completion_callback;

  // The data to pass into `completion_callback`.
  void* callback_user_data;

  // If set, this function will be called to delete callback_user_data after the
  // callback runs or the Future is destroyed.
  void (*callback_user_data_delete_fn)(void*);

  CompletionCallbackData(FutureBase::CompletionCallback callback,
                         void* user_data, void (*user_data_delete_fn)(void*))
      : completion_callback(callback),
        callback_user_data(user_data),
        callback_user_data_delete_fn(user_data_delete_fn) {}
};

using intrusive_list_iterator =
    intrusive_list<CompletionCallbackData>::iterator;

}  // anonymous namespace

struct ReferenceCountedFutureImpl::DetachedFuturePayloads {
  std::vector<DetachedFuturePayload> entries;
};

struct FutureBackingData {
  // Create with type-specific data.
  explicit FutureBackingData(void* data, DataDeleteFn* delete_data_fn)
      : status(kFutureStatusPending),
        error(0),
        reference_count(0),
        data(data),
        data_delete_fn(delete_data_fn),
        context_data(nullptr),
        context_data_delete_fn(nullptr),
        completion_single_callback(nullptr),
        completion_multiple_callbacks(&CompletionCallbackData::node),
        proxy(nullptr) {}

  // Call the type-specific destructor on any remaining data, context data,
  // completion callbacks, and proxy.
  ~FutureBackingData();

  // Clear out any existing callback functions,
  // and deallocate the memory associated with them.
  void ClearExistingCallbacks();

  // Remove the specified callback from the list of callbacks,
  // and deallocate the memory associated with it.
  intrusive_list_iterator ClearCallbackData(intrusive_list_iterator it);

  // Add a new callback to the list of callbacks.
  void AddCallbackData(CompletionCallbackData* callback);

  // Deallocate the memory associated with a single callback and nullify its
  // pointer, and decrement the reference count.
  void ClearSingleCallbackData(CompletionCallbackData** field_to_clear);

  // Status of the asynchronous call.
  FutureStatus status;

  // Error reported upon call completion.
  int error;

  // Error string reported upon call completion.
  std::string error_msg;

  // Number of outstanding futures referencing this asynchronous call.
  // When this count reaches zero, this class is removed from the `backings_`
  // map and deleted.
  uint32_t reference_count;

  // The call-specific result that is returned in Future<T>,
  // or nullptr if return value is Future<void>.
  void* data;

  // A function that deletes data by calling its destructor.
  DataDeleteFn* data_delete_fn;

  // Temporary context data used to produce the result returned in Future<T>.
  // E.g., if the result of Future<T> depends on the results of multiple async
  // operations, context_data may be used to store objects that must exist for
  // the lifetime of the Future.
  void* context_data;

  // A function that deletes the context_data.
  DataDeleteFn* context_data_delete_fn;

  // A single function to call when the future completes.
  // Dynamically allocated with 'new'.
  CompletionCallbackData* completion_single_callback;

  // A list of functions to call when the future completes.
  // Note that the elements of this list are themselves dynamically allocated
  // using 'new', and must be deleted when removing them from the list.
  // (We can't use a list of pointers here, because intrusive_list requires
  // that the list element type must contain an instrusive_list_node.)
  intrusive_list<CompletionCallbackData> completion_multiple_callbacks;

  FutureProxyManager* proxy;
};

FutureBackingData::~FutureBackingData() {
  ClearExistingCallbacks();
  if (data != nullptr) {
    FIREBASE_ASSERT(data_delete_fn != nullptr);
    data_delete_fn(data);
    data = nullptr;
  }

  if (context_data != nullptr) {
    FIREBASE_ASSERT(context_data_delete_fn != nullptr);
    context_data_delete_fn(context_data);
    context_data = nullptr;
  }

  if (proxy != nullptr) {
    delete proxy;
    proxy = nullptr;
  }
}

void FutureBackingData::ClearExistingCallbacks() {
  // Clear out any existing callbacks.
  ClearSingleCallbackData(&completion_single_callback);
  auto it = completion_multiple_callbacks.begin();
  while (it != completion_multiple_callbacks.end()) {
    it = ClearCallbackData(it);
  }
}

intrusive_list_iterator FutureBackingData::ClearCallbackData(
    intrusive_list_iterator it) {
  CompletionCallbackData* cb = &*it;
  it = completion_multiple_callbacks.erase(it);
  ClearSingleCallbackData(&cb);
  return it;
}

void FutureBackingData::AddCallbackData(CompletionCallbackData* callback) {
  if (callback == nullptr) {
    return;
  }
  reference_count++;
  completion_multiple_callbacks.push_back(*callback);
}

void FutureBackingData::ClearSingleCallbackData(
    CompletionCallbackData** field_to_clear) {
  if (*field_to_clear == nullptr) {
    return;
  }
  if ((*field_to_clear)->callback_user_data_delete_fn != nullptr) {
    (*field_to_clear)
        ->callback_user_data_delete_fn((*field_to_clear)->callback_user_data);
  }
  delete *field_to_clear;
  *field_to_clear = nullptr;
  reference_count--;
}

namespace {

// Extracts user-owned payloads and un-invoked callback deleters from `backing`
// into `*out_entries` so they can be destroyed outside all SDK locks. Internal
// proxy client metadata is returned via `out_unregister_data` when non-null.
void DetachBackingPayloads(
    FutureBackingData* backing, std::vector<DetachedFuturePayload>* out_entries,
    FutureProxyManager::UnregisterData** out_unregister_data) {
  if (backing->completion_single_callback != nullptr) {
    CompletionCallbackData* cb = backing->completion_single_callback;
    backing->completion_single_callback = nullptr;
    if (cb->callback_user_data_delete_fn != nullptr) {
      out_entries->emplace_back(cb->callback_user_data,
                                cb->callback_user_data_delete_fn);
    }
    delete cb;
  }

  auto it = backing->completion_multiple_callbacks.begin();
  while (it != backing->completion_multiple_callbacks.end()) {
    CompletionCallbackData* cb = &*it;
    it = backing->completion_multiple_callbacks.erase(it);
    if (cb->callback_user_data_delete_fn != nullptr) {
      out_entries->emplace_back(cb->callback_user_data,
                                cb->callback_user_data_delete_fn);
    }
    delete cb;
  }

  if (backing->data != nullptr) {
    FIREBASE_ASSERT(backing->data_delete_fn != nullptr);
    out_entries->emplace_back(backing->data, backing->data_delete_fn);
    backing->data = nullptr;
    backing->data_delete_fn = nullptr;
  }

  if (backing->context_data != nullptr) {
    FIREBASE_ASSERT(backing->context_data_delete_fn != nullptr);
    if (backing->context_data_delete_fn ==
        FutureProxyManager::UnregisterCallback) {
      auto* udata = static_cast<FutureProxyManager::UnregisterData*>(
          backing->context_data);
      backing->context_data = nullptr;
      backing->context_data_delete_fn = nullptr;
      if (out_unregister_data != nullptr) {
        *out_unregister_data = udata;
      } else {
        delete udata;
      }
    } else {
      out_entries->emplace_back(backing->context_data,
                                backing->context_data_delete_fn);
      backing->context_data = nullptr;
      backing->context_data_delete_fn = nullptr;
    }
  }
}

void CallStdFunction(const FutureBase& future, void* function_void) {
  if (function_void != nullptr) {
    auto* function = reinterpret_cast<std::function<void(const FutureBase&)>*>(
        function_void);
    if (*function) {
      (*function)(future);
    }
  }
}

void DeleteStdFunction(void* function_void) {
  if (function_void != nullptr) {
    auto* function = reinterpret_cast<std::function<void(const FutureBase&)>*>(
        function_void);
    delete function;
  }
}

class CompletionMatcher {
 private:
  CompletionCallbackData match_;

 public:
  CompletionMatcher(FutureBase::CompletionCallback callback, void* user_data,
                    void (*user_data_delete_fn)(void*))
      : match_(callback, user_data, user_data_delete_fn) {}
  bool operator()(const CompletionCallbackData& data) const {
    return data.completion_callback == match_.completion_callback &&
           data.callback_user_data == match_.callback_user_data &&
           data.callback_user_data_delete_fn ==
               match_.callback_user_data_delete_fn;
  }
};

}  // anonymous namespace

namespace detail {

// Non-inline implementation of FutureApiInterface's virtual destructor
// to prevent its vtable being emitted in each translation unit.
FutureApiInterface::~FutureApiInterface() {}

}  // namespace detail

const char ReferenceCountedFutureImpl::kErrorMessageFutureIsNoLongerValid[] =
    "Invalid Future";

LastResultFuture::LastResultFuture(ReferenceCountedFutureImpl* api,
                                   FutureHandleId id, bool adopt_reference)
    : FutureBase() {
  (void)adopt_reference;
  ReferenceCountedFutureImpl::AdoptFutureBaseInto(this, api, id);
}

ReferenceCountedFutureImpl::~ReferenceCountedFutureImpl() {
  // Phase 1: Callback-thread assertion and pre-invalidation callback drain.
  FIREBASE_ASSERT_MESSAGE(
      !IsOnCallbackThread(this),
      "ReferenceCountedFutureImpl cannot be destroyed on its own completion "
      "callback thread");

  auto& base_stripe = GetFutureBaseLifecycleStripe(this);
  {
    std::unique_lock<std::mutex> base_lock(base_stripe.mutex);
    base_stripe.cv.wait(base_lock,
                        [this]() { return running_callback_count_ == 0; });
  }

  // Phase 2: Release last_results_ outside mutex_ and notify cleanup_
  // subscribers (used by FutureManager re-entrancy tracking).
  {
    std::vector<FutureHandleId> ids_to_release;
    {
      MutexLock lock(mutex_);
      ids_to_release.reserve(last_results_.size());
      for (FutureHandleId& id : last_results_) {
        if (id != kInvalidFutureHandle) {
          ids_to_release.push_back(id);
          id = kInvalidFutureHandle;
        }
      }
    }
    DetachedFuturePayloads last_result_payloads;
    for (FutureHandleId id : ids_to_release) {
      ReleaseFutureDetached(id, &last_result_payloads);
    }
  }
  cleanup_.CleanupAll();

  // Phase 3: Invalidate and drain all external FutureBase instances.
  {
    std::unique_lock<std::mutex> base_lock(base_stripe.mutex);
    base_stripe.cv.wait(base_lock,
                        [this]() { return running_callback_count_ == 0; });
    futures_cleaned_up_ = true;
    while (!active_futures_.empty()) {
      auto it = active_futures_.begin();
      FutureBase* target = *it;
      active_futures_.erase(it);
      base_stripe.cleaning_futures.insert(target);
      base_lock.unlock();

      {
        MutexLock target_lock(target->mutex_);
        target->api_ = nullptr;
        target->handle_ = FutureHandle(kInvalidFutureHandle);
        std::lock_guard<std::mutex> finish_lock(base_stripe.mutex);
        base_stripe.cleaning_futures.erase(target);
      }
      base_stripe.cv.notify_all();

      base_lock.lock();
    }
    base_stripe.cv.wait(base_lock, [this]() {
      return in_flight_future_ops_ == 0 && running_callback_count_ == 0;
    });
  }

  // Phase 4: Invalidate and drain all FutureHandle instances.
  auto& handle_stripe = GetFutureHandleLifecycleStripe(this);
  {
    std::unique_lock<std::mutex> handle_lock(handle_stripe.mutex);
    handles_cleaned_up_ = true;
    for (FutureHandle* handle : active_handles_) {
      handle->api_.store(nullptr, std::memory_order_release);
    }
    active_handles_.clear();
    handle_stripe.cv.wait(handle_lock,
                          [this]() { return in_flight_handle_ops_ == 0; });
  }

  // Phase 5: Final callback drain and exclusive destruction of remaining
  // backings_.
  {
    std::unique_lock<std::mutex> base_lock(base_stripe.mutex);
    base_stripe.cv.wait(base_lock,
                        [this]() { return running_callback_count_ == 0; });
  }

  DetachedFuturePayloads remaining_payloads;
  while (!backings_.empty()) {
    auto it = backings_.begin();
    LogWarning(
        "Future with handle %d still exists though its backing API"
        " 0x%X is being deleted. Please call Future::Release() before"
        " deleting the backing API.",
        static_cast<int>(it->first),
        static_cast<int>(reinterpret_cast<uintptr_t>(this)));

    FutureBackingData* backing = it->second;
    backings_.erase(it);
    DetachBackingPayloads(backing, &remaining_payloads.entries,
                          /*out_unregister_data=*/nullptr);
    delete backing->proxy;
    backing->proxy = nullptr;
    delete backing;
  }
}

void ReferenceCountedFutureImpl::AttachFutureHandle(
    FutureHandle* target, FutureHandleId id,
    detail::FutureApiInterface* raw_api, const FutureHandle* source) {
  if (raw_api == nullptr) {
    return;
  }
  // Hash raw_api and acquire stripe.mutex BEFORE downcasting raw_api so
  // concurrent teardown (Phase 4) cannot destroy raw_api's vptr before we
  // re-verify `source->api_` under the stripe lock.
  auto& stripe = GetFutureHandleLifecycleStripe(raw_api);
  ReferenceCountedFutureImpl* impl = nullptr;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (source != nullptr &&
        source->api_.load(std::memory_order_relaxed) != raw_api) {
      return;
    }
    impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
    if (impl->handles_cleaned_up_) {
      return;
    }
    ++impl->in_flight_handle_ops_;
  }

  impl->ReferenceFutureById(id);

  bool rolled_back = false;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (!impl->handles_cleaned_up_) {
      target->api_.store(impl, std::memory_order_release);
      impl->active_handles_.insert(target);
      --impl->in_flight_handle_ops_;
    } else {
      rolled_back = true;
    }
  }

  if (rolled_back) {
    DetachedFuturePayloads payloads;
    impl->ReleaseFutureDetached(id, &payloads);
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(stripe.mutex);
      --impl->in_flight_handle_ops_;
      notify = (impl->in_flight_handle_ops_ == 0 && impl->handles_cleaned_up_);
    }
    if (notify) {
      stripe.cv.notify_all();
    }
  }
}

FutureHandle ReferenceCountedFutureImpl::AdoptFutureHandle(FutureHandleId id) {
  FutureHandle handle(id);
  auto& stripe = GetFutureHandleLifecycleStripe(this);
  bool rolled_back = false;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (!handles_cleaned_up_) {
      handle.api_.store(this, std::memory_order_release);
      active_handles_.insert(&handle);
    } else {
      rolled_back = true;
    }
  }
  if (rolled_back) {
    DetachedFuturePayloads payloads;
    ReleaseFutureDetached(id, &payloads);
  }
  return handle;
}

void ReferenceCountedFutureImpl::AdoptFutureBaseInto(
    FutureBase* target, ReferenceCountedFutureImpl* impl, FutureHandleId id) {
  if (impl == nullptr || id == kInvalidFutureHandle) {
    return;
  }
  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  bool rolled_back = false;
  {
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    if (!impl->futures_cleaned_up_) {
      target->api_ = impl;
      target->handle_ = FutureHandle(id);
      impl->active_futures_.insert(target);
      --impl->in_flight_future_ops_;
    } else {
      rolled_back = true;
    }
  }

  if (rolled_back) {
    DetachedFuturePayloads payloads;
    impl->ReleaseFutureDetached(id, &payloads);
    bool notify = false;
    {
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      --impl->in_flight_future_ops_;
      notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
    }
    if (notify) {
      stripe.cv.notify_all();
    }
  }
}

FutureHandle ReferenceCountedFutureImpl::AllocInternal(
    int fn_idx, void* data, void (*delete_data_fn)(void* data_to_delete)) {
  // Backings get deleted in ReleaseFutureCommon() and
  // ~ReferenceCountedFutureImpl().
  FutureBackingData* backing = new FutureBackingData(data, delete_data_fn);

  FutureHandleId id = kInvalidFutureHandle;
  FutureHandleId old_last_result_id = kInvalidFutureHandle;
  {
    // Allocate a unique handle and insert the new backing into the map.
    // Note that it's theoretically possible to have a handle collision if we
    // allocate four billion more handles before releasing one. We ignore this
    // possibility.
    MutexLock lock(mutex_);
    id = AllocHandleId();
    FIREBASE_FUTURE_TRACE("API: Allocated handle id %d", id);
    // Reserve +1 reference for the returned FutureHandle.
    backing->reference_count = 1;
    backings_.insert(BackingPair(id, backing));

    // Update the most recent Future handle ID for this function.
    if (0 <= fn_idx && fn_idx < static_cast<int>(last_results_.size())) {
      FIREBASE_FUTURE_TRACE("API: Future handle %d (fn %d)", id, fn_idx);
      old_last_result_id = last_results_[fn_idx];
      last_results_[fn_idx] = id;
      ++backing->reference_count;
    }
  }

  DetachedFuturePayloads old_payloads;
  if (old_last_result_id != kInvalidFutureHandle) {
    ReleaseFutureDetached(old_last_result_id, &old_payloads);
  }

  FIREBASE_FUTURE_TRACE("API: Alloc complete.");
  FutureHandle result = AdoptFutureHandle(id);
  // `old_payloads` destructs after `AdoptFutureHandle` no longer touches
  // `this`.
  return result;
}

void* ReferenceCountedFutureImpl::BackingData(FutureBackingData* backing) {
  return backing->data;
}

void ReferenceCountedFutureImpl::SetBackingError(FutureBackingData* backing,
                                                 int error,
                                                 const char* error_msg) {
  // This function is in the cpp instead of the header because
  // FutureBackingData is only declared in the cpp.
  backing->error = error;
  backing->error_msg = error_msg == nullptr ? "" : error_msg;
}

void ReferenceCountedFutureImpl::CompleteHandle(const FutureHandle& handle) {
  FutureBackingData* backing = BackingFromHandle(handle.id());
  // Ensure this Future is valid.
  FIREBASE_ASSERT(backing != nullptr);

  // Ensure we are only setting the status to complete once.
  FIREBASE_ASSERT(backing->status != kFutureStatusComplete);

  // Mark backing as complete.
  backing->status = kFutureStatusComplete;
}

bool ReferenceCountedFutureImpl::ReleaseMutexAndRunCallbacksDeferredDelete(
    const FutureHandle& handle, bool complete_proxies) {
  FutureBackingData* backing = BackingFromHandle(handle.id());
  FIREBASE_ASSERT(backing != nullptr);

  std::vector<FutureHandleId> proxy_client_ids;
  if (complete_proxies && backing->proxy != nullptr) {
    proxy_client_ids = backing->proxy->SnapshotClientIds();
  }
  const int backing_error = backing->error;
  const std::string backing_error_msg = backing->error_msg;

  const bool has_callbacks = backing->completion_single_callback != nullptr ||
                             !backing->completion_multiple_callbacks.empty();
  if (!has_callbacks && proxy_client_ids.empty()) {
    mutex_.Release();
    return false;
  }

  const FutureHandleId handle_id = handle.id();
  auto& stripe = GetFutureBaseLifecycleStripe(this);
  bool teardown_started = false;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (futures_cleaned_up_) {
      teardown_started = true;
    } else {
      ++running_callback_count_;
    }
  }
  if (teardown_started) {
    mutex_.Release();
    return false;
  }
  // Pin backing while mutex_ is released to construct FutureBase or complete
  // proxied clients.
  ++backing->reference_count;
  mutex_.Release();

  {
    CallbackThreadFrame frame{this, g_active_callback_frame};
    g_active_callback_frame = &frame;

    // Complete proxied clients outside mutex_ and FutureProxyManager::mutex_
    // using detached handles.
    for (FutureHandleId client_id : proxy_client_ids) {
      if (client_id != kInvalidFutureHandle) {
        CompleteInternal<void>(FutureHandle(client_id), backing_error,
                               backing_error_msg.c_str());
      }
    }

    if (has_callbacks) {
      // Construct and release FutureBase strictly outside mutex_ while
      // running_callback_count_ >= 1 keeps `this` alive.
      FutureBase future_base(this, handle);
      {
        DetachedFuturePayloads pin_payloads;
        ReleaseFutureDetached(handle_id, &pin_payloads);
      }

      while (true) {
        CompletionCallbackData* data = nullptr;
        {
          MutexLock lock(mutex_);
          FutureBackingData* current = BackingFromHandle(handle_id);
          if (current == nullptr) {
            break;
          }
          if (current->completion_single_callback != nullptr) {
            data = current->completion_single_callback;
            current->completion_single_callback = nullptr;
          } else if (!current->completion_multiple_callbacks.empty()) {
            data = &current->completion_multiple_callbacks.front();
            current->completion_multiple_callbacks.pop_front();
          } else {
            break;
          }
        }

        // Run callback, user_data deleter, and delete data strictly outside
        // mutex_.
        if (data->completion_callback != nullptr) {
          data->completion_callback(future_base, data->callback_user_data);
        }
        if (data->callback_user_data_delete_fn != nullptr) {
          data->callback_user_data_delete_fn(data->callback_user_data);
        }
        delete data;

        // Release the callback's +1 backing reference outside mutex_.
        DetachedFuturePayloads cb_payloads;
        ReleaseFutureDetached(handle_id, &cb_payloads);
      }

      // Release future_base BEFORE decrementing running_callback_count_.
      future_base.Release();
    } else {
      DetachedFuturePayloads pin_payloads;
      ReleaseFutureDetached(handle_id, &pin_payloads);
    }

    g_active_callback_frame = frame.prev;
  }

  // Acquire ONLY stripe.mutex (never `this->mutex_`) to decrement
  // running_callback_count_ and atomically claim orphan self-deletion at most
  // once. After unlocking stripe.mutex, never touch `this` unless
  // `should_delete` is true because a waiting ~ReferenceCountedFutureImpl()
  // may immediately wake and destroy `this`.
  bool should_delete = false;
  bool notify_waiters = false;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    FIREBASE_ASSERT(running_callback_count_ > 0);
    --running_callback_count_;
    if (running_callback_count_ == 0) {
      if (is_orphaned_) {
        is_orphaned_ = false;
        should_delete = true;
      } else {
        notify_waiters = true;
      }
    }
  }

  if (notify_waiters) {
    // Safe even if ~ReferenceCountedFutureImpl() wakes and frees `this`
    // immediately after stripe.mutex unlocks: `stripe` lives in NoDestructor.
    stripe.cv.notify_all();
  }
  return should_delete;
}

void ReferenceCountedFutureImpl::ReleaseMutexAndRunCallbacks(
    const FutureHandle& handle) {
  if (ReleaseMutexAndRunCallbacksDeferredDelete(handle,
                                                /*complete_proxies=*/true)) {
    delete this;
  }
}

void ReferenceCountedFutureImpl::RegisterFutureForCleanup(FutureBase* future) {
  if (future == nullptr) {
    return;
  }
  auto& stripe = GetFutureBaseLifecycleStripe(this);
  std::lock_guard<std::mutex> lock(stripe.mutex);
  if (!futures_cleaned_up_) {
    active_futures_.insert(future);
  }
}

void ReferenceCountedFutureImpl::UnregisterFutureForCleanup(
    FutureBase* future) {
  if (future == nullptr) {
    return;
  }
  auto& stripe = GetFutureBaseLifecycleStripe(this);
  std::lock_guard<std::mutex> lock(stripe.mutex);
  active_futures_.erase(future);
}

void ReferenceCountedFutureImpl::ReferenceFutureById(FutureHandleId id) {
  MutexLock lock(mutex_);
  FutureBackingData* backing = BackingFromHandle(id);
  if (backing != nullptr) {
    backing->reference_count++;
    FIREBASE_FUTURE_TRACE("API: Reference handle %d, ref count %d", id,
                          backing->reference_count);
  }
}

void ReferenceCountedFutureImpl::ReferenceFuture(const FutureHandle& handle) {
  ReferenceFutureById(handle.id());
}

void ReferenceCountedFutureImpl::ReleaseFutureCommon(
    FutureHandleId id, bool force_release,
    DetachedFuturePayloads* out_payloads) {
  FutureHandleId subject_to_release = kInvalidFutureHandle;
  std::vector<FutureHandleId> proxy_clients_to_force_release;
  {
    MutexLock lock(mutex_);
    FIREBASE_FUTURE_TRACE("API: Release future %d", static_cast<int>(id));

    auto it = backings_.find(id);
    if (it == backings_.end()) {
      return;
    }

    FutureBackingData* backing = it->second;
    if (force_release) {
      backing->reference_count = 1;
    }
    FIREBASE_ASSERT(backing->reference_count > 0);
    backing->reference_count--;

    FIREBASE_FUTURE_TRACE("API: Release handle %d, ref count %d", id,
                          backing->reference_count);

    if (backing->reference_count == 0) {
      backings_.erase(it);
      FutureProxyManager::UnregisterData* udata = nullptr;
      DetachBackingPayloads(backing, &out_payloads->entries, &udata);

      FutureProxyManager* extracted_proxy = backing->proxy;
      backing->proxy = nullptr;
      if (extracted_proxy != nullptr) {
        proxy_clients_to_force_release = extracted_proxy->TakeClientIds();
        delete extracted_proxy;
      }

      delete backing;

      if (udata != nullptr) {
        FutureBackingData* subject_backing =
            BackingFromHandle(udata->subject_id);
        if (subject_backing != nullptr && subject_backing->proxy != nullptr &&
            subject_backing->proxy->UnregisterClient(udata->client_id)) {
          subject_to_release = udata->subject_id;
        }
        delete udata;
      }
    }
  }

  if (subject_to_release != kInvalidFutureHandle) {
    ReleaseFutureDetached(subject_to_release, out_payloads);
  }
  for (FutureHandleId client_id : proxy_clients_to_force_release) {
    if (client_id != kInvalidFutureHandle) {
      ForceReleaseFutureDetached(client_id, out_payloads);
    }
  }
}

void ReferenceCountedFutureImpl::ReleaseFutureDetached(
    FutureHandleId id, DetachedFuturePayloads* out_payloads) {
  ReleaseFutureCommon(id, /*force_release=*/false, out_payloads);
}

void ReferenceCountedFutureImpl::ForceReleaseFutureDetached(
    FutureHandleId id, DetachedFuturePayloads* out_payloads) {
  ReleaseFutureCommon(id, /*force_release=*/true, out_payloads);
}

void ReferenceCountedFutureImpl::ReleaseFuture(const FutureHandle& handle) {
  DetachedFuturePayloads payloads;
  ReleaseFutureDetached(handle.id(), &payloads);
}

void ReferenceCountedFutureImpl::ForceReleaseFuture(
    const FutureHandle& handle) {
  DetachedFuturePayloads payloads;
  ForceReleaseFutureDetached(handle.id(), &payloads);
  FIREBASE_FUTURE_TRACE("API: ForceReleaseFuture handle %d", handle.id());
}

FutureStatus ReferenceCountedFutureImpl::GetFutureStatus(
    const FutureHandle& handle) const {
  MutexLock lock(mutex_);
  const FutureBackingData* backing = BackingFromHandle(handle.id());
  return backing == nullptr ? kFutureStatusInvalid : backing->status;
}

int ReferenceCountedFutureImpl::GetFutureError(
    const FutureHandle& handle) const {
  MutexLock lock(mutex_);
  const FutureBackingData* backing = BackingFromHandle(handle.id());
  return backing == nullptr ? kErrorFutureIsNoLongerValid : backing->error;
}

const char* ReferenceCountedFutureImpl::GetFutureErrorMessage(
    const FutureHandle& handle) const {
  MutexLock lock(mutex_);
  const FutureBackingData* backing = BackingFromHandle(handle.id());
  return backing == nullptr ? kErrorMessageFutureIsNoLongerValid
                            : backing->error_msg.c_str();
}

const void* ReferenceCountedFutureImpl::GetFutureResult(
    const FutureHandle& handle) const {
  MutexLock lock(mutex_);
  const FutureBackingData* backing = BackingFromHandle(handle.id());
  return backing == nullptr || backing->status != kFutureStatusComplete
             ? nullptr
             : backing->data;
}

FutureBackingData* ReferenceCountedFutureImpl::BackingFromHandle(
    FutureHandleId id) {
  MutexLock lock(mutex_);
  auto it = backings_.find(id);
  return it == backings_.end() ? nullptr : it->second;
}

detail::CompletionCallbackHandle
ReferenceCountedFutureImpl::AddCompletionCallbackDeferredDelete(
    FutureHandleId handle_id, FutureBase::CompletionCallback callback,
    void* user_data, void (*user_data_delete_fn_ptr)(void*),
    bool single_completion, bool* out_should_delete_api,
    DetachedFuturePayloads* out_replaced_payloads) {
  *out_should_delete_api = false;
  CompletionCallbackData* callback_data =
      new CompletionCallbackData(callback, user_data, user_data_delete_fn_ptr);

  // Acquire mutex_ directly so ReleaseMutexAndRunCallbacksDeferredDelete can
  // release it before invoking callbacks if the future is already complete.
  mutex_.Acquire();

  FutureBackingData* backing = BackingFromHandle(handle_id);
  if (backing == nullptr) {
    mutex_.Release();
    if (callback_data->callback_user_data_delete_fn != nullptr) {
      out_replaced_payloads->entries.emplace_back(
          callback_data->callback_user_data,
          callback_data->callback_user_data_delete_fn);
    }
    delete callback_data;
    return detail::CompletionCallbackHandle();
  }

  if (single_completion) {
    if (backing->completion_single_callback != nullptr) {
      CompletionCallbackData* old = backing->completion_single_callback;
      backing->completion_single_callback = nullptr;
      FIREBASE_ASSERT(backing->reference_count > 0);
      backing->reference_count--;
      if (old->callback_user_data_delete_fn != nullptr) {
        out_replaced_payloads->entries.emplace_back(
            old->callback_user_data, old->callback_user_data_delete_fn);
      }
      delete old;
    }
    backing->completion_single_callback = callback_data;
    backing->reference_count++;
  } else {
    backing->AddCallbackData(callback_data);
  }

  if (backing->status == kFutureStatusComplete) {
    // ReleaseMutexAndRunCallbacksDeferredDelete releases mutex_.
    *out_should_delete_api = ReleaseMutexAndRunCallbacksDeferredDelete(
        FutureHandle(handle_id), /*complete_proxies=*/false);
    return detail::CompletionCallbackHandle();
  } else {
    mutex_.Release();
    return detail::CompletionCallbackHandle(callback, user_data,
                                            user_data_delete_fn_ptr);
  }
}

detail::CompletionCallbackHandle
ReferenceCountedFutureImpl::AddCompletionCallback(
    const FutureHandle& handle, FutureBase::CompletionCallback callback,
    void* user_data, void (*user_data_delete_fn_ptr)(void*),
    bool single_completion) {
  bool should_delete_api = false;
  DetachedFuturePayloads replaced_payloads;
  detail::CompletionCallbackHandle result = AddCompletionCallbackDeferredDelete(
      handle.id(), callback, user_data, user_data_delete_fn_ptr,
      single_completion, &should_delete_api, &replaced_payloads);
  replaced_payloads.entries.clear();
  if (should_delete_api) {
    delete this;
  }
  return result;
}

void ReferenceCountedFutureImpl::RemoveCompletionCallbackDetached(
    FutureHandleId handle_id, detail::CompletionCallbackHandle callback_handle,
    DetachedFuturePayloads* out_payloads) {
  int removed_count = 0;
  {
    MutexLock lock(mutex_);
    FutureBackingData* backing = BackingFromHandle(handle_id);
    if (backing != nullptr) {
      CompletionMatcher matches_callback_handle(
          callback_handle.callback_, callback_handle.user_data_,
          callback_handle.user_data_delete_fn_);
      if (backing->completion_single_callback != nullptr &&
          matches_callback_handle(*backing->completion_single_callback)) {
        CompletionCallbackData* data = backing->completion_single_callback;
        backing->completion_single_callback = nullptr;
        if (data->callback_user_data_delete_fn != nullptr) {
          out_payloads->entries.emplace_back(
              data->callback_user_data, data->callback_user_data_delete_fn);
        }
        delete data;
        ++removed_count;
      }
      auto it = backing->completion_multiple_callbacks.begin();
      while (it != backing->completion_multiple_callbacks.end() &&
             !matches_callback_handle(*it)) {
        ++it;
      }
      if (it != backing->completion_multiple_callbacks.end()) {
        CompletionCallbackData* data = &*it;
        backing->completion_multiple_callbacks.erase(it);
        if (data->callback_user_data_delete_fn != nullptr) {
          out_payloads->entries.emplace_back(
              data->callback_user_data, data->callback_user_data_delete_fn);
        }
        delete data;
        ++removed_count;
      }
    }
  }

  for (int i = 0; i < removed_count; ++i) {
    ReleaseFutureDetached(handle_id, out_payloads);
  }
}

void ReferenceCountedFutureImpl::RemoveCompletionCallback(
    const FutureHandle& handle,
    detail::CompletionCallbackHandle callback_handle) {
  DetachedFuturePayloads payloads;
  RemoveCompletionCallbackDetached(handle.id(), callback_handle, &payloads);
}

detail::CompletionCallbackHandle
ReferenceCountedFutureImpl::AddCompletionCallbackLambda(
    const FutureHandle& handle, std::function<void(const FutureBase&)> callback,
    bool single_completion) {
  auto* fn_copy =
      new std::function<void(const FutureBase&)>(std::move(callback));
  return AddCompletionCallback(handle, CallStdFunction, fn_copy,
                               DeleteStdFunction, single_completion);
}

LastResultFuture ReferenceCountedFutureImpl::LastResult(int fn_idx) const {
  auto* mutable_this = const_cast<ReferenceCountedFutureImpl*>(this);
  FutureHandleId id = kInvalidFutureHandle;
  {
    MutexLock lock(mutex_);
    if (0 <= fn_idx && fn_idx < static_cast<int>(last_results_.size())) {
      const FutureHandleId candidate = last_results_[fn_idx];
      if (candidate != kInvalidFutureHandle) {
        FutureBackingData* backing = mutable_this->BackingFromHandle(candidate);
        if (backing != nullptr) {
          auto& stripe = GetFutureBaseLifecycleStripe(mutable_this);
          std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
          if (!mutable_this->futures_cleaned_up_) {
            ++backing->reference_count;
            ++mutable_this->in_flight_future_ops_;
            id = candidate;
          }
        }
      }
    }
  }
  if (id == kInvalidFutureHandle) {
    return LastResultFuture();
  }
  return LastResultFuture(mutable_this, id, /*adopt_reference=*/true);
}

void ReferenceCountedFutureImpl::InvalidateLastResult(int fn_idx) {
  FutureHandleId old_id = kInvalidFutureHandle;
  {
    MutexLock lock(mutex_);
    if (0 <= fn_idx && fn_idx < static_cast<int>(last_results_.size())) {
      old_id = last_results_[fn_idx];
      last_results_[fn_idx] = kInvalidFutureHandle;
    }
  }
  if (old_id != kInvalidFutureHandle) {
    DetachedFuturePayloads payloads;
    ReleaseFutureDetached(old_id, &payloads);
  }
}

bool ReferenceCountedFutureImpl::IsSafeToDelete() const {
  MutexLock lock(mutex_);
  // Check if any Futures we have are still pending.
  for (auto i = backings_.begin(); i != backings_.end(); ++i) {
    // If any Future is still pending, not safe to delete.
    if (i->second->status == kFutureStatusPending) return false;
  }

  auto& stripe = GetFutureBaseLifecycleStripe(this);
  std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
  if (running_callback_count_ > 0) {
    return false;
  }

  return true;
}

bool ReferenceCountedFutureImpl::IsRunningCallback() const {
  auto& stripe = GetFutureBaseLifecycleStripe(this);
  std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
  return running_callback_count_ > 0;
}

bool ReferenceCountedFutureImpl::IsReferencedExternally() const {
  MutexLock lock(mutex_);

  int total_references = 0;
  int internal_references = 0;
  for (auto i = backings_.begin(); i != backings_.end(); ++i) {
    // Count the total number of references to all valid Futures.
    total_references += i->second->reference_count;
  }
  for (size_t i = 0; i < last_results_.size(); ++i) {
    if (last_results_[i] != kInvalidFutureHandle &&
        BackingFromHandle(last_results_[i]) != nullptr) {
      // Each valid last_results_ entry holds one internal reference.
      internal_references++;
    }
  }
  // If there are more references than the internal ones, someone is holding
  // onto a Future.
  return total_references > internal_references;
}

void ReferenceCountedFutureImpl::SetContextData(
    const FutureHandle& handle, void* context_data,
    void (*delete_context_data_fn)(void* data_to_delete)) {
  MutexLock lock(mutex_);

  // If the handle is no longer valid, don't do anything.
  FutureBackingData* backing = BackingFromHandle(handle.id());
  if (backing == nullptr) return;

  FIREBASE_ASSERT((delete_context_data_fn != nullptr) ||
                  (context_data == nullptr));

  backing->context_data = context_data;
  backing->context_data_delete_fn = delete_context_data_fn;
}

#if defined(INTERNAL_EXPERIMENTAL)
FutureBase ReferenceCountedFutureImpl::LastResultProxy(int fn_idx) {
  FutureHandleId adopted_id = kInvalidFutureHandle;
  {
    MutexLock lock(mutex_);
    if (0 > fn_idx || fn_idx >= static_cast<int>(last_results_.size())) {
      return FutureBase();
    }
    const FutureHandleId subject_id = last_results_[fn_idx];
    FutureBackingData* backing = BackingFromHandle(subject_id);
    if (backing == nullptr) {
      return FutureBase();
    }
    if (backing->status != kFutureStatusPending) {
      auto& stripe = GetFutureBaseLifecycleStripe(this);
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      if (!futures_cleaned_up_) {
        ++backing->reference_count;
        ++in_flight_future_ops_;
        adopted_id = subject_id;
      }
    } else {
      bool can_attach = false;
      {
        auto& stripe = GetFutureBaseLifecycleStripe(this);
        std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
        if (!futures_cleaned_up_) {
          ++in_flight_future_ops_;
          can_attach = true;
        }
      }
      if (can_attach) {
        if (backing->proxy == nullptr) {
          backing->proxy = new FutureProxyManager();
        }
        // Allocate the client backing directly under mutex_, reusing the
        // subject data with a no-op deleter because the subject owns the data.
        FutureBackingData* client_backing =
            new FutureBackingData(backing->data, [](void*) {});
        const FutureHandleId client_id = AllocHandleId();
        client_backing->reference_count = 1;
        client_backing->context_data =
            new FutureProxyManager::UnregisterData(subject_id, client_id);
        client_backing->context_data_delete_fn =
            FutureProxyManager::UnregisterCallback;
        backings_.insert(BackingPair(client_id, client_backing));

        // Add one reference on subject per registered client under mutex_, then
        // record client_id under FutureProxyManager::mutex_ (leaf).
        ++backing->reference_count;
        backing->proxy->RegisterClient(client_id);
        adopted_id = client_id;
      }
    }
  }
  if (adopted_id == kInvalidFutureHandle) {
    return FutureBase();
  }
  FutureBase result;
  AdoptFutureBaseInto(&result, this, adopted_id);
  return result;
}
#endif  // defined(INTERNAL_EXPERIMENTAL)

void ReferenceCountedFutureImpl::MarkOrphaned() {
  auto& stripe = GetFutureBaseLifecycleStripe(this);
  std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
  is_orphaned_ = true;
}

bool ReferenceCountedFutureImpl::MarkOrphanedIfRunningCallback() {
  auto& stripe = GetFutureBaseLifecycleStripe(this);
  std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
  if (running_callback_count_ > 0) {
    is_orphaned_ = true;
    return true;
  }
  return false;
}

// Implementation of FutureHandle from future.h.
FutureHandle::FutureHandle() : id_(kInvalidFutureHandle), api_(nullptr) {}

FutureHandle::FutureHandle(FutureHandleId id, detail::FutureApiInterface* api)
    : id_(id), api_(nullptr) {
  ReferenceCountedFutureImpl::AttachFutureHandle(this, id_, api,
                                                 /*source=*/nullptr);
}

FutureHandle::~FutureHandle() { Detach(); }

void FutureHandle::Detach() {
  // Lock-free fast path for detached handles (including FutureBase::handle_).
  detail::FutureApiInterface* raw_api = api_.load(std::memory_order_acquire);
  if (raw_api == nullptr) {
    return;
  }

  auto& stripe = GetFutureHandleLifecycleStripe(raw_api);
  ReferenceCountedFutureImpl* impl = nullptr;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (api_.load(std::memory_order_relaxed) != raw_api) {
      return;
    }
    impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
    impl->active_handles_.erase(this);
    api_.store(nullptr, std::memory_order_release);
    if (impl->handles_cleaned_up_) {
      return;
    }
    ++impl->in_flight_handle_ops_;
  }

  // Preserves `id_` per FutureHandle::Detach() contract while releasing the
  // backing reference outside the stripe lock.
  ReferenceCountedFutureImpl::DetachedFuturePayloads payloads;
  impl->ReleaseFutureDetached(id_, &payloads);

  bool notify = false;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    --impl->in_flight_handle_ops_;
    notify = (impl->in_flight_handle_ops_ == 0 && impl->handles_cleaned_up_);
  }
  if (notify) {
    stripe.cv.notify_all();
  }
}

FutureHandle::FutureHandle(const FutureHandle& rhs)
    : id_(rhs.id_), api_(nullptr) {
  ReferenceCountedFutureImpl::AttachFutureHandle(
      this, id_, rhs.api_.load(std::memory_order_acquire), &rhs);
}

FutureHandle& FutureHandle::operator=(const FutureHandle& rhs) {
  if (this == &rhs) {
    return *this;
  }
  Detach();
  id_ = rhs.id_;
  ReferenceCountedFutureImpl::AttachFutureHandle(
      this, id_, rhs.api_.load(std::memory_order_acquire), &rhs);
  return *this;
}

FutureHandle::FutureHandle(FutureHandle&& rhs) noexcept
    : id_(rhs.id_), api_(nullptr) {
  rhs.id_ = kInvalidFutureHandle;
  detail::FutureApiInterface* raw_api =
      rhs.api_.load(std::memory_order_acquire);
  if (raw_api == nullptr) {
    return;
  }

  auto& stripe = GetFutureHandleLifecycleStripe(raw_api);
  std::lock_guard<std::mutex> lock(stripe.mutex);
  if (rhs.api_.load(std::memory_order_relaxed) != raw_api) {
    return;
  }
  auto* impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
  // Zero-allocation noexcept transfer: active_handles_.size() goes N -> N-1 ->
  // N while holding stripe.mutex continuously, so insert() never rehashes.
  auto node = impl->active_handles_.extract(&rhs);
  rhs.api_.store(nullptr, std::memory_order_release);
  if (!node.empty() && !impl->handles_cleaned_up_) {
    node.value() = this;
    impl->active_handles_.insert(std::move(node));
    api_.store(impl, std::memory_order_release);
  }
}

FutureHandle& FutureHandle::operator=(FutureHandle&& rhs) noexcept {
  if (this == &rhs) {
    return *this;
  }
  Detach();
  id_ = rhs.id_;
  rhs.id_ = kInvalidFutureHandle;
  detail::FutureApiInterface* raw_api =
      rhs.api_.load(std::memory_order_acquire);
  if (raw_api == nullptr) {
    return *this;
  }

  auto& stripe = GetFutureHandleLifecycleStripe(raw_api);
  std::lock_guard<std::mutex> lock(stripe.mutex);
  if (rhs.api_.load(std::memory_order_relaxed) != raw_api) {
    return *this;
  }
  auto* impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
  auto node = impl->active_handles_.extract(&rhs);
  rhs.api_.store(nullptr, std::memory_order_release);
  if (!node.empty() && !impl->handles_cleaned_up_) {
    node.value() = this;
    impl->active_handles_.insert(std::move(node));
    api_.store(impl, std::memory_order_release);
  }
  return *this;
}

detail::FutureApiInterface* FutureHandle::api() const {
  return api_.load(std::memory_order_acquire);
}

void FutureHandle::Cleanup() {
  detail::FutureApiInterface* raw_api = api_.load(std::memory_order_acquire);
  if (raw_api == nullptr) {
    return;
  }
  auto& stripe = GetFutureHandleLifecycleStripe(raw_api);
  std::lock_guard<std::mutex> lock(stripe.mutex);
  if (api_.load(std::memory_order_relaxed) != raw_api) {
    return;
  }
  auto* impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
  impl->active_handles_.erase(this);
  api_.store(nullptr, std::memory_order_release);
}

// Implementation of FutureBase out-of-line lifecycle and callback methods.
FutureBase::FutureBase(detail::FutureApiInterface* api,
                       const FutureHandle& handle)
    : mutex_(Mutex::Mode::kModeNonRecursive),
      api_(nullptr),
      handle_(kInvalidFutureHandle) {
  if (api == nullptr) {
    return;
  }
  auto* impl = static_cast<ReferenceCountedFutureImpl*>(api);
  const FutureHandleId handle_id = handle.id();
  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (impl->futures_cleaned_up_) {
      return;
    }
    ++impl->in_flight_future_ops_;
  }

  impl->ReferenceFutureById(handle_id);

  bool rolled_back = false;
  {
    std::lock_guard<std::mutex> lock(stripe.mutex);
    if (!impl->futures_cleaned_up_) {
      api_ = impl;
      handle_ = FutureHandle(handle_id);
      impl->active_futures_.insert(this);
      --impl->in_flight_future_ops_;
    } else {
      rolled_back = true;
    }
  }

  if (rolled_back) {
    ReferenceCountedFutureImpl::DetachedFuturePayloads payloads;
    impl->ReleaseFutureDetached(handle_id, &payloads);
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(stripe.mutex);
      --impl->in_flight_future_ops_;
      notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
    }
    if (notify) {
      stripe.cv.notify_all();
    }
  }
}

void FutureBase::Release() {
  ReferenceCountedFutureImpl* impl = nullptr;
  FutureHandleId handle_id = kInvalidFutureHandle;

  while (true) {
    bool yield_for_cleanup = false;
    detail::FutureApiInterface* raw_api = nullptr;
    {
      MutexLock lock(mutex_);
      if (api_ == nullptr) {
        handle_ = FutureHandle(kInvalidFutureHandle);
        return;
      }
      raw_api = api_;
      auto& stripe = GetFutureBaseLifecycleStripe(raw_api);
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      if (stripe.cleaning_futures.count(this) != 0) {
        yield_for_cleanup = true;
      } else {
        impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
        if (impl->futures_cleaned_up_) {
          // Teardown already owns backing cleanup; unregister without pinning
          // in_flight_future_ops_.
          impl->active_futures_.erase(this);
          api_ = nullptr;
          handle_ = FutureHandle(kInvalidFutureHandle);
          return;
        }
        impl->active_futures_.erase(this);
        handle_id = handle_.id();
        api_ = nullptr;
        handle_ = FutureHandle(kInvalidFutureHandle);
        ++impl->in_flight_future_ops_;
        break;
      }
    }
    if (yield_for_cleanup) {
      // Safe even if `raw_api` was freed after unlocking: stripe lookup hashes
      // the pointer value without dereferencing or downcasting `raw_api`.
      auto& stripe = GetFutureBaseLifecycleStripe(raw_api);
      std::unique_lock<std::mutex> stripe_lock(stripe.mutex);
      stripe.cv.wait(stripe_lock, [this, &stripe]() {
        return stripe.cleaning_futures.count(this) == 0;
      });
    }
  }

  ReferenceCountedFutureImpl::DetachedFuturePayloads payloads;
  impl->ReleaseFutureDetached(handle_id, &payloads);

  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  bool notify = false;
  {
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    --impl->in_flight_future_ops_;
    notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
  }
  if (notify) {
    stripe.cv.notify_all();
  }
  // `payloads` destructs here after releasing all locks and unpinning.
}

FutureBase& FutureBase::operator=(const FutureBase& rhs) {
  if (this == &rhs) {
    return *this;
  }
  Release();

  ReferenceCountedFutureImpl* impl = nullptr;
  FutureHandleId new_handle_id = kInvalidFutureHandle;
  {
    MutexLock rhs_lock(rhs.mutex_);
    if (rhs.api_ == nullptr) {
      return *this;
    }
    impl = static_cast<ReferenceCountedFutureImpl*>(rhs.api_);
    auto& stripe = GetFutureBaseLifecycleStripe(impl);
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    if (impl->futures_cleaned_up_) {
      return *this;
    }
    new_handle_id = rhs.handle_.id();
    ++impl->in_flight_future_ops_;
  }

  impl->ReferenceFutureById(new_handle_id);

  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  bool rolled_back = false;
  {
    MutexLock this_lock(mutex_);
    handle_ = FutureHandle(new_handle_id);
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    if (!impl->futures_cleaned_up_) {
      api_ = impl;
      impl->active_futures_.insert(this);
      --impl->in_flight_future_ops_;
    } else {
      api_ = nullptr;
      handle_ = FutureHandle(kInvalidFutureHandle);
      rolled_back = true;
    }
  }

  if (rolled_back) {
    ReferenceCountedFutureImpl::DetachedFuturePayloads payloads;
    impl->ReleaseFutureDetached(new_handle_id, &payloads);
    bool notify = false;
    {
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      --impl->in_flight_future_ops_;
      notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
    }
    if (notify) {
      stripe.cv.notify_all();
    }
  }
  return *this;
}

FutureBase& FutureBase::operator=(FutureBase&& rhs) noexcept {
  if (this == &rhs) {
    return *this;
  }
  Release();

  ReferenceCountedFutureImpl* impl = nullptr;
  FutureHandleId new_handle_id = kInvalidFutureHandle;
  std::unordered_set<FutureBase*>::node_type extracted_node;

  while (true) {
    bool yield_for_cleanup = false;
    detail::FutureApiInterface* raw_api = nullptr;
    {
      MutexLock rhs_lock(rhs.mutex_);
      if (rhs.api_ == nullptr) {
        rhs.handle_ = FutureHandle(kInvalidFutureHandle);
        return *this;
      }
      raw_api = rhs.api_;
      auto& stripe = GetFutureBaseLifecycleStripe(raw_api);
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      if (stripe.cleaning_futures.count(&rhs) != 0) {
        yield_for_cleanup = true;
      } else {
        impl = static_cast<ReferenceCountedFutureImpl*>(raw_api);
        if (impl->futures_cleaned_up_) {
          impl->active_futures_.erase(&rhs);
          rhs.api_ = nullptr;
          rhs.handle_ = FutureHandle(kInvalidFutureHandle);
          return *this;
        }
        extracted_node = impl->active_futures_.extract(&rhs);
        new_handle_id = rhs.handle_.id();
        rhs.api_ = nullptr;
        rhs.handle_ = FutureHandle(kInvalidFutureHandle);
        ++impl->in_flight_future_ops_;
        break;
      }
    }
    if (yield_for_cleanup) {
      auto& stripe = GetFutureBaseLifecycleStripe(raw_api);
      std::unique_lock<std::mutex> stripe_lock(stripe.mutex);
      stripe.cv.wait(stripe_lock, [&stripe, &rhs]() {
        return stripe.cleaning_futures.count(&rhs) == 0;
      });
    }
  }

  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  bool rolled_back = false;
  {
    MutexLock this_lock(mutex_);
    handle_ = FutureHandle(new_handle_id);
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    if (!impl->futures_cleaned_up_) {
      api_ = impl;
      if (!extracted_node.empty()) {
        extracted_node.value() = this;
        impl->active_futures_.insert(std::move(extracted_node));
      } else {
        impl->active_futures_.insert(this);
      }
      --impl->in_flight_future_ops_;
    } else {
      api_ = nullptr;
      handle_ = FutureHandle(kInvalidFutureHandle);
      rolled_back = true;
    }
  }

  if (rolled_back) {
    extracted_node = {};
    ReferenceCountedFutureImpl::DetachedFuturePayloads payloads;
    impl->ReleaseFutureDetached(new_handle_id, &payloads);
    bool notify = false;
    {
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      --impl->in_flight_future_ops_;
      notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
    }
    if (notify) {
      stripe.cv.notify_all();
    }
  }
  return *this;
}

bool FutureBase::operator==(const FutureBase& rhs) const {
  if (this == &rhs) {
    return true;
  }
  // Canonical pointer order via std::less avoids AB-BA deadlocks between
  // concurrent `a == b` and `b == a` comparisons.
  const bool this_first = std::less<const FutureBase*>{}(this, &rhs);
  const FutureBase* first = this_first ? this : &rhs;
  const FutureBase* second = this_first ? &rhs : this;
  MutexLock first_lock(first->mutex_);
  MutexLock second_lock(second->mutex_);
  return api_ == rhs.api_ && handle_ == rhs.handle_;
}

detail::CompletionCallbackHandle FutureBase::AddCompletionCallbackInternal(
    CompletionCallback callback, void* user_data,
    void (*user_data_delete_fn)(void*), bool single_completion) const {
  ReferenceCountedFutureImpl* impl = nullptr;
  FutureHandleId handle_id = kInvalidFutureHandle;
  bool pinned = false;
  {
    MutexLock lock(mutex_);
    if (api_ != nullptr) {
      impl = static_cast<ReferenceCountedFutureImpl*>(api_);
      auto& stripe = GetFutureBaseLifecycleStripe(impl);
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      if (!impl->futures_cleaned_up_) {
        handle_id = handle_.id();
        ++impl->in_flight_future_ops_;
        pinned = true;
      }
    }
  }
  if (!pinned) {
    // Run user_data_delete_fn strictly outside FutureBase::mutex_ and stripe.
    if (user_data_delete_fn != nullptr) {
      user_data_delete_fn(user_data);
    }
    return detail::CompletionCallbackHandle();
  }

  // FutureBase::mutex_ is released BEFORE dispatching into
  // ReferenceCountedFutureImpl::mutex_ or running synchronous completion
  // callbacks. Do not touch `this` below this line.
  bool should_delete_api = false;
  ReferenceCountedFutureImpl::DetachedFuturePayloads replaced_payloads;
  detail::CompletionCallbackHandle result =
      impl->AddCompletionCallbackDeferredDelete(
          handle_id, callback, user_data, user_data_delete_fn,
          single_completion, &should_delete_api, &replaced_payloads);

  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  bool notify = false;
  {
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    --impl->in_flight_future_ops_;
    notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
  }
  if (notify && !should_delete_api) {
    stripe.cv.notify_all();
  }
  // Destroy replaced-callback payloads outside all locks, then delete an
  // orphaned API strictly after unpinning in_flight_future_ops_.
  replaced_payloads.entries.clear();
  if (should_delete_api) {
    delete impl;
  }
  return result;
}

void FutureBase::OnCompletion(CompletionCallback callback,
                              void* user_data) const {
  AddCompletionCallbackInternal(callback, user_data, nullptr,
                                /*single_completion=*/true);
}

void FutureBase::OnCompletion(
    std::function<void(const FutureBase&)> callback) const {
  auto* fn_copy =
      new std::function<void(const FutureBase&)>(std::move(callback));
  AddCompletionCallbackInternal(CallStdFunction, fn_copy, DeleteStdFunction,
                                /*single_completion=*/true);
}

#if defined(INTERNAL_EXPERIMENTAL)
FutureBase::CompletionCallbackHandle FutureBase::AddOnCompletion(
    CompletionCallback callback, void* user_data) const {
  return AddCompletionCallbackInternal(callback, user_data, nullptr,
                                       /*single_completion=*/false);
}

FutureBase::CompletionCallbackHandle FutureBase::AddOnCompletion(
    std::function<void(const FutureBase&)> callback) const {
  auto* fn_copy =
      new std::function<void(const FutureBase&)>(std::move(callback));
  return AddCompletionCallbackInternal(CallStdFunction, fn_copy,
                                       DeleteStdFunction,
                                       /*single_completion=*/false);
}

void FutureBase::RemoveOnCompletion(
    CompletionCallbackHandle completion_handle) const {
  ReferenceCountedFutureImpl* impl = nullptr;
  FutureHandleId handle_id = kInvalidFutureHandle;
  bool pinned = false;
  {
    MutexLock lock(mutex_);
    if (api_ != nullptr) {
      impl = static_cast<ReferenceCountedFutureImpl*>(api_);
      auto& stripe = GetFutureBaseLifecycleStripe(impl);
      std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
      if (!impl->futures_cleaned_up_) {
        handle_id = handle_.id();
        ++impl->in_flight_future_ops_;
        pinned = true;
      }
    }
  }
  if (!pinned) {
    return;
  }

  ReferenceCountedFutureImpl::DetachedFuturePayloads removed_payloads;
  impl->RemoveCompletionCallbackDetached(handle_id, completion_handle,
                                         &removed_payloads);

  auto& stripe = GetFutureBaseLifecycleStripe(impl);
  bool notify = false;
  {
    std::lock_guard<std::mutex> stripe_lock(stripe.mutex);
    --impl->in_flight_future_ops_;
    notify = (impl->in_flight_future_ops_ == 0 && impl->futures_cleaned_up_);
  }
  if (notify) {
    stripe.cv.notify_all();
  }
  // `removed_payloads` destructs here outside all locks and unpinned.
}
#endif  // defined(INTERNAL_EXPERIMENTAL)

// NOLINTNEXTLINE - allow namespace overridden
}  // namespace firebase
