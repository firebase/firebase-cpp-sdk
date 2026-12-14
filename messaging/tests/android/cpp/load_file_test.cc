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

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include "app/src/log.h"
#include "gtest/gtest.h"
#include "messaging/src/android/cpp/messaging_internal.h"

namespace firebase {
namespace messaging {
namespace internal {
namespace {

struct CapturedLogs {
  int error_count = 0;
  int assert_count = 0;
};

void CaptureLogCallback(LogLevel log_level, const char* /*message*/,
                        void* callback_data) {
  auto* logs = static_cast<CapturedLogs*>(callback_data);
  if (log_level == kLogLevelError) {
    ++logs->error_count;
  } else if (log_level == kLogLevelAssert) {
    ++logs->assert_count;
  }
}

class MessagingLoadFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    prev_callback_ = LogGetCallback(&prev_callback_data_);
    LogSetCallback(CaptureLogCallback, &logs_);

    std::string tmpl = ::testing::TempDir() + "/fcm_load_file_test_XXXXXX";
    std::vector<char> mutable_tmpl(tmpl.begin(), tmpl.end());
    mutable_tmpl.push_back('\0');
    char* created = mkdtemp(mutable_tmpl.data());
    ASSERT_NE(created, nullptr);
    temp_dir_ = created;
  }

  void TearDown() override {
    for (const std::string& path : files_to_cleanup_) {
      chmod(path.c_str(), 0600);
      remove(path.c_str());
    }
    if (!temp_dir_.empty()) {
      rmdir(temp_dir_.c_str());
    }
    LogSetCallback(prev_callback_, prev_callback_data_);
  }

  std::string CreateFile(const std::string& filename,
                         const std::string& content) {
    const std::string path = temp_dir_ + "/" + filename;
    FILE* file = fopen(path.c_str(), "wb");
    EXPECT_NE(file, nullptr);
    if (file != nullptr) {
      if (!content.empty()) {
        EXPECT_EQ(fwrite(content.data(), 1, content.size(), file),
                  content.size());
      }
      EXPECT_EQ(fclose(file), 0);
      files_to_cleanup_.push_back(path);
    }
    return path;
  }

  CapturedLogs logs_;
  LogCallback prev_callback_ = nullptr;
  void* prev_callback_data_ = nullptr;
  std::string temp_dir_;
  std::vector<std::string> files_to_cleanup_;
};

TEST_F(MessagingLoadFileTest, ReturnsNulloptForNullPathWithoutAssert) {
  std::optional<std::string> result = LoadFile(nullptr);
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_GT(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, ReturnsNulloptForMissingFileWithoutAssert) {
  const std::string missing_path = temp_dir_ + "/does_not_exist";
  std::optional<std::string> result = LoadFile(missing_path.c_str());
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_GT(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, ReturnsEmptyStringForEmptyFile) {
  const std::string path = CreateFile("empty_storage", "");
  std::optional<std::string> result = LoadFile(path.c_str());
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->empty());
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_EQ(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, LoadsBinaryPayloadWithEmbeddedNuls) {
  const std::string payload("\x04\x00\x00\x00\x01\x02\x00\x03", 8);
  const std::string path = CreateFile("binary_storage", payload);
  std::optional<std::string> result = LoadFile(path.c_str());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, payload);
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_EQ(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, RejectsDirectoryPathWithoutAssert) {
  std::optional<std::string> result = LoadFile(temp_dir_.c_str());
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_GT(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, ReturnsNulloptForUnreadableFileWithoutAssert) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "Root ignores file permission bits.";
  }
  const std::string path = CreateFile("unreadable_storage", "secret");
  ASSERT_EQ(chmod(path.c_str(), 0000), 0);
  std::optional<std::string> result = LoadFile(path.c_str());
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_GT(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, ReturnsNulloptForOversizedFileWithoutAssert) {
  const std::string payload(64, 'a');
  const std::string path = CreateFile("oversized_storage", payload);
  std::optional<std::string> result =
      LoadFile(path.c_str(), /*max_size=*/payload.size() - 1);
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_GT(logs_.error_count, 0);
}

TEST_F(MessagingLoadFileTest, LoadsFileAtExactMaxSizeBoundary) {
  const std::string payload("0123456789abcdef0123456789abcdef");
  const std::string path = CreateFile("exact_size_storage", payload);
  std::optional<std::string> result =
      LoadFile(path.c_str(), /*max_size=*/payload.size());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, payload);
  EXPECT_EQ(logs_.assert_count, 0);
  EXPECT_EQ(logs_.error_count, 0);
}

}  // namespace
}  // namespace internal
}  // namespace messaging
}  // namespace firebase
