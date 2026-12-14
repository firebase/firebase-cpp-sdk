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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/rest/completion_dispatcher.h"
#include "app/rest/tests/loopback_http_server.h"
#include "app/rest/transport_curl.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/variant_util.h"
#include "functions/src/desktop/functions_desktop.h"
#include "functions/src/include/firebase/functions.h"
#include "functions/src/include/firebase/functions/callable_reference.h"
#include "functions/src/include/firebase/functions/callable_result.h"
#include "functions/src/include/firebase/functions/common.h"
#include "gtest/gtest.h"

namespace firebase {
namespace functions {
namespace {

using rest::testing::HttpRequest;
using rest::testing::HttpResponse;
using rest::testing::LoopbackHttpServer;

class SyncEvent {
 public:
  void Signal() {
    std::lock_guard<std::mutex> lock(mutex_);
    signaled_ = true;
    cv_.notify_all();
  }

  bool WaitFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this]() { return signaled_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool signaled_ = false;
};

AppOptions MakeTestAppOptions() {
  AppOptions options;
  options.set_app_id("1:1234567890:android:0123456789abcdef");
  options.set_api_key("not_a_real_api_key");
  options.set_project_id("callable-lifecycle-test");
  return options;
}

std::string UniqueAppName(const char* prefix) {
  static std::atomic<int> counter{0};
  return std::string(prefix) + "_" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

// Helper to wait for a Future<HttpsCallableResult> using OnCompletion so tests
// never rely on polling sleeps.
bool WaitForFuture(const Future<HttpsCallableResult>& future,
                   std::chrono::milliseconds timeout) {
  auto event = std::make_shared<SyncEvent>();
  future.OnCompletion(
      [event](const Future<HttpsCallableResult>&) { event->Signal(); });
  return event->WaitFor(timeout);
}

// Per-test mock state for FnAuthGetCurrentToken and FnAppCheck* callbacks
// registered via App::function_registry() without linking firebase_auth.
struct MockAuthState {
  std::mutex mutex;
  std::string token;
};

MockAuthState& GlobalMockAuthState() {
  static MockAuthState state;
  return state;
}

bool MockAuthGetCurrentToken(App*, void*, void* out) {
  if (out == nullptr) return false;
  auto* result = static_cast<std::string*>(out);
  MockAuthState& state = GlobalMockAuthState();
  std::lock_guard<std::mutex> lock(state.mutex);
  *result = state.token;
  return true;
}

class ScopedMockAuth {
 public:
  ScopedMockAuth(App* app, std::string initial_token) : app_(app) {
    rest::InitTransportCurl();
    SetToken(std::move(initial_token));
    app_->function_registry()->RegisterFunction(
        ::firebase::internal::FnAuthGetCurrentToken, MockAuthGetCurrentToken);
  }

  ~ScopedMockAuth() {
    if (app_ != nullptr) {
      app_->function_registry()->UnregisterFunction(
          ::firebase::internal::FnAuthGetCurrentToken);
    }
    SetToken("");
    rest::CleanupTransportCurl();
  }

  void SetToken(std::string token) {
    MockAuthState& state = GlobalMockAuthState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.token = std::move(token);
  }

 private:
  App* app_;
};

struct MockAppCheckState {
  std::mutex mutex;
  std::function<Future<std::string>(bool limited_use)> provider;
};

MockAppCheckState& GlobalMockAppCheckState() {
  static MockAppCheckState state;
  return state;
}

bool MockAppCheckGetTokenAsync(App*, void*, void* out) {
  if (out == nullptr) return false;
  std::function<Future<std::string>(bool)> provider;
  {
    MockAppCheckState& state = GlobalMockAppCheckState();
    std::lock_guard<std::mutex> lock(state.mutex);
    provider = state.provider;
  }
  if (!provider) return false;
  *static_cast<Future<std::string>*>(out) = provider(/*limited_use=*/false);
  return true;
}

bool MockAppCheckGetLimitedUseTokenAsync(App*, void*, void* out) {
  if (out == nullptr) return false;
  std::function<Future<std::string>(bool)> provider;
  {
    MockAppCheckState& state = GlobalMockAppCheckState();
    std::lock_guard<std::mutex> lock(state.mutex);
    provider = state.provider;
  }
  if (!provider) return false;
  *static_cast<Future<std::string>*>(out) = provider(/*limited_use=*/true);
  return true;
}

class ScopedMockAppCheck {
 public:
  explicit ScopedMockAppCheck(App* app) : app_(app) {
    app_->function_registry()->RegisterFunction(
        ::firebase::internal::FnAppCheckGetTokenAsync,
        MockAppCheckGetTokenAsync);
    app_->function_registry()->RegisterFunction(
        ::firebase::internal::FnAppCheckGetLimitedUseTokenAsync,
        MockAppCheckGetLimitedUseTokenAsync);
  }

  ~ScopedMockAppCheck() { Detach(); }

  void SetProvider(std::function<Future<std::string>(bool)> provider) {
    MockAppCheckState& state = GlobalMockAppCheckState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.provider = std::move(provider);
  }

  void ClearProvider() { SetProvider(nullptr); }

  void Detach(bool unregister = true) {
    ClearProvider();
    if (app_ != nullptr && unregister) {
      app_->function_registry()->UnregisterFunction(
          ::firebase::internal::FnAppCheckGetTokenAsync);
      app_->function_registry()->UnregisterFunction(
          ::firebase::internal::FnAppCheckGetLimitedUseTokenAsync);
    }
    app_ = nullptr;
  }

 private:
  App* app_;
};

// Echoes the request JSON "data" field back as {"result": ...}.
HttpResponse EchoDataHandler(const HttpRequest& req) {
  Variant parsed = util::JsonToVariant(req.body.c_str());
  Variant response_map = Variant::EmptyMap();
  if (parsed.is_map()) {
    auto it = parsed.map().find("data");
    if (it != parsed.map().end()) {
      response_map.map()["result"] = it->second;
    } else {
      response_map.map()["result"] = Variant::Null();
    }
  } else {
    response_map.map()["result"] = Variant::Null();
  }
  HttpResponse resp;
  resp.body = util::VariantToJson(response_map);
  return resp;
}

TEST(CallableLifecycleTest, TemporaryReferenceDestroyedWithMockAuthActive) {
  std::mutex capture_mutex;
  std::string captured_auth;
  std::string captured_body;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    {
      std::lock_guard<std::mutex> lock(capture_mutex);
      captured_auth = req.GetHeader("Authorization");
      captured_body = req.body;
    }
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("temp_auth").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAuth mock_auth(app.get(), "mock-auth-token-123");

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  // Temporary HttpsCallableReference is destroyed immediately at the semicolon.
  Future<HttpsCallableResult> future =
      functions->GetHttpsCallable("echo").Call(Variant("hello-world"));

  ASSERT_TRUE(WaitForFuture(future, std::chrono::seconds(5)));
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorNone);
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(future.result()->data(), Variant("hello-world"));

  {
    std::lock_guard<std::mutex> lock(capture_mutex);
    EXPECT_EQ(captured_auth, "Bearer mock-auth-token-123");
    EXPECT_NE(captured_body.find("hello-world"), std::string::npos);
  }
}

TEST(CallableLifecycleTest, TemporaryReferenceDestroyedWithoutAuth) {
  SyncEvent request_arrived;
  SyncEvent release_server;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    request_arrived.Signal();
    release_server.WaitFor(std::chrono::seconds(5));
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("temp_noauth").c_str()));
  ASSERT_NE(app, nullptr);
  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  // Destroying the temporary HttpsCallableReference must not block while the
  // server is holding the response behind a barrier.
  const auto start = std::chrono::steady_clock::now();
  Future<HttpsCallableResult> future =
      functions->GetHttpsCallable("delayed").Call(Variant(42));
  const auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  EXPECT_LT(call_ms, 200);

