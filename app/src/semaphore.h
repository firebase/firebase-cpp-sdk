/*
 * Copyright 2017 Google LLC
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

#ifndef FIREBASE_APP_SRC_SEMAPHORE_H_
#define FIREBASE_APP_SRC_SEMAPHORE_H_

#include <cassert>
#include <cerrno>
#include <cstdint>

#include "app/src/include/firebase/internal/platform.h"
#include "app/src/time.h"

#if FIREBASE_PLATFORM_WINDOWS
#include <limits.h>
#include <windows.h>
#elif !(FIREBASE_PLATFORM_OSX || FIREBASE_PLATFORM_IOS || \
        FIREBASE_PLATFORM_TVOS)
#include <semaphore.h>
#include <time.h>
#endif  // platform select

namespace firebase {

class Semaphore {
 public:
#if FIREBASE_PLATFORM_OSX || FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
  explicit Semaphore(int initial_count);

  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  ~Semaphore();

  void Post();

  void Wait();

  // Returns false if it was unable to acquire a lock.  True otherwise.
  bool TryWait();

  // Milliseconds describes how long to wait (from the function invocation)
  // before returning.
  // Returns false if it was unable to acquire a lock, true otherwise.
  bool TimedWait(int milliseconds);
#else
  explicit Semaphore(int initial_count) {
    assert(initial_count >= 0);
#if FIREBASE_PLATFORM_WINDOWS
    semaphore_ = CreateSemaphore(nullptr,        // default security attributes
                                 initial_count,  // initial count
                                 LONG_MAX,       // maximum count
                                 nullptr);       // unnamed semaphore
    assert(semaphore_ != nullptr);
#else
    // Android requires unnamed semaphores, and does not support sem_open
    semaphore_ = &semaphore_value_;
    bool success = sem_init(semaphore_, 0, initial_count) == 0;
    assert(success);
    (void)success;
    assert(semaphore_ != nullptr);
#endif
  }

  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  ~Semaphore() {
#if FIREBASE_PLATFORM_WINDOWS
    CloseHandle(semaphore_);
#else
    // Because we use unnamed semaphores otherwise, we need to destroy them.
    bool success = (sem_destroy(semaphore_) == 0);
    assert(success);
    (void)success;
#endif
  }

  void Post() {
#if FIREBASE_PLATFORM_WINDOWS
    bool success = (ReleaseSemaphore(semaphore_, 1, nullptr) != 0);
    assert(success);
    (void)success;
#else
    bool success = (sem_post(semaphore_) == 0);
    assert(success);
    (void)success;
#endif
  }

  void Wait() {
#if FIREBASE_PLATFORM_WINDOWS
    // Wait forever, until the signal occurs.
    DWORD ret = WaitForSingleObject(semaphore_, INFINITE);
    assert(ret == WAIT_OBJECT_0);
#else
    bool success = (sem_wait(semaphore_) == 0);
    assert(success);
    (void)success;
#endif
  }

  // Returns false if it was unable to acquire a lock.  True otherwise.
  bool TryWait() {
#if FIREBASE_PLATFORM_WINDOWS
    // Return true if we got the lock.
    DWORD ret = WaitForSingleObject(semaphore_, 0L);
    return (ret == WAIT_OBJECT_0);
#else
    int ret = sem_trywait(semaphore_);
    if (ret != 0) {
      // If we couldn't lock the semaphore, make sure it's because there are
      // no resources left, and not some other error.  (Then return false.)
      return false;
    }
    // Got the lock, return true!
    return true;
#endif
  }

  // Milliseconds describes how long to wait (from the function invocation)
  // before returning.
  // Returns false if it was unable to acquire a lock, true otherwise.
  bool TimedWait(int milliseconds) {
#if FIREBASE_PLATFORM_WINDOWS
    return WaitForSingleObject(semaphore_, milliseconds) == 0;
#else  // not windows and not Apple - should be Linux or Android.
    timespec t = internal::MsToAbsoluteTimespec(milliseconds);
    while (true) {
      int result = sem_timedwait(semaphore_, &t);
      if (result == 0) {
        // Return success, since we successfully locked the semaphore.
        return true;
      }
      switch (errno) {
        case EINTR:
          // Restart the wait because we were woken up spuriously.
          continue;
        case ETIMEDOUT:
          // Return failure, since the timeout expired.
          return false;
        case EINVAL:
          assert("sem_timedwait() failed with EINVAL" == 0);
          return false;
        case EDEADLK:
          assert("sem_timedwait() failed with EDEADLK" == 0);
          return false;
        default:
          assert("sem_timedwait() failed with an unknown error" == 0);
          return false;
      }
    }
#endif
  }
#endif  // FIREBASE_PLATFORM_OSX || FIREBASE_PLATFORM_IOS ||
        // FIREBASE_PLATFORM_TVOS

 private:
#if FIREBASE_PLATFORM_OSX || FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
  // Opaque dispatch_semaphore_t handle managed in semaphore_apple.cc so this
  // header keeps an identical layout and ABI across C++ (.cc) and ARC/MRC
  // Objective-C++ (.mm) translation units.
  void* semaphore_;
#elif FIREBASE_PLATFORM_WINDOWS
  HANDLE semaphore_;
#else
  sem_t* semaphore_;
  // On non-Apple POSIX systems, we keep our own sem_t object.
  sem_t semaphore_value_;
#endif
};

// NOLINTNEXTLINE - allow namespace overridden
}  // namespace firebase

#endif  // FIREBASE_APP_SRC_SEMAPHORE_H_
