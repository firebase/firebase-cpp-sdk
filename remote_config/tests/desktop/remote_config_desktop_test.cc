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

#include "remote_config/src/desktop/remote_config_desktop.h"

#include <chrono>  // NOLINT
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <utility>

#include "app/rest/transport_builder.h"
#include "app/rest/transport_interface.h"
#include "app/rest/util.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "firebase/app.h"
#include "firebase/future.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "remote_config/src/common.h"
#include "remote_config/src/desktop/config_data.h"
#include "remote_config/src/desktop/file_manager.h"
#include "remote_config/src/desktop/metadata.h"
#include "remote_config/src/include/firebase/remote_config.h"

namespace firebase {
namespace remote_config {
namespace internal {

class RemoteConfigDesktopTest : public ::testing::Test {
 protected:
  void SetUp() override {
    app_ = testing::CreateApp();

    FutureData::Create();
    file_manager_ =
        new RemoteConfigFileManager("remote_config_data_test", *app_);
    SetUpInstance();
  }

  void TearDown() override {
    delete instance_;
    delete configs_;
    delete file_manager_;
    FutureData::Destroy();
    delete app_;
  }

  // Remove previous instance and create the new one. New instance will load
  // data from file, so we need to create file with data.
  //
  // After calling this function the `instance->configs_` must to be equal to
  // the `configs_`.
  void SetUpInstance() {
    // !!! Remove previous instance at first, because Client can save data in
    // background when you will rewriting the same file.
    delete instance_;
    SetupContent();
    EXPECT_TRUE(file_manager_->Save(*configs_));
    instance_ = new RemoteConfigInternal(*app_, *file_manager_);
  }

  // Remove previous content and create the new one.
  void SetupContent() {
    uint64_t milliseconds_since_epoch =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();

    // Set this timestamp to guarantee passing fetching conditions.
    NamespacedConfigData fetched(
        NamespaceKeyValueMap(
            {{"namespace2", {{"key1", "value1"}, {"key2", "value2"}}}}),
        milliseconds_since_epoch - 2 * 1000 * kDefaultCacheExpiration);
    NamespacedConfigData active(
        NamespaceKeyValueMap({{RemoteConfigInternal::kDefaultNamespace,
                               {{"key_bool", "f"},
                                {"key_long", "55555"},
                                {"key_double", "100.5"},
                                {"key_string", "aaa"},
                                {"key_data", "zzz"}}}}),
        1234567);
    NamespacedConfigData defaults(NamespaceKeyValueMap({}), 9999999);
    RemoteConfigMetadata metadata;
    metadata.set_info(ConfigInfo({1498757224, kLastFetchStatusPending,
                                  kFetchFailureReasonThrottled, 1498758888}));
    metadata.set_digest_by_namespace(
        MetaDigestMap({{"namespace1", "digest1"}, {"namespace2", "digest2"}}));
    metadata.AddSetting(kConfigSettingDeveloperMode, "1");

    delete configs_;
    configs_ = new LayeredConfigs(fetched, active, defaults, metadata);
  }

  firebase::App* app_ = nullptr;

