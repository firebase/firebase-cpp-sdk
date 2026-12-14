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

#include "database/src/desktop/core/repo.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/src/callback.h"
#include "app/src/filesystem.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/no_destructor.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/include/firebase/database/database_reference.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {
namespace {

namespace fs = std::filesystem;

constexpr char kEmulatorDatabaseUrl[] = "http://127.0.0.1:9000/?ns=test-ns";
constexpr char kStandardDatabaseUrl[] = "https://abc-xyz-123.firebaseio.com";
constexpr int kSchedulerTimeoutMs = 10000;

// Returns a never-completing auth token Future so
// PersistentConnection::TryScheduleReconnect() waits on the token future
// instead of opening a live network socket or DNS lookup if it runs before
// DatabaseInternal::GoOffline() queues Interrupt().
bool ReturnPendingAuthToken(App* /*app*/, void* /*args*/, void* out) {
  static NoDestructor<ReferenceCountedFutureImpl> future_api(0);
  if (out != nullptr) {
    auto handle = future_api->SafeAlloc<std::string>(
        ReferenceCountedFutureImpl::kNoFunctionIndex);
    *static_cast<Future<std::string>*>(out) =
        MakeFuture(future_api.get(), handle);
  }
  return true;
}

struct BarrierState {
  explicit BarrierState(std::function<void(Repo*)> fn)
      : callback_fn(std::move(fn)), done(0) {}
  std::function<void(Repo*)> callback_fn;
  Semaphore done;
};

void DrainRepoScheduler(Repo* repo, std::function<void(Repo*)> on_scheduler) {
  ASSERT_NE(repo, nullptr);
  auto state = std::make_shared<BarrierState>(std::move(on_scheduler));
  Repo::scheduler().Schedule(callback::NewCallback(
      [](Repo* scheduled_repo, std::shared_ptr<BarrierState> barrier) {
        if (barrier->callback_fn) {
          barrier->callback_fn(scheduled_repo);
        }
        barrier->done.Post();
      },
      repo, state));
  ASSERT_TRUE(state->done.TimedWait(kSchedulerTimeoutMs));
}

#if FIREBASE_PLATFORM_LINUX
class ScopedXdgDataHome {
 public:
  explicit ScopedXdgDataHome(const std::string& path) {
    const char* current = std::getenv("XDG_DATA_HOME");
    if (current != nullptr) {
      had_original_ = true;
      original_value_ = current;
    }
    setenv("XDG_DATA_HOME", path.c_str(), 1);
  }

  ~ScopedXdgDataHome() {
    if (had_original_) {
      setenv("XDG_DATA_HOME", original_value_.c_str(), 1);
    } else {
      unsetenv("XDG_DATA_HOME");
    }
  }

  ScopedXdgDataHome(const ScopedXdgDataHome&) = delete;
  ScopedXdgDataHome& operator=(const ScopedXdgDataHome&) = delete;

 private:
  bool had_original_ = false;
  std::string original_value_;
};
#endif  // FIREBASE_PLATFORM_LINUX

class RepoTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const ::testing::TestInfo* info =
        ::testing::UnitTest::GetInstance()->current_test_info();
    test_id_ = std::string(info->test_suite_name()) + "_" + info->name();
    temp_root_ = fs::path(::testing::TempDir()) / ("firebase_rtdb_" + test_id_);
    std::error_code ec;
    fs::remove_all(temp_root_, ec);
    ASSERT_TRUE(fs::create_directories(temp_root_, ec)) << ec.message();
  }

  void TearDown() override {
    std::error_code ec;
    for (const std::string& pkg : packages_to_cleanup_) {
      std::string dir = AppDataDir(pkg.c_str(), /*should_create=*/false);
      if (!dir.empty()) {
        fs::remove_all(dir, ec);
      }
    }
    fs::remove_all(temp_root_, ec);
  }

  std::string RegisterPackageForCleanup(const std::string& suffix) {
    std::string pkg =
        "com.google.firebase.repo_test." + test_id_ + "." + suffix;
    packages_to_cleanup_.push_back(pkg);
    return pkg;
  }

  std::unique_ptr<App> CreateTestApp(const char* database_url,
                                     const char* package_name) {
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_database_url(database_url);
    if (package_name != nullptr) {
      options.set_package_name(package_name);
    }
    std::unique_ptr<App> app(firebase::testing::CreateApp(options));
    app->function_registry()->RegisterFunction(
        ::firebase::internal::FnAuthGetTokenAsync, ReturnPendingAuthToken);
    return app;
  }

  std::string test_id_;
  fs::path temp_root_;
  std::vector<std::string> packages_to_cleanup_;
};

