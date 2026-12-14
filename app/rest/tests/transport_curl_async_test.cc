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
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/rest/controller_curl.h"
#include "app/rest/request.h"
#include "app/rest/response.h"
#include "app/rest/tests/loopback_http_server.h"
#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "gtest/gtest.h"

namespace firebase {
namespace rest {
namespace {

using testing::HttpRequest;
using testing::HttpResponse;
using testing::LoopbackHttpServer;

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

class ScopeExit {
 public:
  explicit ScopeExit(std::function<void()> fn) : fn_(std::move(fn)) {}
  ~ScopeExit() {
    if (fn_) {
      fn_();
    }
  }
  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;
  void Dismiss() { fn_ = nullptr; }

 private:
  std::function<void()> fn_;
};

class TrackingRequest : public Request {
 public:
  std::function<void()> on_completed;
  std::function<void()> on_failed;

  void MarkCompleted() override {
    Request::MarkCompleted();
    completed_tid_ = std::this_thread::get_id();
    mark_completed_called_.store(true, std::memory_order_release);
    if (on_completed) {
      on_completed();
    }
  }

  void MarkFailed() override {
    Request::MarkFailed();
    failed_tid_ = std::this_thread::get_id();
    mark_failed_called_.store(true, std::memory_order_release);
    if (on_failed) {
      on_failed();
    }
  }

  bool mark_completed_called() const {
    return mark_completed_called_.load(std::memory_order_acquire);
  }
  bool mark_failed_called() const {
    return mark_failed_called_.load(std::memory_order_acquire);
  }
  std::thread::id completed_tid() const { return completed_tid_; }
  std::thread::id failed_tid() const { return failed_tid_; }

 private:
  std::atomic<bool> mark_completed_called_{false};
  std::atomic<bool> mark_failed_called_{false};
  std::thread::id completed_tid_;
  std::thread::id failed_tid_;
};

class TrackingResponse : public Response {
 public:
  std::function<void()> on_body;
  std::function<void()> on_completed;
  std::function<void()> on_failed;

  bool ProcessBody(const char* buffer, size_t length) override {
    body_tid_ = std::this_thread::get_id();
    if (on_body) {
      on_body();
    }
    return Response::ProcessBody(buffer, length);
  }

  void MarkCompleted() override {
    Response::MarkCompleted();
    completed_tid_ = std::this_thread::get_id();
    mark_completed_called_.store(true, std::memory_order_release);
    if (on_completed) {
      on_completed();
    }
    done_event_.Signal();
  }

  void MarkFailed() override {
    Response::MarkFailed();
    failed_tid_ = std::this_thread::get_id();
    mark_failed_called_.store(true, std::memory_order_release);
    if (on_failed) {
      on_failed();
    }
    done_event_.Signal();
  }

  bool WaitForDone(std::chrono::milliseconds timeout) {
    return done_event_.WaitFor(timeout);
  }

  bool mark_completed_called() const {
    return mark_completed_called_.load(std::memory_order_acquire);
  }
  bool mark_failed_called() const {
    return mark_failed_called_.load(std::memory_order_acquire);
  }
  std::thread::id body_tid() const { return body_tid_; }
  std::thread::id completed_tid() const { return completed_tid_; }
  std::thread::id failed_tid() const { return failed_tid_; }

 private:
  SyncEvent done_event_;
  std::atomic<bool> mark_completed_called_{false};
  std::atomic<bool> mark_failed_called_{false};
  std::thread::id body_tid_;
  std::thread::id completed_tid_;
  std::thread::id failed_tid_;
};

class TransportCurlAsyncTest : public ::testing::Test {
 protected:
  void SetUp() override { InitTransportCurl(); }
  void TearDown() override { CleanupTransportCurl(); }
};

TEST_F(TransportCurlAsyncTest, SyncPerformRunsMarkCompletedOnCallerThread) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = R"({"ok":true})";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  std::vector<std::string> order;
  TrackingRequest request;
  request.set_url((server.url() + "/sync").c_str());
  request.set_method(util::kGet);
  request.on_completed = [&]() { order.push_back("request"); };

