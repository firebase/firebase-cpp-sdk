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

#ifndef FIREBASE_STORAGE_SRC_DESKTOP_DESKTOP_OPERATION_H_
#define FIREBASE_STORAGE_SRC_DESKTOP_DESKTOP_OPERATION_H_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

#include "app/rest/controller_interface.h"
#include "app/rest/request.h"
#include "app/rest/transport_interface.h"
#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "flatbuffers/stl_emulation.h"
#include "storage/src/common/lifetime_gate.h"
#include "storage/src/common/storage_future_handle.h"
#include "storage/src/desktop/curl_requests.h"
#include "storage/src/desktop/storage_path.h"
#include "storage/src/include/firebase/storage/listener.h"

namespace firebase {
namespace storage {
namespace internal {

class StorageInternal;
struct DispatcherState;
struct ExecutorState;
class DesktopOperation;

// Can be set in tests (including storage/integration_test) to retry all error
// types regardless of HTTP status or local file availability.
extern bool g_retry_all_errors_for_testing;

enum class OperationKind {
  kDelete,
  kGetFile,
  kGetBytes,
  kGetDownloadUrl,
  kGetMetadata,
  kUpdateMetadata,
  kPutBytes,
  kPutFile,
  kList,
};

struct OperationSpec {
  OperationKind kind = OperationKind::kDelete;
  StoragePath path;                     // Pure value; no raw StorageInternal*.
  EndpointConfig endpoint;              // Snapshotted under config_mutex_.
  double max_retry_time_seconds = 0.0;  // Phase 1 retry budget.
  double max_metadata_retry_time_seconds =
      0.0;  // Phase 2 metadata PATCH retry budget.
  std::string local_file_path;
  std::string content_type;
  std::string page_token;
  void* download_buffer = nullptr;      // Caller-owned while GetBytes active.
  const void* upload_buffer = nullptr;  // Caller-owned while PutBytes active.
  size_t buffer_size = 0;
  std::optional<std::string>
      patch_metadata_json;  // Exported synchronously on caller thread.
  int max_results_per_page = 0;
};

using TransportFactory =
    std::function<flatbuffers::unique_ptr<rest::Transport>()>;

struct ControllerState {
  ControllerState(std::weak_ptr<LifetimeGate<StorageInternal>> gate,
                  StoragePath path_value, bool initial_valid)
      : storage_gate(std::move(gate)),
        path(std::move(path_value)),
        valid(initial_valid) {}

  mutable std::mutex mutex;
  std::weak_ptr<LifetimeGate<StorageInternal>> storage_gate;
  std::weak_ptr<DesktopOperation> operation;
  StoragePath path;
  bool valid = false;
  bool paused = false;
  int64_t cached_bytes_transferred = 0;
  int64_t cached_total_byte_count = -1;
};

struct ListenerState {
  struct ProgressSnapshot {
    int64_t bytes_transferred = -1;
    int64_t total_byte_count = -1;
  };

  explicit ListenerState(Listener* listener)
      : gate(std::make_shared<LifetimeGate<Listener>>(listener)) {}

  const std::shared_ptr<LifetimeGate<Listener>> gate;
  std::mutex mutex;
  bool detached = false;
  std::unordered_map<uint64_t, ProgressSnapshot> attachments;
};

// Removes operation_id from ListenerState::attachments outside other locks.
void DetachListenerOperation(const std::weak_ptr<ListenerState>& listener_weak,
                             uint64_t operation_id);

// Owns one HTTP attempt's request, response, controller, and transport.
// Reversed declaration order ensures transport_ destroys FIRST, waiting for
// CurlThread to finish CompleteOperation() before rest_controller_, response_,
// and request_ die.
class RestAttempt {
 public:
  RestAttempt(std::unique_ptr<rest::Request> request,
              std::unique_ptr<AttemptResponse> response);
  ~RestAttempt();

  bool Start(const TransportFactory& factory);
  bool Pause();
  bool Resume();
  bool Cancel();

 private:
  std::mutex mutex_;
  std::unique_ptr<rest::Request> request_;
  std::unique_ptr<AttemptResponse> response_;
  flatbuffers::unique_ptr<rest::Controller> rest_controller_;
  flatbuffers::unique_ptr<rest::Transport> transport_;
};

struct ExecutorEvent {
  enum class Type {
    kStart,
    kAppCheckTokenReady,
    kAttemptFinished,
    kCancel,
    kPauseNotify,
    kProgress,
  };

  Type type = Type::kStart;
  std::shared_ptr<DesktopOperation> op;
  uint64_t attempt_id = 0;
  std::string app_check_token;
  AttemptOutcome outcome;
};

// Single lazily-started thread dedicated to user callbacks
// (Future::OnCompletion, Listener::OnProgress, Listener::OnPaused) so callbacks
// starting sibling Storage calls or deleting Storage never self-deadlock
// OperationExecutor.
class CallbackDispatcher {
 public:
  CallbackDispatcher();
  ~CallbackDispatcher();

  void Post(std::function<void()> task);
  void Shutdown();

