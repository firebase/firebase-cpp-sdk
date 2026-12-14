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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/rest/controller_interface.h"
#include "app/rest/request.h"
#include "app/rest/response.h"
#include "app/rest/transport_interface.h"
#include "app/rest/util.h"
#include "app/src/function_registry.h"
#include "app/src/future_manager.h"
#include "app/src/include/firebase/app.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "flatbuffers/stl_emulation.h"
#include "gtest/gtest.h"
#include "storage/src/desktop/desktop_operation.h"
#include "storage/src/desktop/listener_desktop.h"
#include "storage/src/desktop/metadata_desktop.h"
#include "storage/src/desktop/storage_desktop.h"
#include "storage/src/desktop/storage_reference_desktop.h"
#include "storage/src/include/firebase/storage.h"
#include "storage/src/include/firebase/storage/common.h"
#include "storage/src/include/firebase/storage/controller.h"
#include "storage/src/include/firebase/storage/list_result.h"
#include "storage/src/include/firebase/storage/listener.h"
#include "storage/src/include/firebase/storage/metadata.h"
#include "storage/src/include/firebase/storage/storage_reference.h"

namespace firebase {
namespace storage {
namespace {

using internal::MetadataInternal;
using internal::StorageInternal;

struct RecordedRequest {
  std::string method;
  std::string url;
  std::string content_type;
  std::string app_check_token;
  std::string body;
};

struct ScriptedResponse {
  int status = 200;
  std::string body;
  bool send_content_length = true;
  std::string custom_content_length;
  bool latched = false;
  bool hold_after_first_chunk = false;
  size_t chunk_size = 0;  // 0 means send in one chunk.
  std::chrono::milliseconds chunk_delay{0};
  bool fail_transport = false;
};

class FakeServer;

struct FakeTransferState {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  bool cancelled = false;
  bool paused = false;
  bool released = false;
  bool queued_on_worker = false;
  bool aborted_during_io = false;

  rest::Request* request = nullptr;
  rest::Response* response = nullptr;
  ScriptedResponse script;
  RecordedRequest recorded;
};

class FakeController : public rest::Controller {
 public:
  FakeController(std::weak_ptr<FakeServer> server,
                 std::shared_ptr<FakeTransferState> transfer)
      : server_(std::move(server)), transfer_(std::move(transfer)) {}

  bool Pause() override {
    std::lock_guard<std::mutex> lock(transfer_->mutex);
    if (transfer_->done || transfer_->cancelled || transfer_->paused) {
      return false;
    }
    transfer_->paused = true;
    transfer_->cv.notify_all();
    return true;
  }

  bool Resume() override {
    std::lock_guard<std::mutex> lock(transfer_->mutex);
    if (transfer_->done || transfer_->cancelled || !transfer_->paused) {
      return false;
    }
    transfer_->paused = false;
    transfer_->cv.notify_all();
    return true;
  }

  bool Cancel() override;

  bool IsPaused() override {
    std::lock_guard<std::mutex> lock(transfer_->mutex);
    return transfer_->paused;
  }

  float Progress() override { return 0.0f; }
  int64_t TransferSize() override { return 0; }
  int64_t BytesTransferred() override { return 0; }

 private:
  std::weak_ptr<FakeServer> server_;
  std::shared_ptr<FakeTransferState> transfer_;
};

class FakeServer : public std::enable_shared_from_this<FakeServer> {
 public:
  using Handler = std::function<ScriptedResponse(const RecordedRequest&)>;

  explicit FakeServer(int worker_count = 4) {
    workers_.reserve(worker_count);
    for (int i = 0; i < worker_count; ++i) {
      workers_.emplace_back([this] { WorkerLoop(); });
    }
  }

  ~FakeServer() { Shutdown(); }

  void Shutdown() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) return;
      stopping_ = true;
      for (auto& t : latched_) {
        std::lock_guard<std::mutex> tlock(t->mutex);
        t->cancelled = true;
        t->cv.notify_all();
        if (!t->queued_on_worker) {
          t->queued_on_worker = true;
          ready_queue_.push_back(t);
        }
      }
      latched_.clear();
    }
    cv_.notify_all();
    for (auto& w : workers_) {
      if (w.joinable()) w.join();
    }
  }

  void SetHandler(Handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    handler_ = std::move(handler);
  }