  TrackingResponse response;
  response.on_completed = [&]() { order.push_back("response"); };

  TransportCurl transport;
  transport.set_is_async(false);
  const std::thread::id caller_tid = std::this_thread::get_id();

  transport.Perform(&request, &response, nullptr);

  EXPECT_TRUE(request.mark_completed_called());
  EXPECT_TRUE(response.mark_completed_called());
  EXPECT_EQ(request.completed_tid(), caller_tid);
  EXPECT_EQ(response.completed_tid(), caller_tid);
  EXPECT_NE(response.body_tid(), caller_tid);
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], "request");
  EXPECT_EQ(order[1], "response");
  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_STREQ(response.GetBody(), R"({"ok":true})");
}

TEST_F(TransportCurlAsyncTest, AsyncPerformRunsMarkCompletedOffCurlThread) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = R"({"mode":"async"})";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  std::mutex order_mutex;
  std::vector<std::string> order;
  TrackingRequest request;
  request.set_url((server.url() + "/async").c_str());
  request.set_method(util::kGet);
  request.on_completed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("request");
  };

  TrackingResponse response;
  response.on_completed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("response");
  };

  TransportCurl transport;
  transport.set_is_async(true);
  const std::thread::id caller_tid = std::this_thread::get_id();

  transport.Perform(&request, &response, nullptr);
  ASSERT_TRUE(response.WaitForDone(std::chrono::seconds(5)));

  EXPECT_TRUE(request.mark_completed_called());
  EXPECT_TRUE(response.mark_completed_called());
  EXPECT_NE(response.completed_tid(), caller_tid);
  EXPECT_NE(response.completed_tid(), response.body_tid());
  EXPECT_EQ(request.completed_tid(), response.completed_tid());
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], "request");
  EXPECT_EQ(order[1], "response");
  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_STREQ(response.GetBody(), R"({"mode":"async"})");
}

TEST_F(TransportCurlAsyncTest, AsyncCompletionIssuesNestedSyncAndAsyncPerform) {
  LoopbackHttpServer server([](const HttpRequest& req) {
    HttpResponse resp;
    resp.body = "reply:" + req.path;
    return resp;
  });
  ASSERT_TRUE(server.Start());

  TrackingRequest outer_req;
  outer_req.set_url((server.url() + "/outer").c_str());
  outer_req.set_method(util::kGet);

  TrackingRequest nested_async_req;
  nested_async_req.set_url((server.url() + "/nested-async").c_str());
  nested_async_req.set_method(util::kGet);
  TrackingResponse nested_async_resp;
  TransportCurl nested_async_transport;
  nested_async_transport.set_is_async(true);

  std::atomic<int> nested_sync_status{0};
  std::string nested_sync_body;

  TrackingResponse outer_resp;
  outer_resp.on_completed = [&]() {
    // Nested synchronous transfer inside async MarkCompleted() must succeed
    // without deadlocking on CurlThread.
    TrackingRequest nested_sync_req;
    nested_sync_req.set_url((server.url() + "/nested-sync").c_str());
    nested_sync_req.set_method(util::kGet);
    TrackingResponse nested_sync_resp;
    TransportCurl nested_sync_transport;
    nested_sync_transport.set_is_async(false);
    nested_sync_transport.Perform(&nested_sync_req, &nested_sync_resp, nullptr);
    nested_sync_status.store(nested_sync_resp.status(),
                             std::memory_order_release);
    nested_sync_body = nested_sync_resp.GetBody();

    // Nested asynchronous transfer inside async MarkCompleted() must also
    // complete cleanly on CompletionDispatcher.
    nested_async_transport.Perform(&nested_async_req, &nested_async_resp,
                                   nullptr);
  };

  TransportCurl outer_transport;
  outer_transport.set_is_async(true);
  outer_transport.Perform(&outer_req, &outer_resp, nullptr);

  ASSERT_TRUE(outer_resp.WaitForDone(std::chrono::seconds(5)));
  ASSERT_TRUE(nested_async_resp.WaitForDone(std::chrono::seconds(5)));

  EXPECT_EQ(nested_sync_status.load(std::memory_order_acquire),
            util::HttpSuccess);
  EXPECT_EQ(nested_sync_body, "reply:/nested-sync");
  EXPECT_EQ(nested_async_resp.status(), util::HttpSuccess);
  EXPECT_STREQ(nested_async_resp.GetBody(), "reply:/nested-async");
}

