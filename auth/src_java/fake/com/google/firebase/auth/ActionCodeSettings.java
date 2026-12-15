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

package com.google.firebase.auth;

/** Fake ActionCodeSettings */
public class ActionCodeSettings {
  private final String url;
  private final boolean handleCodeInApp;
  private final String iOSBundleId;
  private final String androidPackageName;
  private final boolean androidInstallIfNotAvailable;
  private final String androidMinimumVersion;
  private final String linkDomain;

  private ActionCodeSettings(Builder builder) {
    this.url = builder.url;
    this.handleCodeInApp = builder.handleCodeInApp;
    this.iOSBundleId = builder.iOSBundleId;
    this.androidPackageName = builder.androidPackageName;
    this.androidInstallIfNotAvailable = builder.androidInstallIfNotAvailable;
    this.androidMinimumVersion = builder.androidMinimumVersion;
    this.linkDomain = builder.linkDomain;
  }

  public static Builder newBuilder() {
    return new Builder();
  }

  public String getUrl() {
    return url;
  }

  public boolean canHandleCodeInApp() {
    return handleCodeInApp;
  }

  /** Fake ActionCodeSettings.Builder */
  public static class Builder {
    private String url;
    private boolean handleCodeInApp;
    private String iOSBundleId;
    private String androidPackageName;
    private boolean androidInstallIfNotAvailable;
    private String androidMinimumVersion;
    private String linkDomain;

    public Builder setUrl(String url) {
      this.url = url;
      return this;
    }

    public Builder setHandleCodeInApp(boolean handleCodeInApp) {
      this.handleCodeInApp = handleCodeInApp;
      return this;
    }

    public Builder setIOSBundleId(String iOSBundleId) {
      this.iOSBundleId = iOSBundleId;
      return this;
    }

    public Builder setAndroidPackageName(
        String androidPackageName, boolean installIfNotAvailable, String minimumVersion) {
      this.androidPackageName = androidPackageName;
      this.androidInstallIfNotAvailable = installIfNotAvailable;
      this.androidMinimumVersion = minimumVersion;
      return this;
    }

    public Builder setLinkDomain(String linkDomain) {
      this.linkDomain = linkDomain;
      return this;
    }

    public ActionCodeSettings build() {
      return new ActionCodeSettings(this);
    }
  }
}