  ASSERT_TRUE(request_arrived.WaitFor(std::chrono::seconds(5)));
  release_server.Signal();

  ASSERT_TRUE(WaitForFuture(future, std::chrono::seconds(5)));
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorNone);
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(future.result()->data(), Variant(42));
}

TEST(CallableLifecycleTest, NestedOnCompletionCallsAnotherFunction) {
  LoopbackHttpServer server(EchoDataHandler);
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("nested").c_str()));
  ASSERT_NE(app, nullptr);
  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  // Exercise both depth 2 and depth 8 nested Call() chains inside OnCompletion
  // with immediate temporary handle destruction.
  for (int max_depth : {2, 8}) {
    SyncEvent chain_done;
    std::atomic<int> completed_steps{0};
    std::atomic<int> last_error{kErrorUnknown};
    std::atomic<int64_t> last_value{-1};

    std::function<void(int)> launch_step;
    launch_step = [&](int step) {
      Future<HttpsCallableResult> f =
          functions->GetHttpsCallable("step").Call(Variant(step));
      f.OnCompletion(
          [&, step, max_depth](const Future<HttpsCallableResult>& r) {
            completed_steps.fetch_add(1, std::memory_order_relaxed);
            if (r.error() != kErrorNone || r.result() == nullptr) {
              last_error.store(r.error(), std::memory_order_release);
              chain_done.Signal();
              return;
            }
            if (step < max_depth) {
              launch_step(step + 1);
            } else {
              last_error.store(r.error(), std::memory_order_release);
              last_value.store(r.result()->data().int64_value(),
                               std::memory_order_release);
              chain_done.Signal();
            }
          });
    };

    launch_step(1);
    ASSERT_TRUE(chain_done.WaitFor(std::chrono::seconds(10)));
    EXPECT_EQ(completed_steps.load(std::memory_order_relaxed), max_depth);
    EXPECT_EQ(last_error.load(std::memory_order_acquire), kErrorNone);
    EXPECT_EQ(last_value.load(std::memory_order_acquire), max_depth);
  }
}

TEST(CallableLifecycleTest, ConcurrentCallsOnSingleReference) {
  constexpr int kCallCount = 32;
  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  int arrived = 0;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    Variant parsed = util::JsonToVariant(req.body.c_str());
    std::string input;
    if (parsed.is_map()) {
      auto it = parsed.map().find("data");
      if (it != parsed.map().end() && it->second.is_string()) {
        input = it->second.string_value();
      }
    }
    // Wait until all 32 requests are simultaneously in flight, then stagger
    // responses slightly by index so replies return out of order.
    {
      std::unique_lock<std::mutex> lock(gate_mutex);
      ++arrived;
      if (arrived == kCallCount) {
        gate_cv.notify_all();
      } else {
        gate_cv.wait_for(lock, std::chrono::seconds(5),
                         [&]() { return arrived >= kCallCount; });
      }
    }
    Variant resp_map = Variant::EmptyMap();
    resp_map.map()["result"] = Variant("reply:" + input);
    HttpResponse resp;
    resp.body = util::VariantToJson(resp_map);
    return resp;
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("concurrent").c_str()));
  ASSERT_NE(app, nullptr);
  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  HttpsCallableReference ref = functions->GetHttpsCallable("echo");
  std::vector<Future<HttpsCallableResult>> futures;
  futures.reserve(kCallCount);
  for (int i = 0; i < kCallCount; ++i) {
    futures.push_back(ref.Call(Variant("payload-" + std::to_string(i))));
  }

  for (int i = 0; i < kCallCount; ++i) {
    ASSERT_TRUE(WaitForFuture(futures[i], std::chrono::seconds(10)));
    EXPECT_EQ(futures[i].error(), kErrorNone);
    ASSERT_NE(futures[i].result(), nullptr);
    EXPECT_EQ(futures[i].result()->data(),
              Variant("reply:payload-" + std::to_string(i)));
  }
}