  void StartTransfer(const std::shared_ptr<FakeTransferState>& transfer) {
    RecordedRequest req_info;
    req_info.method = transfer->request->options().method;
    req_info.url = transfer->request->options().url;
    const auto& headers = transfer->request->options().header;
    auto ct_it = headers.find("Content-Type");
    if (ct_it != headers.end()) req_info.content_type = ct_it->second;
    auto ac_it = headers.find("X-Firebase-AppCheck");
    if (ac_it != headers.end()) req_info.app_check_token = ac_it->second;
    req_info.body = transfer->request->options().post_fields;

    ScriptedResponse script;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      total_requests_++;
      if (handler_) {
        script = handler_(req_info);
      } else {
        script = DefaultResponse(req_info);
      }
      transfer->recorded = req_info;
      transfer->script = script;
      recorded_requests_.push_back(req_info);

      if (script.latched) {
        latched_.push_back(transfer);
      } else {
        transfer->queued_on_worker = true;
        ready_queue_.push_back(transfer);
      }
    }
    cv_.notify_all();
  }

  void NotifyCancel(const std::shared_ptr<FakeTransferState>& transfer) {
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto it = latched_.begin(); it != latched_.end(); ++it) {
        if (*it == transfer) {
          latched_.erase(it);
          break;
        }
      }
      std::lock_guard<std::mutex> tlock(transfer->mutex);
      if (!transfer->done && !transfer->queued_on_worker) {
        transfer->queued_on_worker = true;
        ready_queue_.push_back(transfer);
        wake = true;
      }
    }
    if (wake) cv_.notify_one();
  }

  void ReleaseAllLatched() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& t : latched_) {
        std::lock_guard<std::mutex> tlock(t->mutex);
        t->released = true;
        if (!t->queued_on_worker) {
          t->queued_on_worker = true;
          ready_queue_.push_back(t);
        }
        t->cv.notify_all();
      }
      latched_.clear();
    }
    cv_.notify_all();
  }

  void ReleaseLatchedCount(size_t count) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      size_t released = 0;
      while (!latched_.empty() && released < count) {
        auto t = latched_.front();
        latched_.pop_front();
        std::lock_guard<std::mutex> tlock(t->mutex);
        t->released = true;
        if (!t->queued_on_worker) {
          t->queued_on_worker = true;
          ready_queue_.push_back(t);
        }
        t->cv.notify_all();
        ++released;
      }
    }
    cv_.notify_all();
  }

  bool WaitForLatchedCount(
      size_t expected,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout,
                        [&] { return latched_.size() >= expected; });
  }

  bool WaitForRequestCount(
      size_t expected,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout,
                        [&] { return total_requests_ >= expected; });
  }

  size_t request_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_requests_;
  }

  std::vector<RecordedRequest> recorded_requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return recorded_requests_;
  }

  static ScriptedResponse DefaultResponse(const RecordedRequest& req) {
    ScriptedResponse resp;
    if (req.method == "DELETE") {
      resp.status = 204;
      resp.body = "";
      return resp;
    }
    if (req.url.find("?delimiter=/") != std::string::npos) {
      resp.status = 200;
      resp.body =
          "{\"prefixes\":[\"sub/\"],"
          "\"items\":[{\"name\":\"item.txt\"}],"
          "\"nextPageToken\":\"tok1\"}";
      return resp;
    }
    if (req.method == "GET" &&
        req.url.find("?alt=media") != std::string::npos) {
      resp.status = 200;
      resp.body = "hello-desktop-storage";
      return resp;
    }
    resp.status = 200;
    resp.body =
        "{\"bucket\":\"test-bucket\","
        "\"name\":\"path/file.txt\","
        "\"contentType\":\"text/plain\","
        "\"size\":\"21\","
        "\"downloadTokens\":\"tok-123\"}";
    return resp;
  }

 private:
  void ExecuteTransfer(const std::shared_ptr<FakeTransferState>& t) {
    bool cancelled = false;
    {
      std::lock_guard<std::mutex> lock(t->mutex);
      cancelled = t->cancelled;
    }

    auto wait_if_paused = [&]() -> bool {
      std::unique_lock<std::mutex> lock(t->mutex);
      t->cv.wait(lock, [&] { return !t->paused || t->cancelled; });
      return t->cancelled;
    };

    // If streaming upload (POST), read request body chunks via ReadBody().
    if (!cancelled && t->recorded.method == "POST") {
      const size_t step =
          t->script.chunk_size > 0 ? t->script.chunk_size : 4096;
      std::vector<char> buf(step);
      bool first_chunk_done = false;
      while (true) {
        if (wait_if_paused()) {
          cancelled = true;
          break;
        }
        bool abort_flag = false;
        size_t n = t->request->ReadBody(buf.data(), buf.size(), &abort_flag);
        if (abort_flag) {
          {
            std::lock_guard<std::mutex> lock(t->mutex);
            t->aborted_during_io = true;
          }
          cancelled = true;
          break;
        }
        if (n == 0) break;
        if (!first_chunk_done && t->script.hold_after_first_chunk) {
          first_chunk_done = true;
          std::unique_lock<std::mutex> lock(t->mutex);
          t->cv.wait(lock, [&] { return t->cancelled || t->released; });
          if (t->cancelled) {
            cancelled = true;
            break;
          }
        } else if (t->script.chunk_delay.count() > 0) {
          std::unique_lock<std::mutex> lock(t->mutex);
          t->cv.wait_for(lock, t->script.chunk_delay,
                         [&] { return t->cancelled; });
          if (t->cancelled) {
            cancelled = true;
            break;
          }
        }
      }
    }

    if (!cancelled && !t->script.fail_transport) {
      std::string status_line =
          "HTTP/1.1 " + std::to_string(t->script.status) + " OK\r\n";
      bool header_ok =
          t->response->ProcessHeader(status_line.data(), status_line.size());
      if (header_ok && !t->script.custom_content_length.empty()) {
        std::string cl_line =
            "Content-Length: " + t->script.custom_content_length + "\r\n";
        header_ok = t->response->ProcessHeader(cl_line.data(), cl_line.size());
      } else if (header_ok && t->script.send_content_length) {
        std::string cl_line =
            "Content-Length: " + std::to_string(t->script.body.size()) + "\r\n";
        header_ok = t->response->ProcessHeader(cl_line.data(), cl_line.size());
      }
      if (header_ok) {
        header_ok = t->response->ProcessHeader("\r\n", 2);
      }

      if (!header_ok) {
        cancelled = true;
      } else {
        const size_t total = t->script.body.size();
        const size_t step =
            t->script.chunk_size > 0 ? t->script.chunk_size : total;
        size_t offset = 0;
        bool first_chunk_done = false;
        while (offset < total) {
          if (wait_if_paused()) {
            cancelled = true;
            break;
          }
          const size_t chunk = std::min(step, total - offset);
          if (!t->response->ProcessBody(t->script.body.data() + offset,
                                        chunk)) {
            {
              std::lock_guard<std::mutex> lock(t->mutex);
              t->aborted_during_io = true;
            }
            cancelled = true;
            break;
          }
          offset += chunk;
          if (offset < total && !first_chunk_done &&
              t->script.hold_after_first_chunk) {
            first_chunk_done = true;
            std::unique_lock<std::mutex> lock(t->mutex);
            t->cv.wait(lock, [&] { return t->cancelled || t->released; });
            if (t->cancelled) {
              cancelled = true;
              break;
            }
          } else if (offset < total && t->script.chunk_delay.count() > 0) {
            std::unique_lock<std::mutex> lock(t->mutex);
            t->cv.wait_for(lock, t->script.chunk_delay,
                           [&] { return t->cancelled; });
            if (t->cancelled) {
              cancelled = true;
              break;
            }
          }
        }
      }
    }

    if (cancelled || t->script.fail_transport) {
      if (t->response->status() == 0) {
        t->response->set_status(rest::util::HttpNoContent);
      }
      t->request->MarkFailed();
      t->response->MarkFailed();
    } else {
      t->request->MarkCompleted();
      t->response->MarkCompleted();
    }

    {
      std::lock_guard<std::mutex> lock(t->mutex);
      t->done = true;
    }
    t->cv.notify_all();
  }

  void WorkerLoop() {
    while (true) {
      std::shared_ptr<FakeTransferState> next;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return stopping_ || !ready_queue_.empty(); });
        if (ready_queue_.empty()) {
          if (stopping_) break;
          continue;
        }
        next = std::move(ready_queue_.front());
        ready_queue_.pop_front();
      }
      if (next) {
        ExecuteTransfer(next);
      }
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool stopping_ = false;
  Handler handler_;
  size_t total_requests_ = 0;
  std::vector<RecordedRequest> recorded_requests_;
  std::deque<std::shared_ptr<FakeTransferState>> latched_;
  std::deque<std::shared_ptr<FakeTransferState>> ready_queue_;
  std::vector<std::thread> workers_;
};

bool FakeController::Cancel() {
  {
    std::lock_guard<std::mutex> lock(transfer_->mutex);
    if (transfer_->done) return false;
    transfer_->cancelled = true;
    transfer_->paused = false;
  }
  transfer_->cv.notify_all();
  if (auto server = server_.lock()) {
    server->NotifyCancel(transfer_);
  }
  return true;
}

class FakeTransport : public rest::Transport {
 public:
  explicit FakeTransport(std::shared_ptr<FakeServer> server)
      : server_(std::move(server)) {}

  ~FakeTransport() override {
    if (transfer_) {
      std::unique_lock<std::mutex> lock(transfer_->mutex);
      transfer_->cv.wait(lock, [&] { return transfer_->done; });
    }
  }

 protected:
  void PerformInternal(
      rest::Request* request, rest::Response* response,
      flatbuffers::unique_ptr<rest::Controller>* controller_out) override {
    auto state = std::make_shared<FakeTransferState>();
    state->request = request;
    state->response = response;
    transfer_ = state;
    if (controller_out != nullptr) {
      controller_out->reset(new FakeController(server_, state));
    }
    server_->StartTransfer(state);
  }

 private:
  std::shared_ptr<FakeServer> server_;
  std::shared_ptr<FakeTransferState> transfer_;
};

class RecordingListener : public Listener {
 public:
  void OnPaused(Controller* controller) override {
    pause_count_.fetch_add(1, std::memory_order_relaxed);
    std::function<void(Controller*)> cb;
    {
      std::lock_guard<std::mutex> lock(cb_mutex_);
      cb = on_paused_cb_;
    }
    if (cb) cb(controller);
  }

  void OnProgress(Controller* controller) override {
    progress_count_.fetch_add(1, std::memory_order_relaxed);
    if (controller != nullptr) {
      std::lock_guard<std::mutex> lock(cb_mutex_);
      observed_bytes_.push_back(controller->bytes_transferred());
      observed_totals_.push_back(controller->total_byte_count());
    }
    std::function<void(Controller*)> cb;
    {
      std::lock_guard<std::mutex> lock(cb_mutex_);
      cb = on_progress_cb_;
    }
    if (cb) cb(controller);
  }

  void SetOnPaused(std::function<void(Controller*)> cb) {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    on_paused_cb_ = std::move(cb);
  }

  void SetOnProgress(std::function<void(Controller*)> cb) {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    on_progress_cb_ = std::move(cb);
  }

  std::vector<int64_t> observed_bytes() const {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    return observed_bytes_;
  }

  std::vector<int64_t> observed_totals() const {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    return observed_totals_;
  }

  std::atomic<int> pause_count_{0};
  std::atomic<int> progress_count_{0};

 private:
  mutable std::mutex cb_mutex_;
  std::function<void(Controller*)> on_paused_cb_;
  std::function<void(Controller*)> on_progress_cb_;
  std::vector<int64_t> observed_bytes_;
  std::vector<int64_t> observed_totals_;
};

template <typename Predicate>
bool WaitUntil(Predicate pred, std::chrono::milliseconds timeout =
                                   std::chrono::milliseconds(5000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

class StorageDesktopLifetimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    server_ = std::make_shared<FakeServer>();
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_storage_bucket("test-bucket");
    app_.reset(firebase::testing::CreateApp(options));
    ASSERT_NE(app_, nullptr);
    storage_.reset(Storage::GetInstance(app_.get()));
    ASSERT_NE(storage_, nullptr);
    InstallFakeServer(storage_.get(), server_);
  }

  void TearDown() override {
    storage_.reset();
    app_.reset();
    if (server_) {
      server_->Shutdown();
      server_.reset();
    }
    for (const auto& path : temp_files_) {
      std::remove(path.c_str());
    }
  }

  static StorageInternal* GetStorageInternal(Storage* storage) {
    StorageReference ref = storage->GetReference();
    MetadataInternal meta(ref);
    return meta.storage_internal();
  }

  static void InstallFakeServer(Storage* storage,
                                const std::shared_ptr<FakeServer>& server) {
    StorageInternal* internal = GetStorageInternal(storage);
    ASSERT_NE(internal, nullptr);
    internal->SetTransportFactoryForTesting(
        [server]() -> flatbuffers::unique_ptr<rest::Transport> {
          return flatbuffers::unique_ptr<rest::Transport>(
              new FakeTransport(server));
        });
    internal->SetRetryBackoffForTesting(std::chrono::milliseconds(10),
                                        std::chrono::milliseconds(40));
  }

  std::string MakeTempFile(const std::string& name,
                           const std::string& content) {
    std::string path = ::testing::TempDir() + "/" + name;
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    temp_files_.push_back(path);
    return path;
  }

  std::string MakeTempPath(const std::string& name) {
    std::string path = ::testing::TempDir() + "/" + name;
    temp_files_.push_back(path);
    return path;
  }

  std::shared_ptr<FakeServer> server_;
  std::unique_ptr<App> app_;
  std::unique_ptr<Storage> storage_;
  std::vector<std::string> temp_files_;
};

