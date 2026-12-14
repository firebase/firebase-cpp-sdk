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

#if defined(__OBJC__)
#error "semaphore_apple.cc must be compiled as plain C++, not Objective-C++."
#endif

#include <dispatch/dispatch.h>

#include <cassert>
#include <cstdint>

#include "app/src/semaphore.h"
#include "app/src/time.h"

namespace firebase {

Semaphore::Semaphore(int initial_count) : semaphore_(nullptr) {
  assert(initial_count >= 0);
  // Use GCD dispatch_semaphore_t rather than POSIX named semaphores
  // (sem_open), which require an App Group entitlement prefix under the
  // macOS App Sandbox and are bounded by Darwin's 30-char PSEMNAMLEN limit.
  //
  // Create with initial count 0 and signal `initial_count` times instead of
  // passing `initial_count` directly: libdispatch traps on disposal if the
  // semaphore's value is less than its original creation value, whereas
  // firebase::Semaphore permits destruction after consuming initial permits.
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  assert(sem != nullptr);
  if (sem != nullptr) {
    for (int i = 0; i < initial_count; ++i) {
      dispatch_semaphore_signal(sem);
    }
  }
  semaphore_ = sem;
}

Semaphore::~Semaphore() {
  if (semaphore_ != nullptr) {
    dispatch_release(static_cast<dispatch_semaphore_t>(semaphore_));
  }
}

void Semaphore::Post() {
  dispatch_semaphore_signal(static_cast<dispatch_semaphore_t>(semaphore_));
}

void Semaphore::Wait() {
  bool success =
      (dispatch_semaphore_wait(static_cast<dispatch_semaphore_t>(semaphore_),
                               DISPATCH_TIME_FOREVER) == 0);
  assert(success);
  (void)success;
}

bool Semaphore::TryWait() {
  return dispatch_semaphore_wait(static_cast<dispatch_semaphore_t>(semaphore_),
                                 DISPATCH_TIME_NOW) == 0;
}

bool Semaphore::TimedWait(int milliseconds) {
  dispatch_time_t timeout =
      milliseconds <= 0
          ? DISPATCH_TIME_NOW
          : dispatch_time(DISPATCH_TIME_NOW,
                          static_cast<int64_t>(milliseconds) *
                              internal::kNanosecondsPerMillisecond);
  return dispatch_semaphore_wait(static_cast<dispatch_semaphore_t>(semaphore_),
                                 timeout) == 0;
}

// NOLINTNEXTLINE - allow namespace overridden
}  // namespace firebase