TEST_F(TransportCurlAsyncTest, CancelWhileQueuedDeliversMarkFailed) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = "payload";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  // Deterministically park CurlThread inside blocker_resp.ProcessBody() so the
  // second transfer remains queued in action_data_queue_ when Cancel() runs.
  SyncEvent curl_thread_parked;
  SyncEvent release_curl_thread;
  std::atomic<bool> parked_once{false};

  TrackingRequest blocker_req;
  blocker_req.set_url((server.url() + "/blocker").c_str());
  blocker_req.set_method(util::kGet);
  TrackingResponse blocker_resp;
  blocker_resp.on_body = [&]() {
    if (!parked_once.exchange(true, std::memory_order_acq_rel)) {
      curl_thread_parked.Signal();
      ASSERT_TRUE(release_curl_thread.WaitFor(std::chrono::seconds(5)));
    }
  };

  TransportCurl blocker_transport;
  blocker_transport.set_is_async(true);
  ScopeExit release_curl_guard([&]() {
    release_curl_thread.Signal();
    blocker_resp.WaitForDone(std::chrono::seconds(5));
  });
  blocker_transport.Perform(&blocker_req, &blocker_resp, nullptr);
  ASSERT_TRUE(curl_thread_parked.WaitFor(std::chrono::seconds(5)));

  std::mutex order_mutex;
  std::vector<std::string> order;
  TrackingRequest queued_req;
  queued_req.set_url((server.url() + "/queued").c_str());
  queued_req.set_method(util::kGet);
  queued_req.on_failed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("request");
  };

  TrackingResponse queued_resp;
  queued_resp.on_failed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("response");
  };

  TransportCurl queued_transport;
  queued_transport.set_is_async(true);
  flatbuffers::unique_ptr<Controller> queued_controller;
  queued_transport.Perform(&queued_req, &queued_resp, &queued_controller);
  ASSERT_NE(queued_controller, nullptr);

  EXPECT_TRUE(queued_controller->Cancel());
  // Cancel completion must run on CompletionDispatcher even while CurlThread is
  // still parked inside blocker_resp.ProcessBody().
  ASSERT_TRUE(queued_resp.WaitForDone(std::chrono::seconds(5)));

  EXPECT_TRUE(queued_req.mark_failed_called());
  EXPECT_TRUE(queued_resp.mark_failed_called());
  EXPECT_EQ(queued_resp.status(), util::HttpNoContent);
  EXPECT_NE(queued_resp.failed_tid(), blocker_resp.body_tid());
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], "request");
  EXPECT_EQ(order[1], "response");

  release_curl_thread.Signal();
  ASSERT_TRUE(blocker_resp.WaitForDone(std::chrono::seconds(5)));
  release_curl_guard.Dismiss();
}

TEST_F(TransportCurlAsyncTest, CancelWhileActiveAbortsSlowTransferPromptly) {
  SyncEvent request_arrived;
  SyncEvent release_server;
  LoopbackHttpServer server([&](const HttpRequest&) {
    request_arrived.Signal();
    release_server.WaitFor(std::chrono::seconds(10));
    HttpResponse resp;
    resp.body = "too-late";
    return resp;
  });
  ASSERT_TRUE(server.Start());
  ScopeExit release_server_guard([&]() { release_server.Signal(); });

  std::mutex order_mutex;
  std::vector<std::string> order;
  TrackingRequest request;
  request.set_url((server.url() + "/slow").c_str());
  request.set_method(util::kGet);
  request.on_failed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("request");
  };

  TrackingResponse response;
  response.on_failed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("response");
  };

  TransportCurl transport;
  transport.set_is_async(true);
  flatbuffers::unique_ptr<Controller> controller;
  transport.Perform(&request, &response, &controller);
  ASSERT_NE(controller, nullptr);
  ASSERT_TRUE(request_arrived.WaitFor(std::chrono::seconds(5)));

  const auto cancel_start = std::chrono::steady_clock::now();
  EXPECT_TRUE(controller->Cancel());
  ASSERT_TRUE(response.WaitForDone(std::chrono::seconds(5)));
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - cancel_start)
                              .count();

  EXPECT_LT(elapsed_ms, 200);
  EXPECT_TRUE(request.mark_failed_called());
  EXPECT_TRUE(response.mark_failed_called());
  EXPECT_EQ(response.status(), util::HttpNoContent);
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], "request");
  EXPECT_EQ(order[1], "response");

  release_server.Signal();
  release_server_guard.Dismiss();
}