TEST_F(StorageDesktopLifetimeTest, Issue356BackgroundThreadDropRef) {
  std::string upload_file =
      MakeTempFile("issue356_desktop_upload.bin", "upload-file-body");

  constexpr int kThreads = 8;
  constexpr int kRoundsPerThread =
      65;  // 520 total operations across all 9 ops.
  std::atomic<int> completed{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int r = 0; r < kRoundsPerThread; ++r) {
        std::string obj_path =
            "t" + std::to_string(t) + "/r" + std::to_string(r) + ".dat";
        StorageReference ref = storage_->GetReference(obj_path.c_str());
        std::string dl_path = ::testing::TempDir() + "/issue356_dl_" +
                              std::to_string(t) + "_" + std::to_string(r) +
                              ".bin";
        switch (r % 9) {
          case 0: {
            auto f = ref.Delete();
            f.OnCompletion([&](const Future<void>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              completed++;
            });
            break;
          }
          case 1: {
            auto f = ref.GetFile(dl_path.c_str());
            f.OnCompletion([&, dl_path](const Future<size_t>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              std::remove(dl_path.c_str());
              completed++;
            });
            break;
          }
          case 2: {
            auto buf = std::make_shared<std::vector<char>>(64);
            auto f = ref.GetBytes(buf->data(), buf->size());
            f.OnCompletion([&, buf](const Future<size_t>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              completed++;
            });
            break;
          }
          case 3: {
            auto f = ref.GetDownloadUrl();
            f.OnCompletion([&](const Future<std::string>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_FALSE(result.result()->empty());
              }
              completed++;
            });
            break;
          }
          case 4: {
            auto f = ref.GetMetadata();
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed++;
            });
            break;
          }
          case 5: {
            Metadata m;
            m.set_content_type("text/plain");
            auto f = ref.UpdateMetadata(m);
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed++;
            });
            break;
          }
          case 6: {
            auto payload = std::make_shared<std::string>("put-bytes-payload");
            auto f = ref.PutBytes(payload->data(), payload->size());
            f.OnCompletion([&, payload](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed++;
            });
            break;
          }
          case 7: {
            auto f = ref.PutFile(upload_file.c_str());
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed++;
            });
            break;
          }
          case 8: {
            auto f = ref.List(10);
            f.OnCompletion([&](const Future<StorageListResult>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_FALSE(result.result()->items().empty());
              }
              completed++;
            });
            break;
          }
        }
        // ref and Future go out of scope immediately on background thread.
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }
  EXPECT_TRUE(
      WaitUntil([&] { return completed.load() == kThreads * kRoundsPerThread; },
                std::chrono::milliseconds(15000)));
  EXPECT_EQ(completed.load(), kThreads * kRoundsPerThread);
}

TEST_F(StorageDesktopLifetimeTest, DropFutureAndReferenceImmediately) {
  {
    StorageReference ref = storage_->GetReference("drop/immediate.txt");
    (void)ref.GetMetadata();
    (void)ref.Delete();
    (void)ref.List(5);
  }
  EXPECT_TRUE(server_->WaitForRequestCount(3));
  // Ensure clean drain on storage teardown without leaks or UAF.
}

TEST_F(StorageDesktopLifetimeTest, OnCompletionCapturesAndDropsLastRef) {
  std::atomic<bool> done{false};
  std::string out_file = MakeTempPath("desktop_capture_last_ref.bin");
  {
    auto ref = std::make_shared<StorageReference>(
        storage_->GetReference("capture/last.bin"));
    Future<size_t> f = ref->GetFile(out_file.c_str());
    f.OnCompletion([ref, &done](const Future<size_t>& res) {
      EXPECT_EQ(res.error(), kErrorNone);
      done.store(true);
    });
  }
  EXPECT_TRUE(WaitUntil([&] { return done.load(); }));
}

TEST_F(StorageDesktopLifetimeTest,
       DestroyControllerBeforeDispatchAndDuringRetry) {
  std::atomic<int> attempts{0};
  server_->SetHandler([&](const RecordedRequest& req) {
    int n = ++attempts;
    if (n == 1) {
      ScriptedResponse r;
      r.status = 503;
      r.body = "{\"error\":{\"code\":503,\"message\":\"Retry\"}}";
      r.latched = true;
      return r;
    }
    return FakeServer::DefaultResponse(req);
  });

  StorageReference ref = storage_->GetReference("ctrl/retry.bin");
  std::vector<char> buf(64);
  Future<size_t> f;
  {
    Controller ctrl;
    f = ref.GetBytes(buf.data(), buf.size(), nullptr, &ctrl);
    EXPECT_TRUE(ctrl.is_valid());
    // Destroy Controller before attempt #1 finishes and before retry #2 starts.
  }

  ASSERT_TRUE(server_->WaitForLatchedCount(1));
  server_->ReleaseAllLatched();
  EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f.error(), kErrorNone);
  EXPECT_GE(attempts.load(), 2);
}

TEST_F(StorageDesktopLifetimeTest, CancelBeforeStartAndDuringRetryBackoff) {
  // Part 1: Cancel during long retry backoff (5000 ms) must wake in < 100 ms.
  GetStorageInternal(storage_.get())
      ->SetRetryBackoffForTesting(std::chrono::milliseconds(5000),
                                  std::chrono::milliseconds(10000));
  server_->SetHandler([](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 503;
    r.body = "{\"error\":{\"code\":503,\"message\":\"Unavailable\"}}";
    return r;
  });

  StorageReference ref = storage_->GetReference("cancel/backoff.bin");
  std::vector<char> buf(64);
  Controller ctrl;
  Future<size_t> f = ref.GetBytes(buf.data(), buf.size(), nullptr, &ctrl);
  ASSERT_TRUE(server_->WaitForRequestCount(1));
  // Wait briefly so OperationExecutor transitions into kWaitingRetry.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  auto t0 = std::chrono::steady_clock::now();
  EXPECT_TRUE(ctrl.Cancel());
  EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; },
                        std::chrono::milliseconds(1000)));
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  EXPECT_EQ(f.error(), kErrorCancelled);
  EXPECT_LT(elapsed_ms, 500);
  EXPECT_FALSE(ctrl.is_valid());

  // Part 2: Cancel before start while transfer is latched.
  server_->SetHandler([](const RecordedRequest& req) {
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.latched = true;
    return r;
  });
  Controller ctrl2;
  Future<size_t> f2 = ref.GetBytes(buf.data(), buf.size(), nullptr, &ctrl2);
  auto t1 = std::chrono::steady_clock::now();
  EXPECT_TRUE(ctrl2.Cancel());
  EXPECT_TRUE(WaitUntil([&] { return f2.status() == kFutureStatusComplete; },
                        std::chrono::milliseconds(1000)));
  auto elapsed2_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t1)
                         .count();
  EXPECT_EQ(f2.error(), kErrorCancelled);
  EXPECT_LT(elapsed2_ms, 500);
}