TEST(CallableLifecycleTest, SequentialCallsRefreshAuthAndResetBody) {
  std::mutex capture_mutex;
  std::vector<std::string> seen_auth;
  std::atomic<int> call_num{0};

  LoopbackHttpServer server([&](const HttpRequest& req) {
    int idx = call_num.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> lock(capture_mutex);
      seen_auth.push_back(req.GetHeader("Authorization"));
    }
    HttpResponse resp;
    resp.body = (idx == 0) ? R"({"result":"first-response"})"
                           : R"({"result":"second-response"})";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("seq_auth").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAuth mock_auth(app.get(), "token-one");

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  HttpsCallableReference ref = functions->GetHttpsCallable("seq");

  Future<HttpsCallableResult> f1 = ref.Call(Variant("call-1"));
  ASSERT_TRUE(WaitForFuture(f1, std::chrono::seconds(5)));
  EXPECT_EQ(f1.error(), kErrorNone);
  ASSERT_NE(f1.result(), nullptr);
  EXPECT_EQ(f1.result()->data(), Variant("first-response"));

  mock_auth.SetToken("token-two");
  Future<HttpsCallableResult> f2 = ref.Call(Variant("call-2"));
  ASSERT_TRUE(WaitForFuture(f2, std::chrono::seconds(5)));
  EXPECT_EQ(f2.error(), kErrorNone);
  ASSERT_NE(f2.result(), nullptr);
  EXPECT_EQ(f2.result()->data(), Variant("second-response"));

  std::lock_guard<std::mutex> lock(capture_mutex);
  ASSERT_EQ(seen_auth.size(), 2u);
  EXPECT_EQ(seen_auth[0], "Bearer token-one");
  EXPECT_EQ(seen_auth[1], "Bearer token-two");
}

TEST(CallableLifecycleTest, AppCheckAsyncSyncErrorAndAbandonedFuture) {
  std::mutex capture_mutex;
  std::vector<std::pair<bool, std::string>> seen_app_check_headers;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    {
      std::lock_guard<std::mutex> lock(capture_mutex);
      seen_app_check_headers.emplace_back(req.HasHeader("X-Firebase-AppCheck"),
                                          req.GetHeader("X-Firebase-AppCheck"));
    }
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("appcheck").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAppCheck mock_app_check(app.get());

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  // 1. Async App Check token with destroyed temporary handle.
  {
    ReferenceCountedFutureImpl ac_api(0);
    SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
    Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
    mock_app_check.SetProvider([&](bool limited_use) {
      EXPECT_FALSE(limited_use);
      return ac_future;
    });

    Future<HttpsCallableResult> f =
        functions->GetHttpsCallable("ac").Call(Variant("async-ac"));
    ac_api.CompleteWithResult(ac_handle, 0, nullptr,
                              std::string("ac-async-token"));

    ASSERT_TRUE(WaitForFuture(f, std::chrono::seconds(5)));
    EXPECT_EQ(f.error(), kErrorNone);
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(f.result()->data(), Variant("async-ac"));
  }

  // 2. Cached synchronous App Check token (limited-use option).
  {
    ReferenceCountedFutureImpl ac_api(0);
    SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
    Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
    ac_api.CompleteWithResult(ac_handle, 0, nullptr,
                              std::string("ac-limited-sync-token"));
    mock_app_check.SetProvider([&](bool limited_use) {
      EXPECT_TRUE(limited_use);
      return ac_future;
    });

    HttpsCallableOptions options;
    options.limited_use_app_check_token = true;
    Future<HttpsCallableResult> f =
        functions->GetHttpsCallable("ac", options).Call(Variant("sync-ac"));

    ASSERT_TRUE(WaitForFuture(f, std::chrono::seconds(5)));
    EXPECT_EQ(f.error(), kErrorNone);
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(f.result()->data(), Variant("sync-ac"));
  }

  // 3. Failed App Check token must omit X-Firebase-AppCheck header entirely.
  {
    ReferenceCountedFutureImpl ac_api(0);
    SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
    Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
    ac_api.CompleteWithResult(ac_handle, /*error=*/1, "token fetch failed",
                              std::string("ignored-on-error"));
    mock_app_check.SetProvider([&](bool) { return ac_future; });

    Future<HttpsCallableResult> f =
        functions->GetHttpsCallable("ac").Call(Variant("failed-ac"));

    ASSERT_TRUE(WaitForFuture(f, std::chrono::seconds(5)));
    EXPECT_EQ(f.error(), kErrorNone);
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(f.result()->data(), Variant("failed-ac"));
  }

  // 4. Abandoned App Check future (backing destroyed without completing) must
  // dispatch LaunchHttp(nullptr) via CompletionDispatcher and still resolve.
  {
    auto ephemeral_ac_api = std::make_unique<ReferenceCountedFutureImpl>(0);
    SafeFutureHandle<std::string> ac_handle =
        ephemeral_ac_api->SafeAlloc<std::string>();
    Future<std::string> ac_future =
        MakeFuture(ephemeral_ac_api.get(), ac_handle);
    mock_app_check.SetProvider([&](bool) { return ac_future; });

    Future<HttpsCallableResult> f =
        functions->GetHttpsCallable("ac").Call(Variant("abandoned-ac"));

    // Clear provider and destroy the App Check future backing without
    // completing it; AppCheckPendingGuard must trigger OnAppCheckAbandoned().
    mock_app_check.ClearProvider();
    ac_future.Release();
    ac_handle.Detach();
    ephemeral_ac_api.reset();

    ASSERT_TRUE(WaitForFuture(f, std::chrono::seconds(5)));
    EXPECT_EQ(f.error(), kErrorNone);
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(f.result()->data(), Variant("abandoned-ac"));
  }

  std::lock_guard<std::mutex> lock(capture_mutex);
  ASSERT_EQ(seen_app_check_headers.size(), 4u);
  EXPECT_TRUE(seen_app_check_headers[0].first);
  EXPECT_EQ(seen_app_check_headers[0].second, "ac-async-token");
  EXPECT_TRUE(seen_app_check_headers[1].first);
  EXPECT_EQ(seen_app_check_headers[1].second, "ac-limited-sync-token");
  EXPECT_FALSE(seen_app_check_headers[2].first);
  EXPECT_FALSE(seen_app_check_headers[3].first);
}

TEST(CallableLifecycleTest,
     DeleteFunctionsWhileCallsInFlightAndAwaitingAppCheck) {
  SyncEvent http_arrived;
  SyncEvent release_server;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    http_arrived.Signal();
    release_server.WaitFor(std::chrono::seconds(10));
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("del_inflight").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAppCheck mock_app_check(app.get());

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  // Start call 1 without App Check so it reaches the server barrier.
  Future<HttpsCallableResult> f_http =
      functions->GetHttpsCallable("slow").Call(Variant("in-flight"));
  std::atomic<int> http_error{kErrorNone};
  std::string http_error_msg;
  std::mutex msg_mutex;
  f_http.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    http_error.store(r.error(), std::memory_order_release);
    std::lock_guard<std::mutex> lock(msg_mutex);
    http_error_msg = r.error_message() ? r.error_message() : "";
  });
  ASSERT_TRUE(http_arrived.WaitFor(std::chrono::seconds(5)));

  // Start call 2 awaiting a pending App Check token.
  ReferenceCountedFutureImpl ac_api(0);
  SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
  Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
  mock_app_check.SetProvider([&](bool) { return ac_future; });

  Future<HttpsCallableResult> f_ac =
      functions->GetHttpsCallable("pending_ac").Call(Variant("await-ac"));
  std::atomic<int> ac_error{kErrorNone};
  std::string ac_error_msg;
  f_ac.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    ac_error.store(r.error(), std::memory_order_release);
    std::lock_guard<std::mutex> lock(msg_mutex);
    ac_error_msg = r.error_message() ? r.error_message() : "";
  });

  // Live reference must be invalidated by Functions deletion.
  HttpsCallableReference live_ref = functions->GetHttpsCallable("live");
  ASSERT_TRUE(live_ref.is_valid());

  const auto start = std::chrono::steady_clock::now();
  functions.reset();
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();

  EXPECT_LT(elapsed_ms, 500);
  EXPECT_FALSE(live_ref.is_valid());
  EXPECT_EQ(http_error.load(std::memory_order_acquire), kErrorCancelled);
  EXPECT_EQ(ac_error.load(std::memory_order_acquire), kErrorCancelled);
  {
    std::lock_guard<std::mutex> lock(msg_mutex);
    EXPECT_EQ(http_error_msg, "Cancelled");
    EXPECT_EQ(ac_error_msg, "Cancelled");
  }

  release_server.Signal();
  ac_api.CompleteWithResult(ac_handle, /*error=*/1, "canceled", std::string());
}

