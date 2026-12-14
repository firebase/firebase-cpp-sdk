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

#include "functions/src/desktop/functions_desktop.h"

#include <memory>
#include <mutex>
#include <string>

#include "app/rest/transport_curl.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/reference_counted_future_impl.h"
#include "functions/src/desktop/callable_reference_desktop.h"

namespace firebase {
namespace functions {
namespace internal {

FunctionsInternal::FunctionsInternal(App* app, const char* region)
    : app_(app),
      region_(region ? region : ""),
      future_impl_(new ReferenceCountedFutureImpl(0),
                   [](ReferenceCountedFutureImpl* impl) {
                     bool should_delete = false;
                     {
                       MutexLock lock(impl->mutex());
                       if (impl->IsRunningCallback()) {
                         impl->MarkOrphaned();
                       } else {
                         should_delete = true;
                       }
                     }
                     if (should_delete) {
                       delete impl;
                     }
                   }),
      coordinator_(std::make_shared<CallableOperationCoordinator>()) {
  rest::InitTransportCurl();
}

FunctionsInternal::~FunctionsInternal() {
  cleanup_.CleanupAll();
  coordinator_->ShutdownAndDrain();
  future_impl_.reset();
  rest::CleanupTransportCurl();
}

HttpsCallableReferenceInternal* FunctionsInternal::GetHttpsCallable(
    const char* name) const {
  return GetHttpsCallable(name, HttpsCallableOptions());
}

HttpsCallableReferenceInternal* FunctionsInternal::GetHttpsCallable(
    const char* name, const HttpsCallableOptions& options) const {
  return new HttpsCallableReferenceInternal(
      const_cast<FunctionsInternal*>(this), GetUrl(name).c_str(), options);
}

HttpsCallableReferenceInternal* FunctionsInternal::GetHttpsCallableFromURL(
    const char* url) const {
  return GetHttpsCallableFromURL(url, HttpsCallableOptions());
}

HttpsCallableReferenceInternal* FunctionsInternal::GetHttpsCallableFromURL(
    const char* url, const HttpsCallableOptions& options) const {
  return new HttpsCallableReferenceInternal(
      const_cast<FunctionsInternal*>(this), url, options);
}

std::string FunctionsInternal::GetUrl(const std::string& name) const {
  std::string emulator_origin;
  {
    std::lock_guard<std::mutex> lock(emulator_mutex_);
    emulator_origin = emulator_origin_;
  }
  std::string proj = app_->options().project_id();
  return emulator_origin.empty()
             ? "https://" + region_ + "-" + proj + ".cloudfunctions.net/" + name
             : emulator_origin + "/" + proj + "/" + region_ + "/" + name;
}

void FunctionsInternal::UseFunctionsEmulator(const char* origin) {
  std::lock_guard<std::mutex> lock(emulator_mutex_);
  emulator_origin_ = origin ? origin : "";
}

}  // namespace internal
}  // namespace functions
}  // namespace firebase