TEST_F(StorageDesktopLifetimeTest, ControllerCopyAndReuseIsolation) {
  server_->SetHandler([](const RecordedRequest& req) {
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.latched = true;
    return r;
  });

  StorageReference ref = storage_->GetReference("ctrl/reuse.bin");
  std::string payload1 = "first-payload";
  std::string payload2 = "second-payload";

  Controller ctrl;
  Future<Metadata> f1 =
      ref.PutBytes(payload1.data(), payload1.size(), nullptr, &ctrl);
  Controller copy_of_first = ctrl;
  Future<Metadata> f2 =
      ref.PutBytes(payload2.data(), payload2.size(), nullptr, &ctrl);

  ASSERT_TRUE(server_->WaitForLatchedCount(2));
  EXPECT_TRUE(copy_of_first.Cancel());
  EXPECT_TRUE(WaitUntil([&] { return f1.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f1.error(), kErrorCancelled);

  server_->ReleaseAllLatched();
  EXPECT_TRUE(WaitUntil([&] { return f2.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f2.error(), kErrorNone);
}

TEST_F(StorageDesktopLifetimeTest, ListenerMultiOperationReuseAndDestroy) {
  server_->SetHandler([](const RecordedRequest& req) {
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.latched = true;
    r.chunk_size = 4;
    return r;
  });

  StorageReference ref = storage_->GetReference("listener/multi.bin");
  std::vector<std::vector<char>> bufs(4, std::vector<char>(64));
  std::vector<Future<size_t>> futures;

  {
    RecordingListener listener;
    for (int i = 0; i < 4; ++i) {
      futures.push_back(
          ref.GetBytes(bufs[i].data(), bufs[i].size(), &listener, nullptr));
    }
    ASSERT_TRUE(server_->WaitForLatchedCount(4));
    // Destroy listener while all 4 operations are in flight.
  }

  server_->ReleaseAllLatched();
  for (auto& f : futures) {
    EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
    EXPECT_EQ(f.error(), kErrorNone);
  }
}

TEST_F(StorageDesktopLifetimeTest, ListenerReEntrantCancelAndPause) {
  std::string big_body(256, 'x');
  server_->SetHandler([big_body](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 200;
    r.body = big_body;
    r.chunk_size = 16;
    r.hold_after_first_chunk = true;
    return r;
  });

  StorageReference ref = storage_->GetReference("listener/reentrant.bin");
  std::vector<char> buf(512);
  RecordingListener listener;
  std::atomic<bool> resumed_in_on_paused{false};
  std::atomic<bool> cancelled_in_on_progress{false};
  std::atomic<bool> paused_requested{false};

  listener.SetOnPaused([&](Controller* c) {
    ASSERT_NE(c, nullptr);
    if (c->Resume()) {
      resumed_in_on_paused.store(true);
    }
    if (!cancelled_in_on_progress.exchange(true)) {
      EXPECT_TRUE(c->Cancel());
    }
  });
  listener.SetOnProgress([&](Controller* c) {
    ASSERT_NE(c, nullptr);
    if (!paused_requested.exchange(true)) {
      EXPECT_TRUE(c->Pause());
    }
  });

  Controller ctrl;
  Future<size_t> f = ref.GetBytes(buf.data(), buf.size(), &listener, &ctrl);
  EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
  EXPECT_TRUE(paused_requested.load());
  EXPECT_TRUE(resumed_in_on_paused.load());
  EXPECT_TRUE(cancelled_in_on_progress.load());
  EXPECT_EQ(f.error(), kErrorCancelled);
}

TEST_F(StorageDesktopLifetimeTest,
       DeleteStorageWhileOperationsInFlightAndRetrying) {
  // Long backoff proves Shutdown() interrupts timers immediately.
  GetStorageInternal(storage_.get())
      ->SetRetryBackoffForTesting(std::chrono::milliseconds(10000),
                                  std::chrono::milliseconds(30000));
  std::atomic<int> counter{0};
  server_->SetHandler([&](const RecordedRequest& req) {
    int n = ++counter;
    if (n % 2 == 0) {
      ScriptedResponse r;
      r.status = 503;
      r.body = "{\"error\":{\"code\":503,\"message\":\"Retry\"}}";
      return r;
    }
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.latched = true;
    return r;
  });

  StorageReference ref = storage_->GetReference("shutdown/stress.bin");
  std::vector<std::vector<char>> bufs(20, std::vector<char>(64));
  std::vector<Future<size_t>> futures;
  futures.reserve(20);
  for (int i = 0; i < 20; ++i) {
    futures.push_back(ref.GetBytes(bufs[i].data(), bufs[i].size()));
  }

  ASSERT_TRUE(server_->WaitForRequestCount(20));

  auto t0 = std::chrono::steady_clock::now();
  storage_.reset();
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  EXPECT_LT(elapsed_ms, 500);

  for (const auto& f : futures) {
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
  }
}

TEST_F(StorageDesktopLifetimeTest, ReentrantDeleteStorageInsideOnCompletion) {
  server_->SetHandler([](const RecordedRequest& req) {
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.latched = true;
    return r;
  });

  StorageReference ref1 = storage_->GetReference("reentrant/delete1.bin");
  StorageReference ref2 = storage_->GetReference("reentrant/delete2.bin");
  std::atomic<bool> callback_ran{false};
  // Latch f1 first so ReleaseLatchedCount(1) deterministically releases f1
  // rather than a sibling request that arrived earlier on another worker.
  Future<Metadata> f1 = ref1.GetMetadata();
  ASSERT_TRUE(server_->WaitForLatchedCount(1));

  Future<Metadata> f2_same_ref = ref1.GetMetadata();
  Future<Metadata> f3_other_ref = ref2.GetMetadata();

  f1.OnCompletion([&](const Future<Metadata>&) {
    storage_.reset();
    // Sibling reference's FutureImpl is not running a callback, so it is
    // invalidated synchronously by ~Storage().
    EXPECT_EQ(f3_other_ref.status(), kFutureStatusInvalid);
    callback_ran.store(true);
  });

  ASSERT_TRUE(server_->WaitForLatchedCount(3));
  server_->ReleaseLatchedCount(1);

  EXPECT_TRUE(WaitUntil([&] { return callback_ran.load(); }));
  // Wait for f1's orphaned FutureImpl to finish self-deleting (invalidating
  // both f1 and f2_same_ref) before exiting scope and destroying local Futures.
  EXPECT_TRUE(WaitUntil([&] {
    return f1.status() == kFutureStatusInvalid &&
           f2_same_ref.status() == kFutureStatusInvalid;
  }));
  EXPECT_EQ(f3_other_ref.status(), kFutureStatusInvalid);
}

TEST_F(StorageDesktopLifetimeTest,
       ConcurrentOperationsSameReferenceNoAliasing) {
  server_->SetHandler([](const RecordedRequest& req) {
    static std::atomic<int> seq{0};
    int id = ++seq;
    ScriptedResponse r;
    r.status = 200;
    r.body =
        "{\"bucket\":\"test-bucket\",\"name\":\"alias/file.txt\","
        "\"downloadTokens\":\"token-" +
        std::to_string(id) + "\"}";
    return r;
  });

  StorageReference ref = storage_->GetReference("alias/file.txt");
  std::vector<Future<std::string>> futures;
  for (int i = 0; i < 10; ++i) {
    futures.push_back(ref.GetDownloadUrl());
  }

  std::vector<std::string> urls;
  for (auto& f : futures) {
    EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
    EXPECT_EQ(f.error(), kErrorNone);
    ASSERT_NE(f.result(), nullptr);
    urls.push_back(*f.result());
  }
  // Every Future must receive its own distinct token (zero LastResult
  // aliasing).
  std::sort(urls.begin(), urls.end());
  EXPECT_EQ(std::unique(urls.begin(), urls.end()), urls.end());
}

TEST_F(StorageDesktopLifetimeTest,
       UpdateMetadataAndPutWithMetadataDropCallerMetadata) {
  std::atomic<int> patch_attempts{0};
  std::string last_patch_body;
  std::mutex body_mutex;

  server_->SetHandler([&](const RecordedRequest& req) {
    if (req.method == "PATCH") {
      {
        std::lock_guard<std::mutex> lock(body_mutex);
        last_patch_body = req.body;
      }
      int n = ++patch_attempts;
      if (n == 1) {
        ScriptedResponse r;
        r.status = 503;
        r.body = "{\"error\":{\"code\":503,\"message\":\"Retry patch\"}}";
        return r;
      }
    }
    return FakeServer::DefaultResponse(req);
  });

  StorageReference ref = storage_->GetReference("meta/drop.txt");
  Future<Metadata> f_update;
  {
    Metadata m;
    m.set_content_type("application/x-custom-test");
    (*m.custom_metadata())["author"] = "lifetime-test";
    f_update = ref.UpdateMetadata(m);
    // Destroy caller Metadata immediately before retry #2.
  }

  EXPECT_TRUE(
      WaitUntil([&] { return f_update.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f_update.error(), kErrorNone);
  EXPECT_EQ(patch_attempts.load(), 2);
  {
    std::lock_guard<std::mutex> lock(body_mutex);
    EXPECT_NE(last_patch_body.find("application/x-custom-test"),
              std::string::npos);
    EXPECT_NE(last_patch_body.find("lifetime-test"), std::string::npos);
  }
}

TEST_F(StorageDesktopLifetimeTest, SelfAssignmentAndMovedFromDestruction) {
  StorageReference ref = storage_->GetReference("self/assign.bin");
  StorageReference& ref_alias = ref;
  ref = ref_alias;
  EXPECT_TRUE(ref.is_valid());
  ref = std::move(ref_alias);
  EXPECT_TRUE(ref.is_valid());

  StorageReference moved_to(std::move(ref));
  EXPECT_TRUE(moved_to.is_valid());
  EXPECT_FALSE(ref.is_valid());

  Controller ctrl;
  Controller& ctrl_alias = ctrl;
  ctrl = ctrl_alias;
  ctrl = std::move(ctrl_alias);

  Metadata meta;
  meta.set_content_type("text/plain");
  Metadata& meta_alias = meta;
  meta = meta_alias;
  EXPECT_TRUE(meta.is_valid());
  meta = std::move(meta_alias);
  EXPECT_TRUE(meta.is_valid());
}

namespace {

class TrackingFutureApi : public ReferenceCountedFutureImpl {
 public:
  TrackingFutureApi() : ReferenceCountedFutureImpl(1) {}

  detail::CompletionCallbackHandle AddCompletionCallbackLambda(
      const FutureHandle& handle,
      std::function<void(const FutureBase&)> callback,
      bool single_completion) override {
    auto cb_handle = ReferenceCountedFutureImpl::AddCompletionCallbackLambda(
        handle, std::move(callback), single_completion);
    add_count_.fetch_add(1, std::memory_order_release);
    return cb_handle;
  }

  void RemoveCompletionCallback(
      const FutureHandle& handle,
      detail::CompletionCallbackHandle callback_handle) override {
    remove_count_.fetch_add(1, std::memory_order_release);
    ReferenceCountedFutureImpl::RemoveCompletionCallback(handle,
                                                         callback_handle);
  }

  std::atomic<int> add_count_{0};
  std::atomic<int> remove_count_{0};
};

struct FakeAppCheckHookState {
  std::mutex mutex;
  TrackingFutureApi* api = nullptr;
};

FakeAppCheckHookState* g_app_check_hook = nullptr;

bool FakeAppCheckGetTokenAsync(App* /*app*/, void* /*args*/, void* out) {
  if (g_app_check_hook == nullptr || out == nullptr) return false;
  std::lock_guard<std::mutex> lock(g_app_check_hook->mutex);
  if (g_app_check_hook->api == nullptr) return false;
  auto handle = g_app_check_hook->api->SafeAlloc<std::string>(0);
  *static_cast<Future<std::string>*>(out) =
      MakeFuture(g_app_check_hook->api, handle);
  return true;
}

}  // namespace

TEST_F(StorageDesktopLifetimeTest, AppCheckPendingCancelAndShutdown) {
  TrackingFutureApi tracking_api;
  FakeAppCheckHookState hook_state;
  hook_state.api = &tracking_api;
  g_app_check_hook = &hook_state;

  app_->function_registry()->RegisterFunction(
      ::firebase::internal::FnAppCheckGetTokenAsync,
      &FakeAppCheckGetTokenAsync);

  // Part 1: Controller::Cancel() while waiting on pending App Check token.
  {
    StorageReference ref = storage_->GetReference("appcheck/cancel.bin");
    std::vector<char> buf(32);
    Controller ctrl;
    Future<size_t> f = ref.GetBytes(buf.data(), buf.size(), nullptr, &ctrl);
    // Deterministically wait until OperationExecutor attaches its App Check
    // completion callback and enters kWaitingAppCheckToken.
    ASSERT_TRUE(WaitUntil([&] { return tracking_api.add_count_.load() >= 1; }));

    auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(ctrl.Cancel());
    EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; },
                          std::chrono::milliseconds(1000)));
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    EXPECT_EQ(f.error(), kErrorCancelled);
    EXPECT_LT(elapsed_ms, 500);
    EXPECT_GE(tracking_api.remove_count_.load(), 1);
  }

  // Part 2: Short App Check timeout proceeds with HTTP request without
  // stalling.
  {
    GetStorageInternal(storage_.get())
        ->SetAppCheckTimeoutForTesting(std::chrono::milliseconds(40));
    StorageReference ref = storage_->GetReference("appcheck/timeout.bin");
    Future<Metadata> f = ref.GetMetadata();
    EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; },
                          std::chrono::milliseconds(2000)));
    EXPECT_EQ(f.error(), kErrorNone);
    EXPECT_GE(tracking_api.remove_count_.load(), 2);
  }

  // Part 3: delete storage while waiting on pending App Check token (long
  // timeout).
  {
    GetStorageInternal(storage_.get())
        ->SetAppCheckTimeoutForTesting(std::chrono::milliseconds(10000));
    StorageReference ref = storage_->GetReference("appcheck/shutdown.bin");
    int adds_before = tracking_api.add_count_.load();
    Future<Metadata> f = ref.GetMetadata();
    ASSERT_TRUE(WaitUntil(
        [&] { return tracking_api.add_count_.load() > adds_before; }));
    int removes_before = tracking_api.remove_count_.load();

    auto t0 = std::chrono::steady_clock::now();
    storage_.reset();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    EXPECT_LT(elapsed_ms, 500);
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
    EXPECT_GT(tracking_api.remove_count_.load(), removes_before);
  }

  app_->function_registry()->UnregisterFunction(
      ::firebase::internal::FnAppCheckGetTokenAsync);
  g_app_check_hook = nullptr;
}