TEST_F(TransportCurlAsyncTest,
       SetupFailurePreservesSdkErrorCodeWithoutCancellationStatus) {
  std::mutex order_mutex;
  std::vector<std::string> order;
  TrackingRequest request;
  request.set_url("http://127.0.0.1:1/unused");
  request.set_method(util::kGet);
  // Negative CURLOPT_TIMEOUT_MS fails curl_easy_setopt with
  // CURLE_BAD_FUNCTION_ARGUMENT during PerformBackground() setup.
  request.options().timeout_ms = -1;
  request.on_failed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("request");
  };

  TrackingResponse response;
  response.on_failed = [&]() {
    std::lock_guard<std::mutex> lock(order_mutex);
    order.push_back("response");
  };

  TransportCurl transport;
  transport.set_is_async(true);
  transport.Perform(&request, &response, nullptr);
  ASSERT_TRUE(response.WaitForDone(std::chrono::seconds(5)));

  EXPECT_TRUE(request.mark_failed_called());
  EXPECT_TRUE(response.mark_failed_called());
  EXPECT_NE(response.sdk_error_code(), 0);
  EXPECT_EQ(response.status(), util::HttpInvalid);
  EXPECT_NE(response.status(), util::HttpNoContent);
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], "request");
  EXPECT_EQ(order[1], "response");
}

TEST_F(TransportCurlAsyncTest,
       DestroyTransportWaitsForCurlIoAndSkipsQueuedCompletion) {
  SyncEvent second_request_served;
  LoopbackHttpServer server([&](const HttpRequest& req) {
    HttpResponse resp;
    resp.body = "ok:" + req.path;
    if (req.path == "/second") {
      second_request_served.Signal();
    }
    return resp;
  });
  ASSERT_TRUE(server.Start());

  // Hold the single CompletionDispatcher worker thread inside transfer A's
  // callback so transfer B's completion stays queued behind it.
  SyncEvent worker_blocked;
  SyncEvent release_worker;
  TrackingRequest req_a;
  req_a.set_url((server.url() + "/first").c_str());
  req_a.set_method(util::kGet);
  TrackingResponse resp_a;
  resp_a.on_completed = [&]() {
    worker_blocked.Signal();
    ASSERT_TRUE(release_worker.WaitFor(std::chrono::seconds(5)));
  };
  TransportCurl transport_a;
  transport_a.set_is_async(true);
  // Ensure worker_blocked is always released even if an ASSERT_* returns early.
  ScopeExit release_worker_guard([&]() {
    release_worker.Signal();
    resp_a.WaitForDone(std::chrono::seconds(5));
  });
  transport_a.Perform(&req_a, &resp_a, nullptr);
  ASSERT_TRUE(worker_blocked.WaitFor(std::chrono::seconds(5)));

  // Heap-allocate transfer B so ASan detects any UAF if its queued completion
  // mistakenly touches request/response after TransportCurl destruction.
  std::atomic<bool> b_completion_ran{false};
  SyncEvent b_body_received;
  {
    auto req_b = std::make_unique<TrackingRequest>();
    req_b->set_url((server.url() + "/second").c_str());
    req_b->set_method(util::kGet);
    req_b->on_completed = [&]() {
      b_completion_ran.store(true, std::memory_order_release);
    };
    req_b->on_failed = [&]() {
      b_completion_ran.store(true, std::memory_order_release);
    };

    auto resp_b = std::make_unique<TrackingResponse>();
    resp_b->on_body = [&]() { b_body_received.Signal(); };
    resp_b->on_completed = [&]() {
      b_completion_ran.store(true, std::memory_order_release);
    };
    resp_b->on_failed = [&]() {
      b_completion_ran.store(true, std::memory_order_release);
    };

    auto transport_b = std::make_unique<TransportCurl>();
    transport_b->set_is_async(true);
    transport_b->Perform(req_b.get(), resp_b.get(), nullptr);

    ASSERT_TRUE(second_request_served.WaitFor(std::chrono::seconds(5)));
    ASSERT_TRUE(b_body_received.WaitFor(std::chrono::seconds(5)));

    // Destroying transport_b while worker_blocked is STILL held must wait only
    // for CurlThread I/O and return promptly without deadlocking on the worker.
    const auto destroy_start = std::chrono::steady_clock::now();
    transport_b.reset();
    resp_b.reset();
    req_b.reset();
    const auto destroy_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - destroy_start)
            .count();
    EXPECT_LT(destroy_ms, 500);
  }

  release_worker.Signal();
  ASSERT_TRUE(resp_a.WaitForDone(std::chrono::seconds(5)));
  release_worker_guard.Dismiss();

  // Enqueue a fence transfer C to prove CompletionDispatcher drained past B's
  // skipped task cleanly.
  TrackingRequest req_c;
  req_c.set_url((server.url() + "/third").c_str());
  req_c.set_method(util::kGet);
  TrackingResponse resp_c;
  TransportCurl transport_c;
  transport_c.set_is_async(true);
  transport_c.Perform(&req_c, &resp_c, nullptr);
  ASSERT_TRUE(resp_c.WaitForDone(std::chrono::seconds(5)));

  EXPECT_FALSE(b_completion_ran.load(std::memory_order_acquire));
}

