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

#include "app/src/scheduler.h"

#include <cassert>
#include <cstdint>
#include <utility>

#include "app/src/assert.h"
#include "app/src/time.h"

namespace firebase {
namespace scheduler {

bool RequestHandle::Cancel() {
  assert(status_);

  if (!IsValid()) {
    return false;
  }

  MutexLock lock(status_->mutex);
  if (status_->cancelled || (!status_->repeat && status_->triggered)) {
    return false;
  }

  status_->cancelled = true;
  return true;
}

bool RequestHandle::IsCancelled() const {
  assert(status_);
  MutexLock lock(status_->mutex);
  return status_->cancelled;
}

bool RequestHandle::IsTriggered() const {
  assert(status_);
  MutexLock lock(status_->mutex);
  return status_->triggered;
}

Scheduler::RequestData::RequestData(RequestId id, callback::Callback* cb,
                                    ScheduleTimeMs delay, ScheduleTimeMs repeat)
    : id(id),
      cb(cb),
      delay_ms(delay),
      repeat_ms(repeat),
      due_timestamp(0),
      status(new RequestStatusBlock(repeat > 0)) {}

Scheduler::Scheduler()
    : thread_(nullptr),
      has_worker_thread_(false),
      worker_thread_id_(),
      next_request_id_(0),
      terminating_(false),
      request_mutex_(Mutex::kModeRecursive),
      sleep_sem_(0) {}

Scheduler::~Scheduler() { CancelAllAndShutdownWorkerThread(); }

void Scheduler::CancelAllAndShutdownWorkerThread() {
  Thread* thread_to_join = nullptr;
  bool has_worker = false;
  Thread::Id worker_id;
  {
    // Notify the worker thread to stop processing anymore requests.
    MutexLock lock(request_mutex_);
    if (terminating_) return;
    terminating_ = true;
    thread_to_join = thread_;
    has_worker = has_worker_thread_;
    worker_id = worker_thread_id_;
  }

  // Signal the thread to wake if it is sleeping due to no callbacks in queue.
  sleep_sem_.Post();

  if (thread_to_join != nullptr) {
    FIREBASE_ASSERT_MESSAGE(!has_worker || !Thread::IsCurrentThread(worker_id),
                            "Scheduler cannot shut down its own worker thread");
    thread_to_join->Join();
    MutexLock lock(request_mutex_);
    delete thread_to_join;
    thread_ = nullptr;
    has_worker_thread_ = false;
    worker_thread_id_ = Thread::Id();
  }
}

bool Scheduler::IsWorkerThread() const {
  MutexLock lock(request_mutex_);
  return has_worker_thread_ && Thread::IsCurrentThread(worker_thread_id_);
}

bool Scheduler::HasWorkerThreadForTesting() const {
  MutexLock lock(request_mutex_);
  return has_worker_thread_;
}

RequestHandle Scheduler::Schedule(callback::Callback* callback,
                                  ScheduleTimeMs delay /* = 0 */,
                                  ScheduleTimeMs repeat /* = 0 */) {
  assert(callback);

  MutexLock lock(request_mutex_);

  if (!thread_ && !terminating_) {
    thread_ = new Thread(WorkerThreadRoutine, this);
    worker_thread_id_ = thread_->GetId();
    has_worker_thread_ = true;
  }

  RequestDataPtr request(
      new RequestData(++next_request_id_, callback, delay, repeat));

  RequestHandle handler(request->status);

  AddToQueue(std::move(request), internal::GetTimestamp(), delay);

  // Increase semaphore count by one for unfinished request
  sleep_sem_.Post();

  return handler;
}

RequestHandle Scheduler::Schedule(const std::function<void(void)>& callback,
                                  ScheduleTimeMs delay /* = 0 */,
                                  ScheduleTimeMs repeat /* = 0 */) {
  return Schedule(new callback::CallbackStdFunction(callback), delay, repeat);
}

void Scheduler::WorkerThreadRoutine(void* data) {
  Scheduler* scheduler = static_cast<Scheduler*>(data);
  assert(scheduler);

  while (true) {
    uint64_t current = internal::GetTimestamp();

    uint64_t sleep_time = 0;
    RequestDataPtr request;

    // Check if the top request in the queue is due.
    {
      MutexLock lock(scheduler->request_mutex_);
      if (!scheduler->request_queue_.empty()) {
        auto due = scheduler->request_queue_.top()->due_timestamp;
        if (due <= current) {
          // We do a const_cast below because priority_queue.top() returns a
          // const reference, but we need to std::move the contents because it's
          // a unique_ptr which cannot be copied. Fortunately, this operation is
          // safe because we immediately pop that same element.
          //
          // More information here:
          // https://stackoverflow.com/questions/20149471/move-out-element-of-std-priority-queue-in-c11
          request = std::move(
              const_cast<RequestDataPtr&>(scheduler->request_queue_.top()));
          scheduler->request_queue_.pop();
        } else {
          sleep_time = due - current;
        }
      }
    }

    // If there is no request to process now, there can be 2 cases
    // 1. The queue is empty -> Wait forever
    // 2. The top request in the queue is not due yet.
    if (!request) {
      if (sleep_time > 0) {
        scheduler->sleep_sem_.TimedWait(sleep_time);
      } else {
        scheduler->sleep_sem_.Wait();
      }

      // Drain the semaphore after wake
      while (scheduler->sleep_sem_.TryWait()) {
      }

      // Check if the scheduler is terminating after sleep.
      MutexLock lock(scheduler->request_mutex_);
      if (scheduler->terminating_) {
        return;
      }
    }

    // If the top request is due, trigger the callback.  If the repeat interval
    // is non-zero, move it back to queue.
    if (request && scheduler->TriggerCallback(request)) {
      MutexLock lock(scheduler->request_mutex_);
      ScheduleTimeMs repeat = request->repeat_ms;
      scheduler->AddToQueue(std::move(request), current, repeat);
    }
  }
}

void Scheduler::AddToQueue(RequestDataPtr request, uint64_t current,
                           ScheduleTimeMs after) {
  // Calculate the future timestamp
  request->due_timestamp = current + after;

  // Push the request to the priority queue
  request_queue_.push(std::move(request));
}

bool Scheduler::TriggerCallback(const RequestDataPtr& request) {
  MutexLock lock(request->status->mutex);
  if (request->cb && !request->status->cancelled) {
    request->cb->Run();
    request->status->triggered = true;

    // return true if this callback repeats and should be push back to the queue
    if (request->repeat_ms > 0) {
      return true;
    }
  }

  return false;
}

}  // namespace scheduler
// NOLINTNEXTLINE - allow namespace overridden
}  // namespace firebase