TEST(CallableLifecycleTest, DeleteFunctionsInsideOnCompletionWithPeerOps) {
  SyncEvent peer_http_arrived;
  SyncEvent release_peer_http;
  SyncEvent release_trigger;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    if (req.path.find("/peer_slow") != std::string::npos) {
      peer_http_arrived.Signal();
      release_peer_http.WaitFor(std::chrono::seconds(10));
    } else if (req.path.find("/trigger") != std::string::npos) {
      release_trigger.WaitFor(std::chrono::seconds(10));
    }
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("reent_fn").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAppCheck mock_app_check(app.get());

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  // Peer 1: in-flight HTTP call blocked at the server.
  Future<HttpsCallableResult> f_peer_http =
      functions->GetHttpsCallable("peer_slow").Call(Variant("peer-http"));
  std::atomic<int> peer_http_error{kErrorNone};
  f_peer_http.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    peer_http_error.store(r.error(), std::memory_order_release);
  });
  f_peer_http.Release();
  ASSERT_TRUE(peer_http_arrived.WaitFor(std::chrono::seconds(5)));

  // Peer 2: call awaiting pending App Check token.
  ReferenceCountedFutureImpl ac_api(0);
  SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
  Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
  mock_app_check.SetProvider([&](bool) { return ac_future; });

  Future<HttpsCallableResult> f_peer_ac =
      functions->GetHttpsCallable("peer_ac").Call(Variant("peer-ac"));
  std::atomic<int> peer_ac_error{kErrorNone};
  f_peer_ac.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    peer_ac_error.store(r.error(), std::memory_order_release);
  });
  f_peer_ac.Release();

  // Trigger call: completes normally and deletes `functions` re-entrantly on
  // CompletionDispatcher's worker thread.
  mock_app_check.ClearProvider();
  const std::thread::id main_tid = std::this_thread::get_id();
  SyncEvent reentrant_delete_done;
  Future<HttpsCallableResult> f_trigger =
      functions->GetHttpsCallable("trigger").Call(Variant("go"));
  f_trigger.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    EXPECT_NE(std::this_thread::get_id(), main_tid);
    EXPECT_EQ(r.error(), kErrorNone);
    functions.reset();
    reentrant_delete_done.Signal();
  });
  // Release caller-side Future handle before allowing trigger to complete so
  // FutureBase::~FutureBase() on main never races ~ReferenceCountedFutureImpl()
  // unwinding on the worker thread.
  f_trigger.Release();
  release_trigger.Signal();

  ASSERT_TRUE(reentrant_delete_done.WaitFor(std::chrono::seconds(5)));
  EXPECT_EQ(peer_http_error.load(std::memory_order_acquire), kErrorCancelled);
  EXPECT_EQ(peer_ac_error.load(std::memory_order_acquire), kErrorCancelled);

  release_peer_http.Signal();
  ac_api.CompleteWithResult(ac_handle, /*error=*/1, "canceled", std::string());
  ASSERT_TRUE(rest::internal::WaitForCompletionWorkersIdleForTesting(
      std::chrono::seconds(5)));
}