TEST_F(RepoTest, PersistenceDisabledWithEmulatorUrlDoesNotCrashOnWrite) {
#if FIREBASE_PLATFORM_LINUX
  fs::path xdg_dir = temp_root_ / "xdg_data";
  ScopedXdgDataHome scoped_xdg(xdg_dir.string());
#endif

  std::string package_name = RegisterPackageForCleanup("disabled_emulator");
  std::unique_ptr<App> app =
      CreateTestApp(kEmulatorDatabaseUrl, package_name.c_str());

  DatabaseInternal db(app.get());
  ASSERT_FALSE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("x");
  ref.SetValue(42);

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached =
        repo->server_sync_tree()->CalcCompleteEventCache(Path("x"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant(42));
    // Verify info_sync_tree_ is also initialized and accepts updates.
    repo->OnConnect();
    repo->OnDisconnect();
  });

  // With persistence disabled, DeferredInitialization must not create any
  // database persistence cache directory (App itself may still create
  // firebase-heartbeat under the app data root).
  std::string package_cache_dir =
      AppDataDir(package_name.c_str(), /*should_create=*/false);
  ASSERT_FALSE(package_cache_dir.empty());
  EXPECT_FALSE(fs::exists(package_cache_dir));
}

TEST_F(RepoTest, PersistenceDisabledSkipsAppDataDirAndEmptyPackageCheck) {
#if FIREBASE_PLATFORM_LINUX
  // Point XDG_DATA_HOME at a regular file so AppDataDir would fail with
  // ENOTDIR if called.
  fs::path blocking_file = temp_root_ / "not_a_directory";
  {
    std::ofstream out(blocking_file);
    out << "block";
  }
  ASSERT_TRUE(fs::is_regular_file(blocking_file));
  ScopedXdgDataHome scoped_xdg(blocking_file.string());
#endif

  // Leave package_name empty and use an emulator URL with ':' and '?'.
  std::unique_ptr<App> app = CreateTestApp(kEmulatorDatabaseUrl, "");

  DatabaseInternal db(app.get());
  ASSERT_FALSE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("first");
  ref.SetValue("hello");

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached =
        repo->server_sync_tree()->CalcCompleteEventCache(Path("first"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant("hello"));
    repo->OnConnect();
    repo->OnDisconnect();
  });
}

TEST_F(RepoTest, PersistenceEnabledFallsBackToNoopWhenPackageNameEmpty) {
#if FIREBASE_PLATFORM_LINUX
  fs::path xdg_dir = temp_root_ / "xdg_data";
  ScopedXdgDataHome scoped_xdg(xdg_dir.string());
#endif

  constexpr char kEmptyPkgHost[] = "empty-pkg-fallback.firebaseio.com";
  std::unique_ptr<App> app =
      CreateTestApp("https://empty-pkg-fallback.firebaseio.com", "");

  DatabaseInternal db(app.get());
  db.SetPersistenceEnabled(true);
  ASSERT_TRUE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("empty_pkg");
  ref.SetValue(7);

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached =
        repo->server_sync_tree()->CalcCompleteEventCache(Path("empty_pkg"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant(7));
    repo->OnConnect();
    repo->OnDisconnect();
  });

  std::string host_cache_dir =
      AppDataDir(kEmptyPkgHost, /*should_create=*/false);
  ASSERT_FALSE(host_cache_dir.empty());
  EXPECT_FALSE(fs::exists(host_cache_dir));
}

TEST_F(RepoTest, PersistenceEnabledFallsBackToNoopWhenAppDataDirFails) {
#if FIREBASE_PLATFORM_LINUX
  fs::path xdg_dir = temp_root_ / "xdg_data";
  ScopedXdgDataHome scoped_xdg(xdg_dir.string());
#endif

  // Place a regular file where a nested directory component is expected so
  // AppDataDir fails deterministically on Linux, macOS (ENOTDIR), and Windows
  // (non-directory already exists), even when running as root.
  std::string base_pkg = RegisterPackageForCleanup("app_data_fail");
  std::string base_dir = AppDataDir(base_pkg.c_str(), /*should_create=*/true);
  ASSERT_FALSE(base_dir.empty());

  fs::path blocking_file = fs::path(base_dir) / "blocking_file";
  {
    std::ofstream out(blocking_file);
    out << "block";
  }
  ASSERT_TRUE(fs::is_regular_file(blocking_file));
  std::string package_name = base_pkg + "/blocking_file";

  std::unique_ptr<App> app =
      CreateTestApp(kStandardDatabaseUrl, package_name.c_str());

  DatabaseInternal db(app.get());
  db.SetPersistenceEnabled(true);
  ASSERT_TRUE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("fallback_app_data");
  ref.SetValue(17);

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached = repo->server_sync_tree()->CalcCompleteEventCache(
        Path("fallback_app_data"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant(17));
    repo->OnConnect();
    repo->OnDisconnect();
  });
}