 private:
  static void RunLoop(std::shared_ptr<DispatcherState> state);

  std::shared_ptr<DispatcherState> state_;
  std::thread thread_;
};

// Single lazily-started state-machine worker per StorageInternal driving HTTP
// attempts, event-driven App Check token waits, and retry backoff timers.
class OperationExecutor {
 public:
  OperationExecutor();
  ~OperationExecutor();

  void Submit(std::shared_ptr<DesktopOperation> op);
  void PostEvent(ExecutorEvent event);
  void Shutdown();

  std::weak_ptr<ExecutorState> weak_state() const { return state_; }

 private:
  static void RunLoop(std::shared_ptr<ExecutorState> state);

  std::shared_ptr<ExecutorState> state_;
  std::thread thread_;
};

class DesktopOperation : public std::enable_shared_from_this<DesktopOperation> {
 public:
  enum class Phase {
    kPendingStart,
    kWaitingAppCheckToken,
    kInFlight,
    kInFlightPhase2,
    kWaitingRetry,
    kCancelling,
    kCompleting,
    kTerminal,
  };

  DesktopOperation(uint64_t operation_id, OperationSpec spec,
                   std::shared_ptr<LifetimeGate<StorageInternal>> storage_gate,
                   std::weak_ptr<ExecutorState> executor_state,
                   std::shared_ptr<ControllerState> controller_state,
                   std::weak_ptr<ListenerState> listener_weak,
                   ReferenceCountedFutureImpl* future_impl,
                   StorageFutureHandle handle);

  bool Pause();
  bool Resume();
  bool Cancel();

  bool is_valid_for_controller() const;
  bool is_paused() const;

  int64_t bytes_transferred() const {
    return bytes_transferred_.load(std::memory_order_relaxed);
  }
  int64_t total_byte_count() const {
    return total_byte_count_.load(std::memory_order_relaxed);
  }

  bool is_cancelled_or_shutting_down() const {
    return cancelled_.load(std::memory_order_acquire) ||
           storage_gate_->IsShuttingDown();
  }

  uint64_t operation_id() const { return operation_id_; }
  const OperationSpec& spec() const { return spec_; }
  const std::shared_ptr<LifetimeGate<StorageInternal>>& storage_gate() const {
    return storage_gate_;
  }
  const std::weak_ptr<ExecutorState>& executor_state() const {
    return executor_state_;
  }
  const std::shared_ptr<ControllerState>& controller_state() const {
    return controller_state_;
  }
  const std::weak_ptr<ListenerState>& listener_weak() const {
    return listener_weak_;
  }

  // Called by AttemptRequest / AttemptResponse on CurlThread.
  void OnTransferProgress(int64_t bytes_transferred, int64_t total_byte_count,
                          bool report_progress);
  void PostAttemptFinished(uint64_t attempt_id, AttemptOutcome outcome);

  // Called by OperationExecutor worker thread.
  void ConsumeProgressNotification() {
    progress_notification_pending_.exchange(false, std::memory_order_acquire);
  }

  // Called during OperationExecutor::Shutdown() after the worker thread joins.
  // Cancels any active attempt, detaches App Check/Controller/Listener, drops
  // StorageFutureHandle outside mutex_, and returns the active RestAttempt so
  // Shutdown() can drain all attempts in parallel.
  std::shared_ptr<RestAttempt> CancelForShutdown();

 private:
  friend class OperationExecutor;
  friend struct ExecutorRuntime;

  void MarkControllerFinished(bool clear_operation);
  void ExtractFutureForCompletion(ReferenceCountedFutureImpl** future_impl_out,
                                  StorageFutureHandle* handle_out);

  const uint64_t operation_id_;
  const OperationSpec spec_;
  const std::shared_ptr<LifetimeGate<StorageInternal>> storage_gate_;
  const std::weak_ptr<ExecutorState> executor_state_;
  const std::shared_ptr<ControllerState> controller_state_;
  const std::weak_ptr<ListenerState> listener_weak_;

  mutable std::mutex mutex_;
  Phase phase_ = Phase::kPendingStart;
  uint64_t active_attempt_id_ = 0;
  uint64_t timer_generation_ = 0;
  uint64_t app_check_wait_id_ = 0;
  bool in_phase2_ = false;
  bool paused_ = false;
  bool pending_pause_ = false;
  std::string pending_auth_token_;
  std::chrono::steady_clock::time_point phase_deadline_;
  std::chrono::milliseconds next_backoff_{1000};
  std::chrono::milliseconds max_backoff_{30000};
  std::shared_ptr<RestAttempt> active_attempt_;
  Future<std::string> pending_app_check_future_;
  detail::CompletionCallbackHandle app_check_cb_handle_;
  ReferenceCountedFutureImpl* future_impl_ = nullptr;
  StorageFutureHandle handle_;

  std::atomic<bool> cancelled_{false};
  std::atomic<bool> progress_notification_pending_{false};
  std::atomic<int64_t> bytes_transferred_{0};
  std::atomic<int64_t> total_byte_count_{-1};
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_DESKTOP_DESKTOP_OPERATION_H_