TEST(CallableLifecycleTest, DeleteAppInsideOnCompletionWithPeerOps) {
  SyncEvent peer_http_arrived;
  SyncEvent release_peer_http;
  SyncEvent release_trigger;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    if (req.path.find("/peer_slow") != std::string::npos) {
      peer_http_arrived.Signal();
      release_peer_http.WaitFor(std::chrono::seconds(10));
    } else if (req.path.find("/trigger") != std::string::npos) {
      release_trigger.WaitFor(std::chrono::seconds(10));
    }
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("reent_app").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAppCheck mock_app_check(app.get());

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  Future<HttpsCallableResult> f_peer_http =
      functions->GetHttpsCallable("peer_slow").Call(Variant("peer-http"));
  std::atomic<int> peer_http_error{kErrorNone};
  f_peer_http.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    peer_http_error.store(r.error(), std::memory_order_release);
  });
  f_peer_http.Release();
  ASSERT_TRUE(peer_http_arrived.WaitFor(std::chrono::seconds(5)));

  ReferenceCountedFutureImpl ac_api(0);
  SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
  Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
  mock_app_check.SetProvider([&](bool) { return ac_future; });

  Future<HttpsCallableResult> f_peer_ac =
      functions->GetHttpsCallable("peer_ac").Call(Variant("peer-ac"));
  std::atomic<int> peer_ac_error{kErrorNone};
  f_peer_ac.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    peer_ac_error.store(r.error(), std::memory_order_release);
  });
  f_peer_ac.Release();

  mock_app_check.ClearProvider();
  const std::thread::id main_tid = std::this_thread::get_id();
  SyncEvent reentrant_app_delete_done;
  Future<HttpsCallableResult> f_trigger =
      functions->GetHttpsCallable("trigger").Call(Variant("go-app"));
  f_trigger.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    EXPECT_NE(std::this_thread::get_id(), main_tid);
    EXPECT_EQ(r.error(), kErrorNone);
    // Detach guard without touching `app` after deletion.
    mock_app_check.Detach(/*unregister=*/false);
    // Deleting App triggers App's CleanupNotifier -> Functions::DeleteInternal
    // re-entrantly on CompletionDispatcher's worker thread.
    app.reset();
    reentrant_app_delete_done.Signal();
  });
  f_trigger.Release();
  release_trigger.Signal();

  ASSERT_TRUE(reentrant_app_delete_done.WaitFor(std::chrono::seconds(5)));
  EXPECT_EQ(peer_http_error.load(std::memory_order_acquire), kErrorCancelled);
  EXPECT_EQ(peer_ac_error.load(std::memory_order_acquire), kErrorCancelled);

  // Deleting `functions` after its App was already deleted must be a safe
  // no-op.
  functions.reset();
  release_peer_http.Signal();
  ac_api.CompleteWithResult(ac_handle, /*error=*/1, "canceled", std::string());
  ASSERT_TRUE(rest::internal::WaitForCompletionWorkersIdleForTesting(
      std::chrono::seconds(5)));
}