TEST_F(TransportCurlAsyncTest,
       DestroyTransportWaitsForInProgressAsyncCompletion) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = "in-progress-body";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  SyncEvent entered_completion;
  SyncEvent release_completion;
  SyncEvent destroyer_done;
  std::atomic<bool> completion_finished{false};

  auto req_b = std::make_unique<TrackingRequest>();
  req_b->set_url((server.url() + "/in-progress").c_str());
  req_b->set_method(util::kGet);

  auto resp_b = std::make_unique<TrackingResponse>();
  TrackingRequest* req_ptr = req_b.get();
  TrackingResponse* resp_ptr = resp_b.get();
  resp_b->on_completed = [&]() {
    entered_completion.Signal();
    ASSERT_TRUE(release_completion.WaitFor(std::chrono::seconds(5)));
    // Access request and response after the destroyer thread has started
    // ~TransportCurl(); ASan/TSan would flag any premature destruction.
    EXPECT_TRUE(req_ptr->completed());
    EXPECT_EQ(resp_ptr->status(), util::HttpSuccess);
    EXPECT_STREQ(resp_ptr->GetBody(), "in-progress-body");
    completion_finished.store(true, std::memory_order_release);
  };

  auto transport_b = std::make_unique<TransportCurl>();
  transport_b->set_is_async(true);
  ScopeExit release_guard([&]() { release_completion.Signal(); });

  transport_b->Perform(req_b.get(), resp_b.get(), nullptr);
  ASSERT_TRUE(entered_completion.WaitFor(std::chrono::seconds(5)));

  std::thread destroyer([&]() {
    // ~TransportCurl() must wait for the in-progress async completion on the
    // worker thread before allowing resp_b and req_b to be destroyed.
    transport_b.reset();
    resp_b.reset();
    req_b.reset();
    destroyer_done.Signal();
  });

  EXPECT_FALSE(destroyer_done.WaitFor(std::chrono::milliseconds(30)));
  release_completion.Signal();
  release_guard.Dismiss();

  ASSERT_TRUE(destroyer_done.WaitFor(std::chrono::seconds(5)));
  destroyer.join();
  EXPECT_TRUE(completion_finished.load(std::memory_order_acquire));
}

