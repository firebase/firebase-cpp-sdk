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

#ifdef INTERNAL_EXPERIMENTAL
#error "INTERNAL_EXPERIMENTAL must not be defined in public header -Wundef test"
#endif

#include "firebase/app.h"
#include "firebase/future.h"
#include "firebase/internal/common.h"
#include "firebase/internal/future_impl.h"
#include "firebase/internal/mutex.h"
#include "firebase/internal/platform.h"
#include "firebase/internal/type_traits.h"
#include "firebase/log.h"
#include "firebase/util.h"
#include "firebase/variant.h"

int main() { return 0; }