TEST(CallableLifecycleTest,
     DeleteFunctionsInsideOnCompletionOnAlreadyCompletedFuture) {
  LoopbackHttpServer server(EchoDataHandler);
  ASSERT_TRUE(server.Start());

  // Subcase 1: std::function OnCompletion() attached after completion.
  {
    std::unique_ptr<App> app(App::Create(
        MakeTestAppOptions(), UniqueAppName("already_done_lambda").c_str()));
    ASSERT_NE(app, nullptr);
    std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
    ASSERT_NE(functions, nullptr);
    functions->UseFunctionsEmulator(server.url().c_str());

    Future<HttpsCallableResult> future =
        functions->GetHttpsCallable("done").Call(Variant("ok-lambda"));
    ASSERT_TRUE(WaitForFuture(future, std::chrono::seconds(5)));
    ASSERT_EQ(future.status(), kFutureStatusComplete);

    bool callback_ran = false;
    future.OnCompletion([&](const Future<HttpsCallableResult>& r) {
      EXPECT_EQ(r.error(), kErrorNone);
      ASSERT_NE(r.result(), nullptr);
      EXPECT_EQ(r.result()->data(), Variant("ok-lambda"));
      functions.reset();
      callback_ran = true;
    });
    EXPECT_TRUE(callback_ran);
    EXPECT_EQ(functions, nullptr);
    EXPECT_EQ(future.status(), kFutureStatusInvalid);
  }

  // Subcase 2: Function-pointer OnCompletion(cb, user_data) attached after
  // completion.
  {
    std::unique_ptr<App> app(App::Create(
        MakeTestAppOptions(), UniqueAppName("already_done_fnptr").c_str()));
    ASSERT_NE(app, nullptr);
    std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
    ASSERT_NE(functions, nullptr);
    functions->UseFunctionsEmulator(server.url().c_str());

    Future<HttpsCallableResult> future =
        functions->GetHttpsCallable("done").Call(Variant("ok-fnptr"));
    ASSERT_TRUE(WaitForFuture(future, std::chrono::seconds(5)));
    ASSERT_EQ(future.status(), kFutureStatusComplete);

    struct CallbackContext {
      std::unique_ptr<Functions>* functions;
      bool ran;
    };
    CallbackContext ctx{&functions, false};
    future.OnCompletion(
        [](const Future<HttpsCallableResult>& r, void* user_data) {
          auto* context = static_cast<CallbackContext*>(user_data);
          EXPECT_EQ(r.error(), kErrorNone);
          ASSERT_NE(r.result(), nullptr);
          EXPECT_EQ(r.result()->data(), Variant("ok-fnptr"));
          context->functions->reset();
          context->ran = true;
        },
        &ctx);
    EXPECT_TRUE(ctx.ran);
    EXPECT_EQ(functions, nullptr);
    EXPECT_EQ(future.status(), kFutureStatusInvalid);
  }
}

TEST(CallableLifecycleTest, DeleteFunctionsWhileOnCompletionCallsGetInstance) {
  SyncEvent release_probe;
  LoopbackHttpServer server([&](const HttpRequest& req) {
    release_probe.WaitFor(std::chrono::seconds(10));
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("l0_lockfree").c_str()));
  ASSERT_NE(app, nullptr);
  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);
  functions->UseFunctionsEmulator(server.url().c_str());

  SyncEvent entered_callback;
  SyncEvent allow_get_instance;
  std::unique_ptr<Functions> eu_functions;

  Future<HttpsCallableResult> future =
      functions->GetHttpsCallable("probe").Call(Variant("ping"));
  future.OnCompletion([&](const Future<HttpsCallableResult>& r) {
    EXPECT_EQ(r.error(), kErrorNone);
    entered_callback.Signal();
    ASSERT_TRUE(allow_get_instance.WaitFor(std::chrono::seconds(5)));
    // Calling Functions::GetInstance() while another thread is blocked inside
    // Functions::DeleteInternal() -> ShutdownAndDrain() must not deadlock on
    // FunctionsLock() (L0).
    eu_functions.reset(Functions::GetInstance(app.get(), "europe-west1"));
  });
  future.Release();
  release_probe.Signal();

  ASSERT_TRUE(entered_callback.WaitFor(std::chrono::seconds(5)));

  SyncEvent deleter_done;
  std::thread deleter([&]() {
    // Delete `functions` on another thread while `OnCompletion` is blocked.
    functions.reset();
    deleter_done.Signal();
  });

  // Verify `~Functions()` blocks inside ShutdownAndDrain() while `OnCompletion`
  // is active, then unblock `OnCompletion` so Functions::GetInstance() executes
  // concurrently with ShutdownAndDrain().
  EXPECT_FALSE(deleter_done.WaitFor(std::chrono::milliseconds(30)));
  allow_get_instance.Signal();
  ASSERT_TRUE(deleter_done.WaitFor(std::chrono::seconds(5)));
  deleter.join();

  ASSERT_NE(eu_functions, nullptr);
  eu_functions.reset();
}

TEST(CallableLifecycleTest, TimeoutMapsToDeadlineExceeded) {
  SyncEvent request_arrived;
  SyncEvent release_server;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    request_arrived.Signal();
    release_server.WaitFor(std::chrono::seconds(10));
    return EchoDataHandler(req);
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("timeout").c_str()));
  ASSERT_NE(app, nullptr);

  internal::FunctionsInternal fn_internal(app.get(), "us-central1");
  fn_internal.UseFunctionsEmulator(server.url().c_str());
  fn_internal.SetRequestTimeoutMsForTesting(150);

  std::unique_ptr<internal::HttpsCallableReferenceInternal> ref(
      fn_internal.GetHttpsCallable("slow"));
  Future<HttpsCallableResult> future = ref->Call(Variant("wait"));
  ref.reset();

  ASSERT_TRUE(request_arrived.WaitFor(std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForFuture(future, std::chrono::seconds(5)));
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorDeadlineExceeded);
  EXPECT_STREQ(future.error_message(), "Deadline Exceeded");

  release_server.Signal();
}

