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

#ifndef FIREBASE_STORAGE_SRC_DESKTOP_STORAGE_PATH_H_
#define FIREBASE_STORAGE_SRC_DESKTOP_STORAGE_PATH_H_

#include <string>

#include "app/src/path.h"

namespace firebase {
namespace storage {
namespace internal {

extern const char kGsScheme[];

// Immutable snapshot of backend endpoint configuration used to construct
// REST URLs without dereferencing StorageInternal*.
struct EndpointConfig {
  std::string scheme = "https";
  std::string host = "firebasestorage.googleapis.com";
  int port = 443;
  std::string user_agent;
};

// Pure value class for managing Cloud Storage paths.
// Storage paths are made up of a bucket and an object path within that bucket.
class StoragePath {
 public:
  // Default constructor.
  StoragePath() = default;

  // Constructs a storage path from an input URL (HTTP(S) link or gs:// URI).
  explicit StoragePath(const std::string& path);

  // Constructs a storage path from raw strings for bucket, path, and object.
  StoragePath(const std::string& bucket, const std::string& path,
              const std::string& object = "");

  // The bucket portion of this path.
  // In the path: MyBucket/folder/object, it returns "MyBucket".
  const std::string& GetBucket() const { return bucket_; }

  const Path& GetPath() const { return path_; }

  // Returns the full path of the object ("bucket/path1/path2/object").
  std::string GetFullPath() const { return bucket_ + kSeparator + path_.str(); }

  // Returns a child location relative to this path.
  StoragePath GetChild(const std::string& path) const {
    return StoragePath(bucket_, path_.GetChild(path));
  }

  // Returns the location one folder up from the current location.
  StoragePath GetParent() const {
    return StoragePath(bucket_, path_.GetParent());
  }

  // Returns the path as an HTTP URL to the asset media endpoint.
  std::string AsHttpUrl(const EndpointConfig& endpoint) const;

  // Returns the path as an HTTP URL to the metadata endpoint.
  std::string AsHttpMetadataUrl(const EndpointConfig& endpoint) const;

  // Check to see if the path has been initialized correctly.
  bool IsValid() const { return !bucket_.empty(); }

 private:
  static const char* const kSeparator;

  StoragePath(const std::string& bucket, const Path& path)
      : bucket_(bucket), path_(path) {}

  void ConstructFromGsUri(const std::string& uri, int path_start);
  void ConstructFromHttpUrl(const std::string& url, int path_start);

  std::string bucket_;
  Path path_;
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_DESKTOP_STORAGE_PATH_H_
