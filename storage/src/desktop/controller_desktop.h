// Copyright 2017 Google LLC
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

#ifndef FIREBASE_STORAGE_SRC_DESKTOP_CONTROLLER_DESKTOP_H_
#define FIREBASE_STORAGE_SRC_DESKTOP_CONTROLLER_DESKTOP_H_

#include <cstdint>
#include <memory>

#include "storage/src/include/firebase/storage/controller.h"
#include "storage/src/include/firebase/storage/storage_reference.h"

namespace firebase {
namespace storage {
namespace internal {

struct ControllerState;

class ControllerInternal {
 public:
  ControllerInternal();
  explicit ControllerInternal(std::shared_ptr<ControllerState> state);
  ~ControllerInternal();

  ControllerInternal(const ControllerInternal& other);
  ControllerInternal& operator=(const ControllerInternal& other);

  // Pauses the operation currently in progress.
  bool Pause();

  // Resumes the operation that is paused.
  bool Resume();

  // Cancels the operation currently in progress.
  bool Cancel();

  // Returns true if the operation is paused.
  bool is_paused() const;

  // Returns the number of bytes transferred so far.
  int64_t bytes_transferred() const;

  // Returns the total bytes to be transferred.
  int64_t total_byte_count() const;

  // Returns the StorageReference associated with this Controller.
  StorageReference GetReference() const;

  // Returns whether this controller is associated with an active operation.
  bool is_valid() const;

  // Constructs a public Controller wrapping a shared ControllerState.
  static Controller Wrap(std::shared_ptr<ControllerState> state);

  // Rebinds a caller-supplied Controller to a fresh ControllerState without
  // affecting existing copies of that Controller.
  static void Bind(Controller* controller_out,
                   std::shared_ptr<ControllerState> state);

 private:
  std::shared_ptr<ControllerState> state_;
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_DESKTOP_CONTROLLER_DESKTOP_H_