TEST_F(TransportCurlAsyncTest, DestroyTransportInsideOwnAsyncMarkCompleted) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = "self-delete";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  TrackingRequest request;
  request.set_url((server.url() + "/self-delete").c_str());
  request.set_method(util::kGet);

  auto transport = std::make_unique<TransportCurl>();
  transport->set_is_async(true);

  TrackingResponse response;
  response.on_completed = [&]() { transport.reset(); };

  transport->Perform(&request, &response, nullptr);
  ASSERT_TRUE(response.WaitForDone(std::chrono::seconds(5)));

  EXPECT_EQ(transport, nullptr);
  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_STREQ(response.GetBody(), "self-delete");
}

TEST_F(TransportCurlAsyncTest, DestroyTransportInsideOwnSyncMarkCompleted) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = "self-delete-sync";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  TrackingRequest request;
  request.set_url((server.url() + "/self-delete-sync").c_str());
  request.set_method(util::kGet);

  auto transport = std::make_unique<TransportCurl>();
  transport->set_is_async(false);

  TrackingResponse response;
  response.on_completed = [&]() { transport.reset(); };

  transport->Perform(&request, &response, nullptr);

  EXPECT_EQ(transport, nullptr);
  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_STREQ(response.GetBody(), "self-delete-sync");
}

TEST(TransportCurlStandaloneTest,
     CleanupTransportCurlAllowsReentrantInitInDrainingCallback) {
  LoopbackHttpServer server([](const HttpRequest&) {
    HttpResponse resp;
    resp.body = "reentrant-init";
    return resp;
  });
  ASSERT_TRUE(server.Start());

  InitTransportCurl();
  ScopeExit cleanup_guard([]() { CleanupTransportCurl(); });

  SyncEvent callback_ready_for_cleanup;
  SyncEvent main_entering_cleanup;
  std::atomic<bool> reentrant_init_completed{false};
  ScopeExit unblock_guard([&]() { main_entering_cleanup.Signal(); });

  TrackingRequest request;
  request.set_url((server.url() + "/drain").c_str());
  request.set_method(util::kGet);

  auto transport = std::make_unique<TransportCurl>();
  transport->set_is_async(true);

  TrackingResponse response;
  response.on_completed = [&]() {
    // Drop TransportCurl's reference to CurlRuntime so RuntimeRegistry holds
    // the sole remaining reference; this verifies CompletionDispatcher closures
    // never capture std::shared_ptr<CurlRuntime>.
    transport.reset();
    callback_ready_for_cleanup.Signal();

    ASSERT_TRUE(main_entering_cleanup.WaitFor(std::chrono::seconds(5)));
    // Wait deterministically until main has entered CleanupTransportCurl()
    // (dropping RuntimeRegistry::runtime to nullptr outside L4).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool observed_cleanup_in_progress = false;
    while (std::chrono::steady_clock::now() < deadline) {
      if (!internal::EnqueueCompletionTask([]() {})) {
        observed_cleanup_in_progress = true;
        break;
      }
      std::this_thread::yield();
    }
    ASSERT_TRUE(observed_cleanup_in_progress);

    // Re-entrant InitTransportCurl()/CleanupTransportCurl() must not deadlock
    // on RuntimeRegistry::mutex (L4).
    InitTransportCurl();
    CleanupTransportCurl();
    reentrant_init_completed.store(true, std::memory_order_release);
  };

  transport->Perform(&request, &response, nullptr);
  ASSERT_TRUE(callback_ready_for_cleanup.WaitFor(std::chrono::seconds(5)));

  main_entering_cleanup.Signal();
  unblock_guard.Dismiss();
  cleanup_guard.Dismiss();
  CleanupTransportCurl();

  EXPECT_TRUE(reentrant_init_completed.load(std::memory_order_acquire));
}