TEST_F(StorageDesktopLifetimeTest, CallbackCallsSiblingStorageOpNoDeadlock) {
  std::string body(128, 'a');
  server_->SetHandler([body](const RecordedRequest& req) {
    if (req.url.find("?alt=media") != std::string::npos) {
      ScriptedResponse r;
      r.status = 200;
      r.body = body;
      r.chunk_size = 32;
      r.hold_after_first_chunk = true;
      return r;
    }
    return FakeServer::DefaultResponse(req);
  });

  StorageReference ref = storage_->GetReference("sibling/op.bin");
  std::atomic<bool> sibling_from_completion_done{false};
  std::atomic<bool> sibling_from_progress_done{false};

  // Sibling op started from Future::OnCompletion.
  Future<Metadata> f1 = ref.GetMetadata();
  f1.OnCompletion([&](const Future<Metadata>& res) {
    EXPECT_EQ(res.error(), kErrorNone);
    Future<Metadata> sibling = ref.GetMetadata();
    sibling.OnCompletion([&](const Future<Metadata>& sib_res) {
      EXPECT_EQ(sib_res.error(), kErrorNone);
      sibling_from_completion_done.store(true);
    });
  });

  // Sibling op + Cancel started from Listener::OnProgress.
  std::vector<char> buf(256);
  RecordingListener listener;
  std::atomic<bool> fired_in_progress{false};
  listener.SetOnProgress([&](Controller* c) {
    if (!fired_in_progress.exchange(true)) {
      Future<Metadata> sib = ref.GetMetadata();
      sib.OnCompletion([&](const Future<Metadata>& sib_res) {
        EXPECT_EQ(sib_res.error(), kErrorNone);
        sibling_from_progress_done.store(true);
      });
      EXPECT_TRUE(c->Cancel());
    }
  });
  Future<size_t> f_dl =
      ref.GetBytes(buf.data(), buf.size(), &listener, nullptr);

  EXPECT_TRUE(WaitUntil([&] {
    return sibling_from_completion_done.load() &&
           sibling_from_progress_done.load() &&
           f_dl.status() == kFutureStatusComplete;
  }));
  EXPECT_EQ(f_dl.error(), kErrorCancelled);
}