TEST_F(RepoTest, PersistenceEnabledFallsBackToNoopWhenLevelDbInitFails) {
#if FIREBASE_PLATFORM_LINUX
  fs::path xdg_dir = temp_root_ / "xdg_data";
  ScopedXdgDataHome scoped_xdg(xdg_dir.string());
#endif

  std::string package_name = RegisterPackageForCleanup("leveldb_fail");
  std::string db_rel_path = package_name + "/abc-xyz-123.firebaseio.com";
  std::string cache_dir =
      AppDataDir(db_rel_path.c_str(), /*should_create=*/true);
  ASSERT_FALSE(cache_dir.empty());

  // Place a corrupt CURRENT file (missing trailing newline) so LevelDB's
  // DB::Open fails while AppDataDir succeeds.
  {
    std::ofstream corrupt_current(fs::path(cache_dir) / "CURRENT",
                                  std::ios::binary);
    corrupt_current << "corrupt-manifest";
  }

  std::unique_ptr<App> app =
      CreateTestApp(kStandardDatabaseUrl, package_name.c_str());

  DatabaseInternal db(app.get());
  db.SetPersistenceEnabled(true);
  ASSERT_TRUE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("fallback_leveldb");
  ref.SetValue(99);

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached = repo->server_sync_tree()->CalcCompleteEventCache(
        Path("fallback_leveldb"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant(99));
    repo->OnConnect();
    repo->OnDisconnect();
  });
}

TEST_F(RepoTest, PersistenceEnabledSanitizesEmulatorUrlCachePath) {
#if FIREBASE_PLATFORM_LINUX
  fs::path xdg_dir = temp_root_ / "xdg_data";
  ScopedXdgDataHome scoped_xdg(xdg_dir.string());
#endif

  std::string package_name = RegisterPackageForCleanup("emulator_persist");
  std::unique_ptr<App> app =
      CreateTestApp(kEmulatorDatabaseUrl, package_name.c_str());

  DatabaseInternal db(app.get());
  db.SetPersistenceEnabled(true);
  ASSERT_TRUE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("emulator_key");
  ref.SetValue(123);

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached = repo->server_sync_tree()->CalcCompleteEventCache(
        Path("emulator_key"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant(123));
  });

  std::string expected_cache_dir = AppDataDir(
      (package_name + "/127.0.0.1_9000").c_str(), /*should_create=*/false);
  ASSERT_FALSE(expected_cache_dir.empty());
  EXPECT_TRUE(fs::exists(fs::path(expected_cache_dir) / "CURRENT"));
}

TEST_F(RepoTest, PersistenceEnabledPreservesStandardHostnameCachePath) {
#if FIREBASE_PLATFORM_LINUX
  fs::path xdg_dir = temp_root_ / "xdg_data";
  ScopedXdgDataHome scoped_xdg(xdg_dir.string());
#endif

  std::string package_name = RegisterPackageForCleanup("standard_persist");
  std::unique_ptr<App> app =
      CreateTestApp(kStandardDatabaseUrl, package_name.c_str());

  DatabaseInternal db(app.get());
  db.SetPersistenceEnabled(true);
  ASSERT_TRUE(db.persistence_enabled());

  db.GoOffline();
  DatabaseReference ref = db.GetReference("standard_key");
  ref.SetValue("persisted");

  DrainRepoScheduler(db.repo(), [](Repo* repo) {
    ASSERT_NE(repo->server_sync_tree(), nullptr);
    Optional<Variant> cached = repo->server_sync_tree()->CalcCompleteEventCache(
        Path("standard_key"), {});
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(*cached, Variant("persisted"));
  });

  std::string expected_cache_dir =
      AppDataDir((package_name + "/abc-xyz-123.firebaseio.com").c_str(),
                 /*should_create=*/false);
  ASSERT_FALSE(expected_cache_dir.empty());
  EXPECT_TRUE(fs::exists(fs::path(expected_cache_dir) / "CURRENT"));
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