TEST_F(TransportCurlAsyncTest,
       ControllerCurlPauseResumeAndProgressOnLiveTransfer) {
  constexpr size_t kPayloadSize = 65536;
  const std::string payload(kPayloadSize, 'x');
  SyncEvent request_arrived;
  SyncEvent allow_send_body;

  LoopbackHttpServer server([&](const HttpRequest&) {
    request_arrived.Signal();
    allow_send_body.WaitFor(std::chrono::seconds(10));
    HttpResponse resp;
    resp.content_type = "application/octet-stream";
    resp.body = payload;
    return resp;
  });
  ASSERT_TRUE(server.Start());
  ScopeExit release_server_guard([&]() { allow_send_body.Signal(); });

  TrackingRequest request;
  request.set_url((server.url() + "/download").c_str());
  request.set_method(util::kGet);
  TrackingResponse response;

  TransportCurl transport;
  transport.set_is_async(true);
  flatbuffers::unique_ptr<Controller> controller;
  transport.Perform(&request, &response, &controller);
  ASSERT_NE(controller, nullptr);
  ASSERT_TRUE(request_arrived.WaitFor(std::chrono::seconds(5)));

  // Exercise Pause/IsPaused/Resume and duplicate-call guards on a live
  // transfer.
  EXPECT_FALSE(controller->IsPaused());
  EXPECT_TRUE(controller->Pause());
  EXPECT_TRUE(controller->IsPaused());
  EXPECT_FALSE(controller->Pause());
  EXPECT_TRUE(controller->Resume());
  EXPECT_FALSE(controller->IsPaused());
  EXPECT_FALSE(controller->Resume());

  // Exercise ControllerCurl move assignment including self-move assignment.
  ControllerCurl moved_ctrl(nullptr, nullptr);
  moved_ctrl = std::move(*static_cast<ControllerCurl*>(controller.get()));
  ControllerCurl& alias = moved_ctrl;
  moved_ctrl = std::move(alias);
  EXPECT_FALSE(controller->Pause());
  EXPECT_FALSE(controller->Cancel());

  allow_send_body.Signal();
  release_server_guard.Dismiss();
  ASSERT_TRUE(response.WaitForDone(std::chrono::seconds(5)));

  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_EQ(moved_ctrl.TransferSize(), static_cast<int64_t>(kPayloadSize));
  EXPECT_EQ(moved_ctrl.BytesTransferred(), static_cast<int64_t>(kPayloadSize));
  EXPECT_FLOAT_EQ(moved_ctrl.Progress(), 1.0f);

  // Post-completion control operations must all return false.
  EXPECT_FALSE(moved_ctrl.IsPaused());
  EXPECT_FALSE(moved_ctrl.Pause());
  EXPECT_FALSE(moved_ctrl.Resume());
  EXPECT_FALSE(moved_ctrl.Cancel());
}

TEST_F(TransportCurlAsyncTest, ControllerCurlMovedFromAndZeroSizeSafe) {
  auto state = std::make_shared<internal::ControllerState>(
      kTransferDirectionDownload, /*id=*/42);
  ControllerCurl controller(nullptr, state);
  EXPECT_FLOAT_EQ(controller.Progress(), 0.0f);
  EXPECT_EQ(controller.TransferSize(), 0);
  EXPECT_EQ(controller.BytesTransferred(), 0);

  state->UpdateTransferSize(-1);
  state->UpdateBytesTransferred(-1);
  EXPECT_EQ(controller.TransferSize(), 0);
  EXPECT_EQ(controller.BytesTransferred(), 0);

  state->UpdateTransferSize(100);
  state->UpdateBytesTransferred(25);
  EXPECT_FLOAT_EQ(controller.Progress(), 0.25f);

  ControllerCurl moved(std::move(controller));
  EXPECT_EQ(moved.TransferSize(), 100);
  EXPECT_EQ(moved.BytesTransferred(), 25);

  // Moved-from controller must guard against null state/transport safely.
  EXPECT_FALSE(controller.Pause());
  EXPECT_FALSE(controller.Resume());
  EXPECT_FALSE(controller.IsPaused());
  EXPECT_FALSE(controller.Cancel());
  EXPECT_EQ(controller.TransferSize(), 0);
  EXPECT_EQ(controller.BytesTransferred(), 0);
  EXPECT_FLOAT_EQ(controller.Progress(), 0.0f);
}

}  // namespace
}  // namespace rest
}  // namespace firebase