TEST_F(StorageDesktopLifetimeTest, ConcurrentDeleteStorageAndDeleteAppNoABBA) {
  // Verify StorageReference::storage() preserves custom bucket URL without
  // resurrecting or returning the default bucket instance.
  std::unique_ptr<Storage> custom_storage(
      Storage::GetInstance(app_.get(), "gs://custom-bucket"));
  ASSERT_NE(custom_storage, nullptr);
  InstallFakeServer(custom_storage.get(), server_);
  StorageReference custom_ref = custom_storage->GetReference("item.txt");
  EXPECT_EQ(custom_ref.storage(), custom_storage.get());
  EXPECT_NE(custom_ref.storage(), storage_.get());
  custom_storage.reset();

  // Race delete storage_a (on app_a) against delete app_b (with storage_b still
  // alive and active operations in flight) across multiple rounds to prove zero
  // AB-BA deadlock between StoragesLock() and CleanupNotifier::mutex_.
  for (int iter = 0; iter < 15; ++iter) {
    auto round_server = std::make_shared<FakeServer>(2);
    round_server->SetHandler([](const RecordedRequest& req) {
      ScriptedResponse r = FakeServer::DefaultResponse(req);
      r.latched = true;
      return r;
    });

    AppOptions opts_a = firebase::testing::MockAppOptions();
    opts_a.set_storage_bucket("bucket-a");
    std::unique_ptr<App> app_a(firebase::testing::CreateApp(
        opts_a, ("app_a_" + std::to_string(iter)).c_str()));
    ASSERT_NE(app_a, nullptr);
    std::unique_ptr<Storage> storage_a(Storage::GetInstance(app_a.get()));
    ASSERT_NE(storage_a, nullptr);
    InstallFakeServer(storage_a.get(), round_server);

    AppOptions opts_b = firebase::testing::MockAppOptions();
    opts_b.set_storage_bucket("bucket-b");
    std::unique_ptr<App> app_b(firebase::testing::CreateApp(
        opts_b, ("app_b_" + std::to_string(iter)).c_str()));
    ASSERT_NE(app_b, nullptr);
    std::unique_ptr<Storage> storage_b(Storage::GetInstance(app_b.get()));
    ASSERT_NE(storage_b, nullptr);
    InstallFakeServer(storage_b.get(), round_server);

    StorageReference ref_a = storage_a->GetReference("a.bin");
    StorageReference ref_b = storage_b->GetReference("b.bin");
    EXPECT_EQ(ref_a.storage(), storage_a.get());
    EXPECT_EQ(ref_b.storage(), storage_b.get());

    Future<Metadata> fa = ref_a.GetMetadata();
    Future<Metadata> fb = ref_b.GetMetadata();
    ASSERT_TRUE(round_server->WaitForLatchedCount(2));

    std::thread t1([&] { storage_a.reset(); });
    std::thread t2([&] { app_b.reset(); });
    t1.join();
    t2.join();

    EXPECT_FALSE(ref_a.is_valid());
    EXPECT_EQ(ref_a.storage(), nullptr);
    EXPECT_FALSE(ref_b.is_valid());
    EXPECT_EQ(ref_b.storage(), nullptr);
    EXPECT_EQ(storage_b->app(), nullptr);
    EXPECT_EQ(fa.status(), kFutureStatusInvalid);
    EXPECT_EQ(fb.status(), kFutureStatusInvalid);

    // Deleting storage_b after app_b already cleaned it up must be a safe no-op
    // and must never resurrect a new Storage instance.
    storage_b.reset();
    app_a.reset();
    round_server->Shutdown();
  }
}

TEST_F(StorageDesktopLifetimeTest,
       DeleteStorageInvalidatesPendingFuturesWithoutCallbacks) {
  server_->SetHandler([](const RecordedRequest& req) {
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.latched = true;
    return r;
  });

  StorageReference ref = storage_->GetReference("invalidate/pending.bin");
  std::atomic<int> callbacks{0};
  std::vector<Future<Metadata>> pending;
  for (int i = 0; i < 10; ++i) {
    Future<Metadata> f = ref.GetMetadata();
    f.OnCompletion([&](const Future<Metadata>&) { callbacks++; });
    pending.push_back(f);
  }
  ASSERT_TRUE(server_->WaitForLatchedCount(10));

  storage_.reset();
  server_->ReleaseAllLatched();

  EXPECT_EQ(callbacks.load(), 0);
  for (const auto& f : pending) {
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
    EXPECT_EQ(f.error(),
              ReferenceCountedFutureImpl::kErrorFutureIsNoLongerValid);
  }
}

TEST_F(StorageDesktopLifetimeTest,
       DesktopPhase2MetadataRetryAndProgressSuppression) {
  std::atomic<int> post_count{0};
  std::atomic<int> patch_count{0};

  server_->SetHandler([&](const RecordedRequest& req) {
    if (req.method == "POST") {
      post_count++;
      ScriptedResponse r = FakeServer::DefaultResponse(req);
      r.chunk_size = 16;
      return r;
    }
    if (req.method == "PATCH") {
      int n = ++patch_count;
      if (n == 1) {
        ScriptedResponse r;
        r.status = 503;
        r.body = "{\"error\":{\"code\":503,\"message\":\"Retry Phase 2\"}}";
        return r;
      }
      ScriptedResponse r;
      r.status = 200;
      r.body =
          "{\"bucket\":\"test-bucket\",\"name\":\"phase2/file.bin\","
          "\"contentType\":\"application/x-phase2\",\"size\":\"64\"}";
      return r;
    }
    return FakeServer::DefaultResponse(req);
  });

  // Set upload retry time to 0 and operation retry time to 5s to prove Phase 2
  // uses max_operation_retry_time() (not max_upload_retry_time()).
  storage_->set_max_upload_retry_time(0.0);
  storage_->set_max_operation_retry_time(5.0);

  StorageReference ref = storage_->GetReference("phase2/file.bin");
  std::string payload(64, 'Z');
  Metadata meta;
  meta.set_content_type("application/x-phase2");
  RecordingListener listener;
  Controller ctrl;

  Future<Metadata> f =
      ref.PutBytes(payload.data(), payload.size(), meta, &listener, &ctrl);
  EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f.error(), kErrorNone);
  ASSERT_NE(f.result(), nullptr);
  EXPECT_STREQ(f.result()->content_type(), "application/x-phase2");

  // Phase 1 uploaded exactly once; Phase 2 PATCH retried once without
  // re-uploading Phase 1.
  EXPECT_EQ(post_count.load(), 1);
  EXPECT_EQ(patch_count.load(), 2);

  // Final byte counters reflect Phase 1 upload size, never overwritten by
  // Phase 2 PATCH.
  EXPECT_EQ(ctrl.bytes_transferred(), 64);
  EXPECT_EQ(ctrl.total_byte_count(), 64);
  EXPECT_FALSE(ctrl.is_valid());
}

