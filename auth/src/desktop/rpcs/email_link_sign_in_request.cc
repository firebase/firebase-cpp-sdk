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

#include "auth/src/desktop/rpcs/email_link_sign_in_request.h"

#include <string>

#include "app/src/assert.h"
#include "app/src/include/firebase/app.h"
#include "app/src/log.h"

namespace firebase {
namespace auth {

EmailLinkSignInRequest::EmailLinkSignInRequest(::firebase::App& app,
                                               const char* api_key,
                                               const char* email,
                                               const char* oob_code)
    : AuthRequest(app, request_resource_data, /*deliver_heartbeat=*/true) {
  FIREBASE_ASSERT_RETURN_VOID(api_key);

  const char api_host[] = "emailLinkSignin?key=";
  std::string url = GetUrl();
  url.append(api_host);
  url.append(api_key);
  set_url(url.c_str());

  if (email) {
    application_data_->email = email;
  } else {
    LogError("No email given.");
  }
  if (oob_code) {
    application_data_->oobCode = oob_code;
  } else {
    LogError("No oobCode given.");
  }
  UpdatePostFields();
}

}  // namespace auth
}  // namespace firebase