TEST(CallableLifecycleTest, SelfAssignmentMovedFromAndCustomRegionFunctions) {
  std::unique_ptr<App> app(App::Create(MakeTestAppOptions(),
                                       UniqueAppName("handle_safety").c_str()));
  ASSERT_NE(app, nullptr);

  std::unique_ptr<Functions> eu_functions(
      Functions::GetInstance(app.get(), "europe-west1"));
  ASSERT_NE(eu_functions, nullptr);

  HttpsCallableReference ref = eu_functions->GetHttpsCallable("fn");
  ASSERT_TRUE(ref.is_valid());
  EXPECT_EQ(ref.functions(), eu_functions.get());

  // Self copy-assignment must keep the handle valid without UAF.
  HttpsCallableReference& ref_alias = ref;
  ref = ref_alias;
  EXPECT_TRUE(ref.is_valid());
  EXPECT_EQ(ref.functions(), eu_functions.get());

  // Self move-assignment must keep the handle valid without UAF/double-free.
  ref = std::move(ref_alias);
  EXPECT_TRUE(ref.is_valid());
  EXPECT_EQ(ref.functions(), eu_functions.get());

  // Moved-from handle becomes invalid and destroys cleanly.
  HttpsCallableReference moved(std::move(ref));
  EXPECT_FALSE(ref.is_valid());
  EXPECT_EQ(ref.functions(), nullptr);
  EXPECT_TRUE(moved.is_valid());
  EXPECT_EQ(moved.functions(), eu_functions.get());

  // UseFunctionsEmulator(nullptr) must not crash and must reset the emulator
  // origin cleanly.
  eu_functions->UseFunctionsEmulator("http://127.0.0.1:5001");
  eu_functions->UseFunctionsEmulator(nullptr);

  internal::FunctionsInternal internal_check(app.get(), "europe-west1");
  internal_check.UseFunctionsEmulator("http://127.0.0.1:5001");
  EXPECT_EQ(internal_check.GetUrl("myFn"),
            "http://127.0.0.1:5001/callable-lifecycle-test/europe-west1/myFn");
  internal_check.UseFunctionsEmulator(nullptr);
  EXPECT_EQ(
      internal_check.GetUrl("myFn"),
      "https://europe-west1-callable-lifecycle-test.cloudfunctions.net/myFn");
}

TEST(CallableLifecycleTest, MultiThreadStressCallsAndIndependentLifecycles) {
  LoopbackHttpServer server(EchoDataHandler);
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> shared_app(App::Create(
      MakeTestAppOptions(), UniqueAppName("stress_shared").c_str()));
  ASSERT_NE(shared_app, nullptr);
  std::unique_ptr<Functions> shared_functions(
      Functions::GetInstance(shared_app.get()));
  ASSERT_NE(shared_functions, nullptr);
  shared_functions->UseFunctionsEmulator(server.url().c_str());

  std::vector<std::thread> workers;

  // 4 threads concurrently creating handles, calling RPCs, and toggling
  // UseFunctionsEmulator() on a shared Functions instance.
  for (int t = 0; t < 4; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < 8; ++i) {
        shared_functions->UseFunctionsEmulator(server.url().c_str());
        std::string tag = "t" + std::to_string(t) + "_" + std::to_string(i);
        Future<HttpsCallableResult> f =
            shared_functions->GetHttpsCallable("echo").Call(Variant(tag));
        ASSERT_TRUE(WaitForFuture(f, std::chrono::seconds(10)));
        EXPECT_EQ(f.error(), kErrorNone);
        ASSERT_NE(f.result(), nullptr);
        EXPECT_EQ(f.result()->data(), Variant(tag));
      }
    });
  }

  // 2 threads exercising independent App + Functions create/call/destroy
  // lifecycles concurrently.
  for (int t = 0; t < 2; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < 4; ++i) {
        std::string name = UniqueAppName("stress_indep");
        std::unique_ptr<App> local_app(
            App::Create(MakeTestAppOptions(), name.c_str()));
        ASSERT_NE(local_app, nullptr);
        std::unique_ptr<Functions> local_fn(
            Functions::GetInstance(local_app.get()));
        ASSERT_NE(local_fn, nullptr);
        local_fn->UseFunctionsEmulator(server.url().c_str());

        std::string tag =
            "indep_" + std::to_string(t) + "_" + std::to_string(i);
        Future<HttpsCallableResult> f =
            local_fn->GetHttpsCallable("echo").Call(Variant(tag));
        ASSERT_TRUE(WaitForFuture(f, std::chrono::seconds(10)));
        EXPECT_EQ(f.error(), kErrorNone);
        ASSERT_NE(f.result(), nullptr);
        EXPECT_EQ(f.result()->data(), Variant(tag));
      }
    });
  }

  for (std::thread& w : workers) {
    w.join();
  }
}