TEST_F(StorageDesktopLifetimeTest,
       DesktopGetBytesErrorBufferIsolationAndRetryReset) {
  std::atomic<int> get_attempts{0};
  const std::string error_json =
      "{\"error\":{\"code\":503,\"message\":\"Transient error payload\"}}";
  const std::string good_payload = "0123456789ABCDEF0123456789abcdef";

  server_->SetHandler([&](const RecordedRequest&) {
    int n = ++get_attempts;
    if (n == 1) {
      ScriptedResponse r;
      r.status = 503;
      r.body = error_json;
      return r;
    }
    ScriptedResponse r;
    r.status = 200;
    r.body = good_payload;
    r.send_content_length = true;
    r.chunk_size = 8;
    return r;
  });

  StorageReference ref = storage_->GetReference("getbytes/isolation.bin");
  // Sentinel buffer: must not be touched during 503 error attempt, and bytes
  // beyond good_payload must remain untouched.
  std::vector<char> buf(64, '\x5A');
  RecordingListener listener;
  Controller ctrl;

  Future<size_t> f = ref.GetBytes(buf.data(), buf.size(), &listener, &ctrl);
  EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f.error(), kErrorNone);
  ASSERT_NE(f.result(), nullptr);
  EXPECT_EQ(*f.result(), good_payload.size());
  EXPECT_EQ(get_attempts.load(), 2);

  // Exact payload written at offset 0; trailing sentinel bytes untouched.
  EXPECT_EQ(std::string(buf.data(), good_payload.size()), good_payload);
  for (size_t i = good_payload.size(); i < buf.size(); ++i) {
    EXPECT_EQ(buf[i], '\x5A');
  }
  EXPECT_EQ(ctrl.bytes_transferred(),
            static_cast<int64_t>(good_payload.size()));
  EXPECT_EQ(ctrl.total_byte_count(), static_cast<int64_t>(good_payload.size()));

  // Verify 503-only failure leaves caller buffer completely untouched.
  storage_->set_max_download_retry_time(0.0);
  server_->SetHandler([&](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 503;
    r.body = error_json;
    return r;
  });
  std::vector<char> untouched_buf(64, '\x3C');
  Future<size_t> f_err =
      ref.GetBytes(untouched_buf.data(), untouched_buf.size());
  EXPECT_TRUE(
      WaitUntil([&] { return f_err.status() == kFutureStatusComplete; }));
  EXPECT_NE(f_err.error(), kErrorNone);
  ASSERT_NE(f_err.error_message(), nullptr);
  EXPECT_NE(std::string(f_err.error_message()).find("Transient error payload"),
            std::string::npos);
  EXPECT_NE(std::string(f_err.error_message()).find("Http Code: 503"),
            std::string::npos);
  for (char c : untouched_buf) {
    EXPECT_EQ(c, '\x3C');
  }

  // Verify overflow sets kErrorDownloadSizeExceeded.
  server_->SetHandler([&](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 200;
    r.body = good_payload;
    return r;
  });
  std::vector<char> small_buf(4, '\x11');
  Future<size_t> f_overflow = ref.GetBytes(small_buf.data(), small_buf.size());
  EXPECT_TRUE(
      WaitUntil([&] { return f_overflow.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f_overflow.error(), kErrorDownloadSizeExceeded);

  // Verify cancel aborts in-flight ReadBody() / ProcessBody() cleanly.
  std::string slow_upload(512, 'U');
  server_->SetHandler([](const RecordedRequest& req) {
    ScriptedResponse r = FakeServer::DefaultResponse(req);
    r.chunk_size = 16;
    r.hold_after_first_chunk = true;
    return r;
  });
  Controller put_ctrl;
  Future<Metadata> f_put =
      ref.PutBytes(slow_upload.data(), slow_upload.size(), nullptr, &put_ctrl);
  ASSERT_TRUE(WaitUntil([&] { return put_ctrl.bytes_transferred() > 0; }));
  EXPECT_TRUE(put_ctrl.Cancel());
  EXPECT_TRUE(
      WaitUntil([&] { return f_put.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f_put.error(), kErrorCancelled);
}

TEST_F(StorageDesktopLifetimeTest,
       DesktopHttpJsonErrorMessageNoUafAndNullPutBytesSafe) {
  // Part 1: Verify parsed JSON HTTP error message (long enough to exceed SSO)
  // survives into the Future without dangling temporary c_str() UAF.
  storage_->set_max_operation_retry_time(0.0);
  const std::string long_err_text =
      "Permission denied while accessing storage object path for test";
  const std::string json_err =
      "{\"error\":{\"code\":403,\"message\":\"" + long_err_text + "\"}}";
  server_->SetHandler([&](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 403;
    r.body = json_err;
    return r;
  });

  StorageReference ref = storage_->GetReference("errors/forbidden.txt");
  Future<Metadata> f_err = ref.GetMetadata();
  EXPECT_TRUE(
      WaitUntil([&] { return f_err.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f_err.error(), kErrorUnauthorized);
  ASSERT_NE(f_err.error_message(), nullptr);
  EXPECT_EQ(std::string(f_err.error_message()),
            long_err_text + "  Http Code: 403");

  // Part 2: Verify PutBytes(nullptr, non_zero_size) clamps size to 0 instead
  // of reading past the 1-byte empty literal in AttemptRequestBinary.
  server_->SetHandler([](const RecordedRequest& req) {
    return FakeServer::DefaultResponse(req);
  });
  Future<Metadata> f_null_put = ref.PutBytes(nullptr, 4096);
  EXPECT_TRUE(
      WaitUntil([&] { return f_null_put.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f_null_put.error(), kErrorNone);

  // Part 3: Verify overflowing Content-Length header is rejected cleanly.
  server_->SetHandler([](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 200;
    r.body = "small-body";
    r.custom_content_length = "99999999999999999999999999999";
    r.chunk_size = 5;
    return r;
  });
  std::vector<char> dl_buf(32);
  Controller ctrl;
  Future<size_t> f_cl =
      ref.GetBytes(dl_buf.data(), dl_buf.size(), nullptr, &ctrl);
  EXPECT_TRUE(
      WaitUntil([&] { return f_cl.status() == kFutureStatusComplete; }));
  EXPECT_EQ(f_cl.error(), kErrorNone);
  EXPECT_EQ(ctrl.total_byte_count(), -1);
}

TEST_F(StorageDesktopLifetimeTest,
       ListenerAttachmentsBoundedAndNoPostDetachReinsertion) {
  std::string body(128, 'L');
  server_->SetHandler([body](const RecordedRequest&) {
    ScriptedResponse r;
    r.status = 200;
    r.body = body;
    r.send_content_length = true;
    r.chunk_size = 16;
    return r;
  });

  StorageReference ref = storage_->GetReference("listener/bounded.bin");
  std::atomic<int> invalid_controller_in_progress{0};
  RecordingListener listener;
  listener.SetOnProgress([&](Controller* c) {
    if (!c->is_valid()) {
      invalid_controller_in_progress.fetch_add(1, std::memory_order_relaxed);
    }
  });

  constexpr int kOps = 40;
  std::vector<std::vector<char>> buffers(kOps, std::vector<char>(body.size()));
  std::vector<Future<size_t>> futures;
  futures.reserve(kOps);
  for (int i = 0; i < kOps; ++i) {
    futures.push_back(
        ref.GetBytes(buffers[i].data(), buffers[i].size(), &listener, nullptr));
  }

  for (auto& f : futures) {
    EXPECT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
    EXPECT_EQ(f.error(), kErrorNone);
  }
  EXPECT_GT(listener.progress_count_.load(), 0);
  EXPECT_EQ(invalid_controller_in_progress.load(), 0);

  auto ls = internal::StorageReferenceInternal::ExtractListenerState(&listener);
  ASSERT_NE(ls, nullptr);
  {
    std::lock_guard<std::mutex> lock(ls->mutex);
    EXPECT_TRUE(ls->attachments.empty());
  }
}

TEST_F(StorageDesktopLifetimeTest,
       FutureManagerConcurrentCallbacksAndOrphanedTeardown) {
  // Stress two concurrent completion callbacks on the SAME
  // ReferenceCountedFutureImpl while one destroys FutureManager and the other
  // unwinds first. Verifies active_callback_count_ + atomic orphan handoff
  // prevents premature deletion and post-unlock UAF under ASan/TSan.
  for (int round = 0; round < 50; ++round) {
    auto manager = std::make_unique<FutureManager>();
    int owner_tag = 0;
    manager->AllocFutureApi(&owner_tag, 2);
    ReferenceCountedFutureImpl* api = manager->GetFutureApi(&owner_tag);
    ASSERT_NE(api, nullptr);

    SafeFutureHandle<int> h1 = api->SafeAlloc<int>(0);
    SafeFutureHandle<int> h2 = api->SafeAlloc<int>(1);
    Future<int> f1 = MakeFuture(api, h1);
    Future<int> f2 = MakeFuture(api, h2);

    std::mutex sync_mu;
    std::condition_variable sync_cv;
    bool cb1_entered = false;
    bool cb2_entered = false;
    bool manager_destroyed = false;
    bool t2_exited_complete = false;

    f1.OnCompletion([&](const Future<int>&) {
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        cb1_entered = true;
      }
      sync_cv.notify_all();
      {
        std::unique_lock<std::mutex> lock(sync_mu);
        sync_cv.wait(lock, [&] { return cb2_entered; });
      }
      // Destroy FutureManager while BOTH callbacks are concurrently active.
      manager.reset();
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        manager_destroyed = true;
      }
      sync_cv.notify_all();
      // Hold callback 1 open until thread 2 has completely unwound out of
      // CompleteWithResult (proving active_callback_count_ kept `api` alive
      // across callback 2's exit, future_base.reset(), and handle teardown).
      {
        std::unique_lock<std::mutex> lock(sync_mu);
        sync_cv.wait(lock, [&] { return t2_exited_complete; });
      }
    });

    f2.OnCompletion([&](const Future<int>&) {
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        cb2_entered = true;
      }
      sync_cv.notify_all();
      {
        std::unique_lock<std::mutex> lock(sync_mu);
        sync_cv.wait(lock, [&] { return manager_destroyed; });
      }
    });

    // Drop caller futures before concurrent teardown so ~FutureBase does not
    // race CleanupNotifier::CleanupAll on the test thread.
    f1.Release();
    f2.Release();

    std::thread t1([&, h = std::move(h1)]() mutable {
      api->CompleteWithResult(std::move(h), 0, "", 100 + round);
    });
    std::thread t2([&, h = std::move(h2)]() mutable {
      api->CompleteWithResult(std::move(h), 0, "", 200 + round);
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        t2_exited_complete = true;
      }
      sync_cv.notify_all();
    });
    t1.join();
    t2.join();
  }
}

TEST_F(StorageDesktopLifetimeTest,
       SyncOnCompletionOnCompletedFutureDestroysFutureManagerNoLeakOrDeadlock) {
  // Test both AddCompletionCallbackLambda and AddCompletionCallback when
  // FutureManager is destroyed during a synchronous OnCompletion callback on
  // an already-completed future (where FutureBase::mutex_ is held).
  {
    auto manager = std::make_unique<FutureManager>();
    int owner_tag = 0;
    manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* api = manager->GetFutureApi(&owner_tag);
    ASSERT_NE(api, nullptr);

    SafeFutureHandle<int> handle = api->SafeAlloc<int>(0);
    Future<int> future = MakeFuture(api, handle);
    handle.Detach();
    api->CompleteWithResult(handle, 0, "", 42);
    ASSERT_EQ(future.status(), kFutureStatusComplete);

    int observed = 0;
    future.OnCompletion([&](const Future<int>& res) {
      ASSERT_NE(res.result(), nullptr);
      observed = *res.result();
      manager.reset();
    });
    EXPECT_EQ(observed, 42);
    EXPECT_EQ(manager, nullptr);
    // Destroying `future` drops the final external reference, triggering
    // deferred orphan deletion in ReleaseFuture() with zero leak or deadlock.
  }

  // Exercise the function-pointer overload (AddCompletionCallback) with
  // multiple external Future copies and kNoFunctionIndex.
  {
    struct CallbackCtx {
      std::unique_ptr<FutureManager> manager;
      int observed = 0;
    };
    CallbackCtx ctx;
    ctx.manager = std::make_unique<FutureManager>();
    int owner_tag = 0;
    ctx.manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* api = ctx.manager->GetFutureApi(&owner_tag);
    ASSERT_NE(api, nullptr);

    SafeFutureHandle<int> handle =
        api->SafeAlloc<int>(ReferenceCountedFutureImpl::kNoFunctionIndex);
    Future<int> f1 = MakeFuture(api, handle);
    Future<int> f2 = f1;
    handle.Detach();
    api->CompleteWithResult(handle, 0, "", 77);
    ASSERT_EQ(f1.status(), kFutureStatusComplete);

    f1.OnCompletion(
        [](const Future<int>& res, void* user_data) {
          auto* c = static_cast<CallbackCtx*>(user_data);
          ASSERT_NE(res.result(), nullptr);
          c->observed = *res.result();
          c->manager.reset();
        },
        &ctx);
    EXPECT_EQ(ctx.observed, 77);
    EXPECT_EQ(ctx.manager, nullptr);

    f1.Release();
    // f2 still holds a reference until released, then `api` is deleted cleanly.
    ASSERT_EQ(f2.status(), kFutureStatusComplete);
    ASSERT_NE(f2.result(), nullptr);
    EXPECT_EQ(*f2.result(), 77);
    f2.Release();
  }
}

TEST_F(StorageDesktopLifetimeTest,
       ConcurrentSyncOnCompletionAndCompleteDestroyFutureManager) {
  // Stress one-shot orphan ownership handoff across synchronous OnCompletion
  // (deferred deletion in ReleaseFuture) and concurrent CompleteWithResult
  // (immediate deletion) under ASan/LSan and TSan.
  for (int round = 0; round < 50; ++round) {
    auto manager = std::make_unique<FutureManager>();
    int owner_tag = 0;
    manager->AllocFutureApi(&owner_tag, 2);
    ReferenceCountedFutureImpl* api = manager->GetFutureApi(&owner_tag);
    ASSERT_NE(api, nullptr);

    SafeFutureHandle<int> h1 = api->SafeAlloc<int>(0);
    SafeFutureHandle<int> h2 = api->SafeAlloc<int>(1);
    Future<int> f1 = MakeFuture(api, h1);
    Future<int> f2 = MakeFuture(api, h2);
    h1.Detach();
    api->CompleteWithResult(h1, 0, "", 10 + round);

    std::mutex sync_mu;
    std::condition_variable sync_cv;
    bool sync_cb_entered = false;
    bool complete_cb_entered = false;
    bool manager_destroyed = false;

    f2.OnCompletion([&](const Future<int>&) {
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        complete_cb_entered = true;
      }
      sync_cv.notify_all();
      std::unique_lock<std::mutex> lock(sync_mu);
      sync_cv.wait(lock, [&] { return manager_destroyed; });
    });
    f2.Release();

    std::thread t_complete([&, h = std::move(h2)]() mutable {
      api->CompleteWithResult(std::move(h), 0, "", 20 + round);
    });

    f1.OnCompletion([&](const Future<int>&) {
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        sync_cb_entered = true;
      }
      sync_cv.notify_all();
      {
        std::unique_lock<std::mutex> lock(sync_mu);
        sync_cv.wait(lock, [&] { return complete_cb_entered; });
      }
      manager.reset();
      {
        std::lock_guard<std::mutex> lock(sync_mu);
        manager_destroyed = true;
      }
      sync_cv.notify_all();
    });

    t_complete.join();
    f1.Release();
    EXPECT_TRUE(sync_cb_entered);
  }
}

TEST_F(StorageDesktopLifetimeTest,
       ControllerGetReferenceConcurrentWithDeleteStorage) {
  // Stress Controller::GetReference() racing with delete storage so
  // StorageReference construction + RegisterForCleanup must complete inside
  // LifetimeGate<StorageInternal> without UAF.
  server_->SetHandler([](const RecordedRequest&) {
    ScriptedResponse resp;
    resp.status = 200;
    resp.body = "payload";
    resp.latched = true;
    return resp;
  });
  storage_.reset();

  for (int i = 0; i < 30; ++i) {
    auto* storage = Storage::GetInstance(app_.get());
    ASSERT_NE(storage, nullptr);
    InstallFakeServer(storage, server_);

    Controller ctrl;
    std::vector<uint8_t> buf(64, 0);
    Future<size_t> f;
    {
      StorageReference ref = storage->GetReference("ctrl_race/file.bin");
      f = ref.GetBytes(buf.data(), buf.size(), nullptr, &ctrl);
    }

    struct EmplaceRef {
      const Controller* ctrl;
      operator StorageReference() const { return ctrl->GetReference(); }
    };

    // Non-relocating deque so CleanupNotifier addresses never move, and C++17
    // guaranteed copy elision via EmplaceRef constructs each StorageReference
    // directly in place while LifetimeGate is held (no post-guard move or
    // destruction racing with delete storage).
    std::deque<StorageReference> refs;
    std::mutex start_mu;
    std::condition_variable start_cv;
    bool started = false;
    std::atomic<bool> stop{false};

    std::thread reader([&] {
      // Construct and verify one reference before delete storage begins so the
      // test deterministically exercises Controller::GetReference().
      refs.emplace_back(EmplaceRef{&ctrl});
      EXPECT_TRUE(refs.back().is_valid());
      EXPECT_EQ(refs.back().full_path(), "/ctrl_race/file.bin");
      {
        std::lock_guard<std::mutex> lock(start_mu);
        started = true;
      }
      start_cv.notify_one();

      while (!stop.load(std::memory_order_acquire) && refs.size() < 2000) {
        refs.emplace_back(EmplaceRef{&ctrl});
      }
    });

    {
      std::unique_lock<std::mutex> lock(start_mu);
      start_cv.wait(lock, [&] { return started; });
    }
    delete storage;
    stop.store(true, std::memory_order_release);
    reader.join();

    EXPECT_FALSE(refs.empty());
    for (const StorageReference& r : refs) {
      EXPECT_FALSE(r.is_valid());
    }
    refs.clear();
    server_->ReleaseAllLatched();
  }
}

TEST_F(StorageDesktopLifetimeTest,
       PreStartPauseResumeRaceWithStartHttpAttempt) {
  // Exercise Pause() / Resume() / is_paused() racing with StartHttpAttempt()
  // transitioning phase_ to kInFlight before publishing active_attempt_.
  server_->SetHandler([](const RecordedRequest&) {
    ScriptedResponse resp;
    resp.status = 200;
    resp.body = "payload";
    resp.latched = true;
    return resp;
  });

  for (int i = 0; i < 20; ++i) {
    Controller ctrl;
    std::vector<uint8_t> buf(64, 0);
    StorageReference ref = storage_->GetReference("pause_race/file.bin");
    Future<size_t> f = ref.GetBytes(buf.data(), buf.size(), nullptr, &ctrl);
    // Pre-start Pause -> Resume must never fail spuriously or leave the
    // transfer stuck paused once StartHttpAttempt publishes active_attempt_.
    EXPECT_TRUE(ctrl.Pause());
    EXPECT_TRUE(ctrl.is_paused());
    EXPECT_TRUE(ctrl.Resume());
    EXPECT_FALSE(ctrl.is_paused());
    ASSERT_TRUE(server_->WaitForLatchedCount(1));
    server_->ReleaseAllLatched();
    ASSERT_TRUE(WaitUntil([&] { return f.status() == kFutureStatusComplete; }));
    EXPECT_EQ(f.error(), kErrorNone);
  }
}

}  // namespace
}  // namespace storage
}  // namespace firebase
