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

#ifndef FIREBASE_APP_REST_RESPONSE_JSON_H_
#define FIREBASE_APP_REST_RESPONSE_JSON_H_

#include <cassert>
#include <string>
#include <utility>

#include "app/rest/response.h"
#include "app/src/assert.h"
#include "app/src/log.h"
#include "flatbuffers/idl.h"
#include "flatbuffers/stl_emulation.h"

namespace firebase {
namespace rest {

// HTTP/REST response with Content-Type: application/json. FbsType is FlatBuffer
// type that contains the application data. Before the conversion between JSON
// and FlexBuffers are supported, we need to specify FlatBuffers type here.
//
// See response_json_test.cc for an example using this template class.
template <typename FbsType, typename FbsTypeT>
class ResponseJson : public Response {
 public:
  // Constructs from a FlatBuffer schema, which should match FbsType.
  explicit ResponseJson(const char* schema) {
    flatbuffers::IDLOptions fbs_options;
    fbs_options.skip_unexpected_fields_in_json = true;
    parser_.reset(new flatbuffers::Parser(fbs_options));

    bool parse_status = parser_->Parse(schema);
    FIREBASE_ASSERT_MESSAGE(parse_status, parser_->error_.c_str());
  }

  // Constructs from a FlatBuffer schema, which should match FbsType.
  explicit ResponseJson(const unsigned char* schema)
      : ResponseJson(reinterpret_cast<const char*>(schema)) {}

  // Note: remove if support for Visual Studio <2015 is no longer
  // needed.
  // Prior to version 2015, Visual Studio didn't support implicitly
  // defined move constructors, so one has to be provided. Copy constructor is
  // implicitly deleted anyway (because parser_ and application_data_ are
  // non-copyable).
  ResponseJson(ResponseJson&& rhs)
      : Response(std::move(rhs)),
        parser_(std::move(rhs.parser_)),
        application_data_(std::move(rhs.application_data_)),
        parse_succeeded_(rhs.parse_succeeded_) {
    rhs.parse_succeeded_ = false;
  }

  // When transmission is completed, we parse the response JSON string.
  void MarkCompleted() override {
    parse_succeeded_ = false;
    // Body could be empty if request failed. Deal this case first since
    // flatbuffer parser does not allow empty input. Also guard against a null
    // parser_ on moved-from instances.
    if (!parser_ || GetBody()[0] == '\0') {
      if (parser_) {
        parser_->builder_.Clear();
      }
      application_data_.reset(new FbsTypeT());
      Response::MarkCompleted();
      return;
    }

    // Parse and verify JSON string in body. FlatBuffer parser does not support
    // online parsing. So we only parse the body when we get everything.
    // Use ParseJson() rather than Parse() so untrusted HTTP bodies cannot
    // execute FlatBuffers IDL directives (such as include or root_type).
    bool parse_status = parser_->ParseJson(GetBody());
    if (!parse_status) {
      LogError("flatbuffers::Parser::ParseJson() failed: %s",
               parser_->error_.c_str());
      parser_->builder_.Clear();
      application_data_.reset(new FbsTypeT());
      Response::MarkCompleted();
      return;
    }

    const flatbuffers::FlatBufferBuilder& builder = parser_->builder_;
    flatbuffers::Verifier verifier(builder.GetBufferPointer(),
                                   builder.GetSize());
    bool verify_status = verifier.VerifyBuffer<FbsType>(nullptr);
    if (!verify_status) {
      LogError("flatbuffers::Verifier::VerifyBuffer() failed");
      parser_->builder_.Clear();
      application_data_.reset(new FbsTypeT());
      Response::MarkCompleted();
      return;
    }

    // UnPack application data object from FlatBuffer.
    const FbsType* body_fbs =
        flatbuffers::GetRoot<FbsType>(builder.GetBufferPointer());
    application_data_.reset(body_fbs->UnPack());
    parse_succeeded_ = true;

    Response::MarkCompleted();
  }

  // When the response fails, ensure that application_data_ is set.
  void MarkFailed() override {
    parse_succeeded_ = false;
    if (parser_) {
      parser_->builder_.Clear();
    }
    application_data_.reset(new FbsTypeT());
    Response::MarkFailed();
  }

  // Returns true if the last completed response body was parsed and verified
  // successfully.
  bool parse_succeeded() const { return parse_succeeded_; }

 protected:
  // The FlatBuffer parser used to parse the response JSON string.
  flatbuffers::unique_ptr<flatbuffers::Parser> parser_;

  // The application data in a response is stored here.
  flatbuffers::unique_ptr<FbsTypeT> application_data_;

  bool parse_succeeded_ = false;
};

}  // namespace rest
}  // namespace firebase

#endif  // FIREBASE_APP_REST_RESPONSE_JSON_H_
