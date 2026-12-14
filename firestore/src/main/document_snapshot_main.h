/*
 * Copyright 2021 Google LLC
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

#ifndef FIREBASE_FIRESTORE_SRC_MAIN_DOCUMENT_SNAPSHOT_MAIN_H_
#define FIREBASE_FIRESTORE_SRC_MAIN_DOCUMENT_SNAPSHOT_MAIN_H_

#include <memory>
#include <string>
#include <vector>

#include "Firestore/Protos/nanopb/google/firestore/v1/document.nanopb.h"
#include "Firestore/core/src/api/document_snapshot.h"
#include "firestore/src/include/firebase/firestore/document_reference.h"
#include "firestore/src/include/firebase/firestore/document_snapshot.h"
#include "firestore/src/include/firebase/firestore/field_value.h"
#include "firestore/src/include/firebase/firestore/map_field_value.h"
#include "firestore/src/include/firebase/firestore/snapshot_metadata.h"
#include "firestore/src/main/firestore_main.h"

#if defined(__ANDROID__)
#error "This header should not be used on Android."
#endif

namespace firebase {
namespace firestore {

class Firestore;
class FirestoreInternal;

class DocumentSnapshotInternal {
 public:
  explicit DocumentSnapshotInternal(api::DocumentSnapshot&& snapshot);

  Firestore* firestore();
  FirestoreInternal* firestore_internal();
  const FirestoreInternal* firestore_internal() const;

  const std::string& id() const;
  bool exists() const;
  SnapshotMetadata metadata() const;

  MapFieldValue GetData(DocumentSnapshot::ServerTimestampBehavior stb) const;

  FieldValue Get(const FieldPath& field,
                 DocumentSnapshot::ServerTimestampBehavior stb) const;

  const api::DocumentSnapshot& document_snapshot_core() const {
    return snapshot_;
  }

  DocumentReference reference() const;

  std::size_t Hash() const { return snapshot_.Hash(); }

  friend bool operator==(const DocumentSnapshotInternal& lhs,
                         const DocumentSnapshotInternal& rhs);

  static FieldValue ConvertAnyValue(
      const google_firestore_v1_Value& input,
      const std::shared_ptr<api::Firestore>& firestore,
      DocumentSnapshot::ServerTimestampBehavior stb);

 private:
  using ServerTimestampBehavior = DocumentSnapshot::ServerTimestampBehavior;

  FieldValue GetValue(const model::FieldPath& path,
                      ServerTimestampBehavior stb) const;

  static FieldValue ConvertObject(
      const google_firestore_v1_MapValue& object,
      const std::shared_ptr<api::Firestore>& firestore,
      ServerTimestampBehavior stb);
  static FieldValue ConvertArray(
      const google_firestore_v1_ArrayValue& array,
      const std::shared_ptr<api::Firestore>& firestore,
      ServerTimestampBehavior stb);
  static FieldValue ConvertReference(
      const google_firestore_v1_Value& reference,
      const std::shared_ptr<api::Firestore>& firestore);
  static FieldValue ConvertServerTimestamp(
      const google_firestore_v1_Value& server_timestamp,
      const std::shared_ptr<api::Firestore>& firestore,
      ServerTimestampBehavior stb);
  static FieldValue ConvertScalar(
      const google_firestore_v1_Value& scalar,
      const std::shared_ptr<api::Firestore>& firestore,
      ServerTimestampBehavior stb);

  api::DocumentSnapshot snapshot_;
};

inline bool operator!=(const DocumentSnapshotInternal& lhs,
                       const DocumentSnapshotInternal& rhs) {
  return !(lhs == rhs);
}

}  // namespace firestore
}  // namespace firebase

#endif  // FIREBASE_FIRESTORE_SRC_MAIN_DOCUMENT_SNAPSHOT_MAIN_H_