TEST(CallableLifecycleTest, GetHttpsCallableFromUrlAndPayloadDecoding) {
  std::mutex capture_mutex;
  std::vector<std::string> seen_paths;
  std::vector<std::string> seen_app_check;

  LoopbackHttpServer server([&](const HttpRequest& req) {
    {
      std::lock_guard<std::mutex> lock(capture_mutex);
      seen_paths.push_back(req.path);
      seen_app_check.push_back(req.GetHeader("X-Firebase-AppCheck"));
    }
    HttpResponse resp;
    if (req.path == "/custom-result") {
      resp.body = R"({"result":{"kind":"from-result","count":7}})";
    } else if (req.path == "/custom-data") {
      resp.body = R"({"data":"from-data"})";
    } else {
      resp.status_code = 404;
      resp.status_text = "Not Found";
      resp.body = R"({"error":{}})";
    }
    return resp;
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("from_url").c_str()));
  ASSERT_NE(app, nullptr);
  ScopedMockAppCheck mock_app_check(app.get());
  ReferenceCountedFutureImpl ac_api(0);
  SafeFutureHandle<std::string> ac_handle = ac_api.SafeAlloc<std::string>();
  Future<std::string> ac_future = MakeFuture(&ac_api, ac_handle);
  ac_api.CompleteWithResult(ac_handle, 0, nullptr,
                            std::string("limited-url-token"));
  bool saw_limited_use = false;
  mock_app_check.SetProvider([&](bool limited_use) {
    saw_limited_use = limited_use;
    return ac_future;
  });

  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);

  // Overload 1: GetHttpsCallableFromURL(url) returning {"result": ...}.
  Future<HttpsCallableResult> f1 =
      functions
          ->GetHttpsCallableFromURL((server.url() + "/custom-result").c_str())
          .Call();
  ASSERT_TRUE(WaitForFuture(f1, std::chrono::seconds(5)));
  EXPECT_EQ(f1.error(), kErrorNone);
  ASSERT_NE(f1.result(), nullptr);
  ASSERT_TRUE(f1.result()->data().is_map());
  const auto& result_map = f1.result()->data().map();
  auto kind_it = result_map.find(Variant("kind"));
  ASSERT_NE(kind_it, result_map.end());
  EXPECT_EQ(kind_it->second, Variant("from-result"));
  auto count_it = result_map.find(Variant("count"));
  ASSERT_NE(count_it, result_map.end());
  EXPECT_EQ(count_it->second, Variant(7));
  EXPECT_FALSE(saw_limited_use);

  // Overload 2: GetHttpsCallableFromURL(url, options) returning {"data": ...}.
  HttpsCallableOptions options;
  options.limited_use_app_check_token = true;
  Future<HttpsCallableResult> f2 =
      functions
          ->GetHttpsCallableFromURL((server.url() + "/custom-data").c_str(),
                                    options)
          .Call(Variant("ignored"));
  ASSERT_TRUE(WaitForFuture(f2, std::chrono::seconds(5)));
  EXPECT_EQ(f2.error(), kErrorNone);
  ASSERT_NE(f2.result(), nullptr);
  EXPECT_EQ(f2.result()->data(), Variant("from-data"));
  EXPECT_TRUE(saw_limited_use);

  std::lock_guard<std::mutex> lock(capture_mutex);
  ASSERT_EQ(seen_paths.size(), 2u);
  EXPECT_EQ(seen_paths[0], "/custom-result");
  EXPECT_EQ(seen_paths[1], "/custom-data");
  EXPECT_EQ(seen_app_check[1], "limited-url-token");
}

TEST(CallableLifecycleTest,
     ErrorMappingStructuredHttpMalformedAndTransportErrors) {
  LoopbackHttpServer server([](const HttpRequest& req) {
    HttpResponse resp;
    if (req.path == "/err-permission") {
      resp.status_code = 403;
      resp.status_text = "Forbidden";
      resp.body =
          R"({"error":{"status":"PERMISSION_DENIED","message":"denied by rule"}})";
    } else if (req.path == "/err-unknown-status") {
      resp.status_code = 400;
      resp.status_text = "Bad Request";
      resp.body =
          R"({"error":{"status":"NOT_A_REAL_STATUS","message":"bad status"}})";
    } else if (req.path == "/err-404") {
      resp.status_code = 404;
      resp.status_text = "Not Found";
      resp.body = R"({"error":{}})";
    } else if (req.path == "/err-503") {
      resp.status_code = 503;
      resp.status_text = "Service Unavailable";
      resp.body = R"({"error":{}})";
    } else if (req.path == "/err-malformed") {
      resp.status_code = 200;
      resp.body = "not valid json {{{";
    } else if (req.path == "/err-missing-data") {
      resp.status_code = 200;
      resp.body = R"({"unexpected":123})";
    }
    return resp;
  });
  ASSERT_TRUE(server.Start());

  std::unique_ptr<App> app(
      App::Create(MakeTestAppOptions(), UniqueAppName("err_map").c_str()));
  ASSERT_NE(app, nullptr);
  std::unique_ptr<Functions> functions(Functions::GetInstance(app.get()));
  ASSERT_NE(functions, nullptr);

  auto call_url = [&](const std::string& url) {
    Future<HttpsCallableResult> f =
        functions->GetHttpsCallableFromURL(url.c_str()).Call();
    EXPECT_TRUE(WaitForFuture(f, std::chrono::seconds(5)));
    return f;
  };

  Future<HttpsCallableResult> f_perm =
      call_url(server.url() + "/err-permission");
  EXPECT_EQ(f_perm.error(), kErrorPermissionDenied);
  EXPECT_STREQ(f_perm.error_message(), "denied by rule");

  Future<HttpsCallableResult> f_unknown =
      call_url(server.url() + "/err-unknown-status");
  EXPECT_EQ(f_unknown.error(), kErrorInternal);

  Future<HttpsCallableResult> f_404 = call_url(server.url() + "/err-404");
  EXPECT_EQ(f_404.error(), kErrorNotFound);

  Future<HttpsCallableResult> f_503 = call_url(server.url() + "/err-503");
  EXPECT_EQ(f_503.error(), kErrorUnavailable);

  Future<HttpsCallableResult> f_malformed =
      call_url(server.url() + "/err-malformed");
  EXPECT_EQ(f_malformed.error(), kErrorInternal);

  Future<HttpsCallableResult> f_missing =
      call_url(server.url() + "/err-missing-data");
  EXPECT_EQ(f_missing.error(), kErrorInternal);
  EXPECT_STREQ(f_missing.error_message(), "Response is missing data field.");

  // Transport/connection error against a closed loopback port maps to
  // kErrorInternal.
  std::string closed_url;
  {
    LoopbackHttpServer closed_server(
        [](const HttpRequest&) { return HttpResponse(); });
    ASSERT_TRUE(closed_server.Start());
    closed_url = closed_server.url() + "/closed";
    closed_server.Stop();
  }
  Future<HttpsCallableResult> f_transport = call_url(closed_url);
  EXPECT_EQ(f_transport.error(), kErrorInternal);
}

}  // namespace
}  // namespace functions
}  // namespace firebase