  RemoteConfigInternal* instance_ = nullptr;
  LayeredConfigs* configs_ = nullptr;
  RemoteConfigFileManager* file_manager_ = nullptr;
};

// Can't load `configs_` from file without permissions.
TEST_F(RemoteConfigDesktopTest, FailedLoadFromFile) {
  RemoteConfigInternal instance(
      *app_, RemoteConfigFileManager("not_found_file", *app_));
  EXPECT_EQ(LayeredConfigs(), instance.configs_);
}

TEST_F(RemoteConfigDesktopTest, SuccessLoadFromFile) {
  EXPECT_EQ(*configs_, instance_->configs_);
}

// Check async saving working well.
TEST_F(RemoteConfigDesktopTest, SuccessAsyncSaveToFile) {
  // Let change the `configs_` variable.
  instance_->configs_.fetched = NamespacedConfigData(
      NamespaceKeyValueMap(
          {{"new_namespace1",
            {{"new_key1", "new_value1"}, {"new_key2", "new_value2"}}}}),
      999999);

  instance_->save_channel_.Put();

  // Need to wait until background thread will save `configs_` to the file.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  LayeredConfigs new_content;
  EXPECT_TRUE(file_manager_->Load(&new_content));
  EXPECT_EQ(new_content, instance_->configs_);
}

TEST_F(RemoteConfigDesktopTest, SetDefaultsKeyValueVariant) {
  {
    SetUpInstance();

    Variant vector_variant;
    std::vector<Variant>* std_vector_variant =
        new std::vector<Variant>(1, Variant::FromMutableBlob("123", 4));
    vector_variant.AssignVector(&std_vector_variant);

    ConfigKeyValueVariant defaults[] = {
        ConfigKeyValueVariant{"key_bool", Variant(true)},
        ConfigKeyValueVariant{"key_blob",
                              Variant::FromMutableBlob("123456789", 9)},
        ConfigKeyValueVariant{"key_string", Variant("black")},
        ConfigKeyValueVariant{"key_long", Variant(120)},
        ConfigKeyValueVariant{"key_double", Variant(600.5)},
        // Will be ignored, this type is not supported.
        ConfigKeyValueVariant{"key_vector_variant", vector_variant}};

    instance_->SetDefaults(defaults, 6);
    configs_->defaults.SetNamespace(
        {
            {"key_bool", "true"},
            {"key_blob", "123456789"},
            {"key_string", "black"},
            {"key_long", "120"},
            {"key_double", "600.5000000000000000"},
        },
        RemoteConfigInternal::kDefaultNamespace);
    EXPECT_EQ(*configs_, instance_->configs_);
  }
  {
    SetUpInstance();
    // `defaults` contains two keys `height`. The last one must to be applied.
    ConfigKeyValueVariant defaults[] = {
        ConfigKeyValueVariant{"height", Variant(100)},
        ConfigKeyValueVariant{"height", Variant(500)},
        ConfigKeyValueVariant{"width", Variant("120cm")}};
    instance_->SetDefaults(defaults, 3);
    configs_->defaults.SetNamespace({{"height", "500"}, {"width", "120cm"}},
                                    RemoteConfigInternal::kDefaultNamespace);
    EXPECT_EQ(*configs_, instance_->configs_);
  }
}

TEST_F(RemoteConfigDesktopTest, SetDefaultsKeyValue) {
  {
    SetUpInstance();
    ConfigKeyValue defaults[] = {ConfigKeyValue{"height", "100"},
                                 ConfigKeyValue{"height", "500"},
                                 ConfigKeyValue{"width", "120cm"}};
    instance_->SetDefaults(defaults, 3);
    configs_->defaults.SetNamespace({{"height", "500"}, {"width", "120cm"}},
                                    RemoteConfigInternal::kDefaultNamespace);
    EXPECT_EQ(*configs_, instance_->configs_);
  }
  {
    SetUpInstance();
    ConfigKeyValue defaults[] = {ConfigKeyValue{"height", "100"},
                                 ConfigKeyValue{"height", "500"},
                                 ConfigKeyValue{"width", "120cm"}};
    instance_->SetDefaults(defaults, 3);
    configs_->defaults.SetNamespace({{"height", "500"}, {"width", "120cm"}},
                                    RemoteConfigInternal::kDefaultNamespace);
    EXPECT_EQ(*configs_, instance_->configs_);
  }
}

TEST_F(RemoteConfigDesktopTest, GetAndSetConfigSetting) {
  EXPECT_EQ(instance_->GetConfigSetting(kConfigSettingDeveloperMode), "1");
  instance_->SetConfigSetting(kConfigSettingDeveloperMode, "0");
  EXPECT_EQ(instance_->GetConfigSetting(kConfigSettingDeveloperMode), "0");
}

TEST_F(RemoteConfigDesktopTest, GetBoolean) {
  {
    EXPECT_FALSE(instance_->GetBoolean("key_bool", nullptr));
  }
  {
    ValueInfo info;
    EXPECT_FALSE(instance_->GetBoolean("key_bool", &info));
    EXPECT_TRUE(info.conversion_successful);
    EXPECT_EQ(info.source, kValueSourceRemoteValue);
  }
}

TEST_F(RemoteConfigDesktopTest, GetLong) {
  {
    EXPECT_EQ(instance_->GetLong("key_long", nullptr), 55555);
  }
  {
    ValueInfo info;
    EXPECT_EQ(instance_->GetLong("key_long", &info), 55555);
    EXPECT_TRUE(info.conversion_successful);
    EXPECT_EQ(info.source, kValueSourceRemoteValue);
  }
}

TEST_F(RemoteConfigDesktopTest, GetDouble) {
  {
    EXPECT_EQ(instance_->GetDouble("key_double", nullptr), 100.5);
  }
  {
    ValueInfo info;
    EXPECT_EQ(instance_->GetDouble("key_double", &info), 100.5);
    EXPECT_TRUE(info.conversion_successful);
    EXPECT_EQ(info.source, kValueSourceRemoteValue);
  }
}

TEST_F(RemoteConfigDesktopTest, GetString) {
  {
    EXPECT_EQ(instance_->GetString("key_string", nullptr), "aaa");
  }
  {
    ValueInfo info;
    EXPECT_EQ(instance_->GetString("key_string", &info), "aaa");
    EXPECT_TRUE(info.conversion_successful);
    EXPECT_EQ(info.source, kValueSourceRemoteValue);
  }
}

TEST_F(RemoteConfigDesktopTest, GetData) {
  {
    EXPECT_THAT(instance_->GetData("key_data", nullptr),
                ::testing::Eq(std::vector<unsigned char>{'z', 'z', 'z'}));
  }
  {
    ValueInfo info;
    EXPECT_THAT(instance_->GetData("key_data", &info),
                ::testing::Eq(std::vector<unsigned char>{'z', 'z', 'z'}));
    EXPECT_TRUE(info.conversion_successful);
    EXPECT_EQ(info.source, kValueSourceRemoteValue);
  }
}

TEST_F(RemoteConfigDesktopTest, GetKeys) {
  {
    EXPECT_THAT(instance_->GetKeys(), ::testing::Eq(std::vector<std::string>{
                                          "key_bool", "key_data", "key_double",
                                          "key_long", "key_string"}));
  }
}

TEST_F(RemoteConfigDesktopTest, GetKeysByPrefix) {
  {
    EXPECT_THAT(
        instance_->GetKeysByPrefix("key"),
        ::testing::Eq(std::vector<std::string>{
            "key_bool", "key_data", "key_double", "key_long", "key_string"}));
  }
  {
    EXPECT_THAT(
        instance_->GetKeysByPrefix("key_d"),
        ::testing::Eq(std::vector<std::string>{"key_data", "key_double"}));
  }
}

TEST_F(RemoteConfigDesktopTest, GetInfo) {
  ConfigInfo info = instance_->GetInfo();
  EXPECT_EQ(info.fetch_time, 1498757224);
  EXPECT_EQ(info.last_fetch_status, kLastFetchStatusPending);
  EXPECT_EQ(info.last_fetch_failure_reason, kFetchFailureReasonThrottled);
  EXPECT_EQ(info.throttled_end_time, 1498758888);
}

TEST_F(RemoteConfigDesktopTest, EnsureInitialized) {
  Future<ConfigInfo> future = instance_->EnsureInitialized();
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kFutureStatusSuccess);
  ASSERT_NE(future.result(), nullptr);
  const ConfigInfo& info = *future.result();
  EXPECT_EQ(info.fetch_time, 1498757224u);
  EXPECT_EQ(info.last_fetch_status, kLastFetchStatusPending);
  EXPECT_EQ(info.last_fetch_failure_reason, kFetchFailureReasonThrottled);
  EXPECT_EQ(info.throttled_end_time, 1498758888u);
}

TEST_F(RemoteConfigDesktopTest, ActivateFetched) {
  {
    SetUpInstance();

    instance_->configs_.fetched = NamespacedConfigData();
    instance_->configs_.active = NamespacedConfigData(
        NamespaceKeyValueMap({{"namespace:active", {{"key", "aaa"}}}}), 999999);

    // Will not activate, because the `fetched` configs is empty.
    EXPECT_FALSE(instance_->ActivateFetched());
  }
  {
    SetUpInstance();

    instance_->configs_.fetched = NamespacedConfigData(
        NamespaceKeyValueMap({{"namespace", {{"key", "aaa"}}}}), 999999);
    instance_->configs_.active = NamespacedConfigData(
        NamespaceKeyValueMap({{"namespace", {{"key", "aaa"}}}}), 999999);

    // Will not activate, because the `fetched` configs equal to the `active`
    // configs, they have the same timestamp.
    EXPECT_FALSE(instance_->ActivateFetched());
  }
  {
    SetUpInstance();
    instance_->configs_.fetched = NamespacedConfigData(
        NamespaceKeyValueMap({{"namespace:fetched", {{"key1", "aaa"}}}}),
        9999999999);
    instance_->configs_.active = NamespacedConfigData(
        NamespaceKeyValueMap({{"namespace:active", {{"key2", "zzz"}}}}),
        999999);

    // Will activate, because the `fetched` configs timestamp more than the
    // `active` configs timestamp.
    EXPECT_TRUE(instance_->ActivateFetched());
    EXPECT_EQ(instance_->configs_.fetched, instance_->configs_.active);
  }
}

TEST_F(RemoteConfigDesktopTest, Fetch) {
  {
    // Will fetch, because cache_expiration_in_seconds == 0.
    SetUpInstance();
    Future<void> future = instance_->Fetch(0);
    EXPECT_EQ(future.status(), firebase::kFutureStatusPending);
    for (int i = 0; i < 50 && future.status() == firebase::kFutureStatusPending;
         ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_EQ(future.status(), firebase::kFutureStatusComplete);
  }
  {
    // Will fetch, because cache is older than cache_expiration_in_seconds.
    // We setup fetch.timestamp as
    // milliseconds_since_epoch - 2*1000*cache_expiration_in_seconds;
    SetUpInstance();
    Future<void> future = instance_->Fetch(kDefaultCacheExpiration);
    EXPECT_EQ(future.status(), firebase::kFutureStatusPending);
    for (int i = 0; i < 50 && future.status() == firebase::kFutureStatusPending;
         ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_EQ(future.status(), firebase::kFutureStatusComplete);
  }
  {
    // Will NOT fetch, because cache is newer than kDefaultCacheExpiration
    SetUpInstance();
    Future<void> future = instance_->Fetch(10 * kDefaultCacheExpiration);
    EXPECT_EQ(future.status(), firebase::kFutureStatusComplete);
  }
}

TEST_F(RemoteConfigDesktopTest, FetchAndActivateMultipleTimesUpdatesValues) {
  struct MockHttpResponse {
    std::vector<std::string> headers;
    std::string body;
  };

  static std::deque<MockHttpResponse>* g_responses = nullptr;
  class SequentialTransport : public rest::Transport {
   private:
    void PerformInternal(
        rest::Request* request, rest::Response* response,
        flatbuffers::unique_ptr<rest::Controller>* controller_out) override {
      if (g_responses == nullptr || g_responses->empty()) {
        const char* kHttp500 = "HTTP/1.1 500 Internal Server Error\r\n";
        response->ProcessHeader(kHttp500, strlen(kHttp500));
        response->ProcessHeader(rest::util::kCrLf, strlen(rest::util::kCrLf));
        response->MarkCompleted();
        return;
      }
      MockHttpResponse next = std::move(g_responses->front());
      g_responses->pop_front();
      for (const std::string& header : next.headers) {
        std::string line = header + rest::util::kCrLf;
        response->ProcessHeader(line.c_str(), line.size());
      }
      response->ProcessHeader(rest::util::kCrLf, strlen(rest::util::kCrLf));
      if (!next.body.empty()) {
        response->ProcessBody(next.body.data(), next.body.size());
      }
      response->MarkCompleted();
    }
  };

  std::deque<MockHttpResponse> responses = {
      {{"HTTP/1.1 200 OK", "ETag: \"etag-1\""},
       R"({"entries": {"test_key": "value_a"}, "state": "UPDATE"})"},
      {{"HTTP/1.1 200 OK", "ETag: \"etag-2\""},
       R"({"entries": {"test_key": "value_b"}, "state": "UPDATE"})"},
      {{"HTTP/1.1 200 OK", "ETag: \"etag-2\""}, R"({"state": "NO_CHANGE"})"},
  };

  struct ScopedTransportGuard {
    ScopedTransportGuard(std::deque<MockHttpResponse>* queue,
                         RemoteConfigInternal** instance_ptr)
        : instance_ptr_(instance_ptr) {
      g_responses = queue;
      rest::SetTransportBuilder([]() -> std::unique_ptr<rest::Transport> {
        return std::make_unique<SequentialTransport>();
      });
    }
    ~ScopedTransportGuard() {
      // Destroy instance_ before tearing down the transport builder and
      // `responses` so any in-flight scheduler worker thread joins first.
      delete *instance_ptr_;
      *instance_ptr_ = nullptr;
      rest::SetTransportBuilder(nullptr);
      g_responses = nullptr;
    }
    RemoteConfigInternal** instance_ptr_;
  };

  ScopedTransportGuard guard(&responses, &instance_);
  SetUpInstance();

  ConfigSettings settings = instance_->GetConfigSettings();
  settings.minimum_fetch_interval_in_milliseconds = 0;
  instance_->SetConfigSettings(settings);

  auto wait_for_fetch = [](const Future<bool>& future) {
    for (int i = 0;
         i < 100 && future.status() == firebase::kFutureStatusPending; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  };

  // FetchAndActivate 1: receives and activates value_a.
  Future<bool> fetch1 = instance_->FetchAndActivate();
  wait_for_fetch(fetch1);
  ASSERT_EQ(fetch1.status(), firebase::kFutureStatusComplete);
  ASSERT_EQ(fetch1.error(), kFutureStatusSuccess);
  ASSERT_NE(fetch1.result(), nullptr);
  EXPECT_TRUE(*fetch1.result());
  EXPECT_EQ(instance_->GetString("test_key", nullptr), "value_a");

  // Ensure fetched timestamp advances strictly past active timestamp.
  std::this_thread::sleep_for(std::chrono::milliseconds(5));

  // FetchAndActivate 2: receives and activates updated value_b without
  // restarting the app.
  Future<bool> fetch2 = instance_->FetchAndActivate();
  wait_for_fetch(fetch2);
  ASSERT_EQ(fetch2.status(), firebase::kFutureStatusComplete);
  ASSERT_EQ(fetch2.error(), kFutureStatusSuccess);
  ASSERT_NE(fetch2.result(), nullptr);
  EXPECT_TRUE(*fetch2.result());
  EXPECT_EQ(instance_->GetString("test_key", nullptr), "value_b");

  std::this_thread::sleep_for(std::chrono::milliseconds(5));

  // FetchAndActivate 3: receives NO_CHANGE and keeps value_b.
  Future<bool> fetch3 = instance_->FetchAndActivate();
  wait_for_fetch(fetch3);
  ASSERT_EQ(fetch3.status(), firebase::kFutureStatusComplete);
  ASSERT_EQ(fetch3.error(), kFutureStatusSuccess);
  ASSERT_NE(fetch3.result(), nullptr);
  EXPECT_TRUE(*fetch3.result());
  EXPECT_EQ(instance_->GetString("test_key", nullptr), "value_b");
}

TEST_F(RemoteConfigDesktopTest, TestIsBoolTrue) {
  // Confirm all the values that ARE BoolTrue.
  EXPECT_TRUE(RemoteConfigInternal::IsBoolTrue("1"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolTrue("true"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolTrue("t"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolTrue("on"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolTrue("yes"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolTrue("y"));

  // Ensure all the BoolFalse values are not BoolTrue.
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("0"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("false"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("f"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("no"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("n"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("off"));

  // Confirm a few random values.
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("apple"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("Yes"));  // lower case only
  EXPECT_FALSE(
      RemoteConfigInternal::IsBoolTrue("100"));  // only the number 1 exactly
  EXPECT_FALSE(
      RemoteConfigInternal::IsBoolTrue("-1"));  // only the number 1 exactly
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("1.0"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("True"));   // lower-case only
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("False"));  // lower-case only
  EXPECT_FALSE(RemoteConfigInternal::IsBoolTrue("N"));      // lower-case only
}

TEST_F(RemoteConfigDesktopTest, TestIsBoolFalse) {
  // Ensure all the BoolFalse values are not BoolTrue.
  EXPECT_TRUE(RemoteConfigInternal::IsBoolFalse("0"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolFalse("false"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolFalse("f"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolFalse("no"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolFalse("n"));
  EXPECT_TRUE(RemoteConfigInternal::IsBoolFalse("off"));

  // Confirm that the BoolTrue values are not BoolFalse.
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("1"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("true"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("t"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("on"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("yes"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("y"));

  // Confirm a few random values.
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("apple"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("Yes"));  // lower case only
  EXPECT_FALSE(
      RemoteConfigInternal::IsBoolFalse("100"));  // only the number 1 exactly
  EXPECT_FALSE(
      RemoteConfigInternal::IsBoolFalse("-1"));  // only the number 1 exactly
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("1.0"));
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("True"));   // lower-case only
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("False"));  // lower-case only
  EXPECT_FALSE(RemoteConfigInternal::IsBoolFalse("N"));      // lower-case only
}

TEST_F(RemoteConfigDesktopTest, TestIsLong) {
  EXPECT_TRUE(RemoteConfigInternal::IsLong("0"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("1"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("2"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("+0"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("+3"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("-5"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("8249"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("-718129"));
  EXPECT_TRUE(RemoteConfigInternal::IsLong("+9173923192819"));

  EXPECT_FALSE(RemoteConfigInternal::IsLong("0.0"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong(" 5"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("9 "));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("- 8"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("-0-"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("-+0"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("0-0"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("1-1"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("12345+"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("12345-"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("12345abc"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("++81020"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("--32391"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("2+2=4"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("234,456"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("234.1"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("829.0"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong("1e100"));
  EXPECT_FALSE(RemoteConfigInternal::IsLong(""));
  EXPECT_FALSE(RemoteConfigInternal::IsLong(" "));
}

TEST_F(RemoteConfigDesktopTest, TestIsDouble) {
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("0"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("1"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("2"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("+0"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("+3"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("-5"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("1."));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("8249"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("-718129"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("+9173923192819"));

  EXPECT_TRUE(RemoteConfigInternal::IsDouble("1e10"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("1.2e9729"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("48.3e-39"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble(".4e+9"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("-.289e11"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("-7293e+72"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("+489e322"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("10E10"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("10E-10"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("-10E+10"));
  EXPECT_TRUE(RemoteConfigInternal::IsDouble("+10E-10"));

  EXPECT_FALSE(RemoteConfigInternal::IsDouble("1.2e"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("1.9.2"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("1.3e8e2"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("-13-e8"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("98e4.3"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble(" 1"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("8 "));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("56.8f-29"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("-793e+89apple"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("489EEE"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("489EEE123"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble(""));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble(" "));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("e"));
  EXPECT_FALSE(RemoteConfigInternal::IsDouble("."));
}

TEST_F(RemoteConfigDesktopTest, SetCustomSignals) {
  std::map<std::string, Variant> signals = {{"key_string", Variant("val")},
                                            {"key_int", Variant(123)},
                                            {"key_double", Variant(45.6)}};
  Future<void> future = instance_->SetCustomSignals(signals);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kFutureStatusSuccess);

  Future<void> last_result = instance_->SetCustomSignalsLastResult();
  EXPECT_EQ(last_result.status(), kFutureStatusComplete);
  EXPECT_EQ(last_result.error(), kFutureStatusSuccess);

  const MetaCustomSignalsMap& stored_signals =
      instance_->configs_.metadata.custom_signals();
  EXPECT_EQ(stored_signals.size(), 3);
  EXPECT_EQ(stored_signals.at("key_string"), Variant("val"));
  EXPECT_EQ(stored_signals.at("key_int"), Variant(123));
  EXPECT_EQ(stored_signals.at("key_double"), Variant(45.6));

  // Verify that rest_ holds a reference to configs_ and immediately reflects
  // the updated signals.
  const MetaCustomSignalsMap& rest_signals =
      instance_->rest_.metadata().custom_signals();
  EXPECT_EQ(rest_signals.size(), 3);
  EXPECT_EQ(rest_signals.at("key_string"), Variant("val"));
  EXPECT_EQ(rest_signals.at("key_int"), Variant(123));
  EXPECT_EQ(rest_signals.at("key_double"), Variant(45.6));
}

TEST_F(RemoteConfigDesktopTest, SetCustomSignalsMergeAndRemove) {
  std::map<std::string, Variant> initial_signals = {
      {"key1", Variant("val1")},
      {"key2", Variant(100)},
      {"key3", Variant("to_remove")}};
  EXPECT_EQ(instance_->SetCustomSignals(initial_signals).error(),
            kFutureStatusSuccess);

  std::map<std::string, Variant> updated_signals = {
      {"key2", Variant(200)},
      {"key3", Variant::Null()},
      {"key4", Variant("new_val")}};
  EXPECT_EQ(instance_->SetCustomSignals(updated_signals).error(),
            kFutureStatusSuccess);

  const MetaCustomSignalsMap& stored_signals =
      instance_->configs_.metadata.custom_signals();
  EXPECT_EQ(stored_signals.size(), 3);
  EXPECT_EQ(stored_signals.at("key1"), Variant("val1"));
  EXPECT_EQ(stored_signals.at("key2"), Variant(200));
  EXPECT_EQ(stored_signals.at("key4"), Variant("new_val"));
  EXPECT_EQ(stored_signals.find("key3"), stored_signals.end());
}

TEST_F(RemoteConfigDesktopTest, SetCustomSignalsValidation) {
  // Key length > 256
  std::string long_key(257, 'k');
  std::map<std::string, Variant> invalid_key = {{long_key, Variant("val")}};
  Future<void> future_key = instance_->SetCustomSignals(invalid_key);
  EXPECT_EQ(future_key.error(), kFutureStatusFailure);

  // String value length > 500
  std::string long_val(501, 'v');
  std::map<std::string, Variant> invalid_val = {{"key", Variant(long_val)}};
  Future<void> future_val = instance_->SetCustomSignals(invalid_val);
  EXPECT_EQ(future_val.error(), kFutureStatusFailure);

  // Invalid Variant type (vector)
  std::vector<Variant> vec = {Variant(1)};
  std::map<std::string, Variant> invalid_type = {{"key", Variant(vec)}};
  Future<void> future_type = instance_->SetCustomSignals(invalid_type);
  EXPECT_EQ(future_type.error(), kFutureStatusFailure);

  // Max count > 100
  std::map<std::string, Variant> too_many_signals;
  for (int i = 0; i < 101; ++i) {
    too_many_signals["key_" + std::to_string(i)] = Variant(i);
  }
  Future<void> future_count = instance_->SetCustomSignals(too_many_signals);
  EXPECT_EQ(future_count.error(), kFutureStatusFailure);
}

TEST_F(RemoteConfigDesktopTest, SetCustomSignalsPersistence) {
  std::map<std::string, Variant> signals = {
      {"persisted_key", Variant("persisted_val")},
      {"persisted_num", Variant(999)}};
  EXPECT_EQ(instance_->SetCustomSignals(signals).error(), kFutureStatusSuccess);

  // Wait briefly for the async save thread to write to disk
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // Create a new instance with the same file manager and verify it loads the
  // signals
  RemoteConfigInternal new_instance(*app_, *file_manager_);
  const MetaCustomSignalsMap& loaded_signals =
      new_instance.configs_.metadata.custom_signals();
  EXPECT_EQ(loaded_signals.size(), 2);
  EXPECT_EQ(loaded_signals.at("persisted_key"), Variant("persisted_val"));
  EXPECT_EQ(loaded_signals.at("persisted_num"), Variant(999));
}

TEST(RemoteConfigInstanceTest,
     DestroyAppBeforeRemoteConfigClearsCachedInstance) {
  App* app = testing::CreateApp();
  ASSERT_NE(app, nullptr);
  RemoteConfig* remote_config1 = RemoteConfig::GetInstance(app);
  ASSERT_NE(remote_config1, nullptr);

  // Deleting the App first cleans up remote_config1 and removes it from the
  // per-App map, so a recreated App gets a new RemoteConfig.
  delete app;
  app = testing::CreateApp();
  ASSERT_NE(app, nullptr);
  RemoteConfig* remote_config2 = RemoteConfig::GetInstance(app);
  ASSERT_NE(remote_config2, nullptr);
  EXPECT_NE(remote_config2, remote_config1);

  // Deleting the already cleaned-up remote_config1 must not evict
  // remote_config2, even if the allocator reused the App's address.
  delete remote_config1;
  EXPECT_EQ(RemoteConfig::GetInstance(app), remote_config2);

  delete remote_config2;
  delete app;
}

TEST(RemoteConfigInstanceTest, GetInstanceReturnsNullWhenInitializationFails) {
  App* app = testing::CreateApp();
  ASSERT_NE(app, nullptr);

  RemoteConfigInternal::SetInitializationFailsForTesting(true);
  // GetInstance() also has to delete the instance it could not initialize;
  // only a leak checker can see that part.
  RemoteConfig* failed_remote_config = RemoteConfig::GetInstance(app);
  RemoteConfigInternal::SetInitializationFailsForTesting(false);
  EXPECT_EQ(failed_remote_config, nullptr);

  // The instance that failed to initialize must not be cached for the App.
  RemoteConfig* remote_config = RemoteConfig::GetInstance(app);
  ASSERT_NE(remote_config, nullptr);
  EXPECT_EQ(RemoteConfig::GetInstance(app), remote_config);

  delete remote_config;
  delete app;
}

}  // namespace internal
}  // namespace remote_config
}  // namespace firebase
