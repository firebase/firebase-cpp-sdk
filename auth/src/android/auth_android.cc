/*
 * Copyright 2016 Google LLC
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

#include <assert.h>
#include <jni.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "app/src/assert.h"
#include "app/src/embedded_file.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/log.h"
#include "app/src/util_android.h"
#include "auth/auth_resources.h"
#include "auth/src/android/common_android.h"
#include "auth/src/email_link_util.h"

namespace firebase {
namespace auth {

using util::JniStringToString;

// Used to setup the cache of Auth class method IDs to reduce time spent
// looking up methods by string.
// clang-format off
#define AUTH_METHODS(X)                                                        \
  X(GetInstance, "getInstance",                                                \
    "(Lcom/google/firebase/FirebaseApp;)"                                      \
    "Lcom/google/firebase/auth/FirebaseAuth;", util::kMethodTypeStatic),       \
  X(GetCurrentUser, "getCurrentUser",                                          \
    "()Lcom/google/firebase/auth/FirebaseUser;"),                              \
  X(GetLanguageCode, "getLanguageCode",                                        \
    "()Ljava/lang/String;"),                                                   \
  X(SetLanguageCode, "setLanguageCode",                                        \
    "(Ljava/lang/String;)V"),                                                  \
  X(UseAppLanguage, "useAppLanguage", "()V"),                                  \
  X(AddAuthStateListener, "addAuthStateListener",                              \
    "(Lcom/google/firebase/auth/FirebaseAuth$AuthStateListener;)V"),           \
  X(RemoveAuthStateListener, "removeAuthStateListener",                        \
    "(Lcom/google/firebase/auth/FirebaseAuth$AuthStateListener;)V"),           \
  X(AddIdTokenListener, "addIdTokenListener",                                  \
    "(Lcom/google/firebase/auth/FirebaseAuth$IdTokenListener;)V"),             \
  X(RemoveIdTokenListener, "removeIdTokenListener",                            \
    "(Lcom/google/firebase/auth/FirebaseAuth$IdTokenListener;)V"),             \
  X(SignOut, "signOut", "()V"),                                                \
  X(UseEmulator, "useEmulator", "(Ljava/lang/String;I)V"),                     \
  X(FetchSignInMethodsForEmail, "fetchSignInMethodsForEmail",                  \
    "(Ljava/lang/String;)"                                                     \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(SignInWithCustomToken, "signInWithCustomToken",                            \
    "(Ljava/lang/String;)"                                                     \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(SignInWithCredential, "signInWithCredential",                              \
    "(Lcom/google/firebase/auth/AuthCredential;)"                              \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(SignInAnonymously, "signInAnonymously",                                    \
    "()Lcom/google/android/gms/tasks/Task;"),                                  \
  X(SignInWithEmailAndPassword, "signInWithEmailAndPassword",                  \
    "(Ljava/lang/String;Ljava/lang/String;)"                                   \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(CreateUserWithEmailAndPassword, "createUserWithEmailAndPassword",          \
    "(Ljava/lang/String;Ljava/lang/String;)"                                   \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(SendPasswordResetEmail, "sendPasswordResetEmail",                          \
    "(Ljava/lang/String;)"                                                     \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(SendSignInLinkToEmail, "sendSignInLinkToEmail",                            \
    "(Ljava/lang/String;Lcom/google/firebase/auth/ActionCodeSettings;)"        \
    "Lcom/google/android/gms/tasks/Task;"),                                    \
  X(IsSignInWithEmailLink, "isSignInWithEmailLink",                            \
    "(Ljava/lang/String;)Z"),                                                  \
  X(SignInWithEmailLink, "signInWithEmailLink",                                \
    "(Ljava/lang/String;Ljava/lang/String;)"                                   \
    "Lcom/google/android/gms/tasks/Task;")
// clang-format on

METHOD_LOOKUP_DECLARATION(auth, AUTH_METHODS)
METHOD_LOOKUP_DEFINITION(auth,
                         PROGUARD_KEEP_CLASS
                         "com/google/firebase/auth/FirebaseAuth",
                         AUTH_METHODS)

// clang-format off
#define ACTION_CODE_SETTINGS_METHODS(X)                                        \
  X(NewBuilder, "newBuilder",                                                  \
    "()Lcom/google/firebase/auth/ActionCodeSettings$Builder;",                 \
    util::kMethodTypeStatic)
// clang-format on
METHOD_LOOKUP_DECLARATION(action_code_settings, ACTION_CODE_SETTINGS_METHODS)
METHOD_LOOKUP_DEFINITION(action_code_settings,
                         PROGUARD_KEEP_CLASS
                         "com/google/firebase/auth/ActionCodeSettings",
                         ACTION_CODE_SETTINGS_METHODS)

// clang-format off
#define ACTION_CODE_SETTINGS_BUILDER_METHODS(X)                                \
  X(SetUrl, "setUrl",                                                          \
    "(Ljava/lang/String;)"                                                     \
    "Lcom/google/firebase/auth/ActionCodeSettings$Builder;"),                  \
  X(SetHandleCodeInApp, "setHandleCodeInApp",                                  \
    "(Z)Lcom/google/firebase/auth/ActionCodeSettings$Builder;"),               \
  X(SetIOSBundleId, "setIOSBundleId",                                          \
    "(Ljava/lang/String;)"                                                     \
    "Lcom/google/firebase/auth/ActionCodeSettings$Builder;"),                  \
  X(SetAndroidPackageName, "setAndroidPackageName",                            \
    "(Ljava/lang/String;ZLjava/lang/String;)"                                  \
    "Lcom/google/firebase/auth/ActionCodeSettings$Builder;"),                  \
  X(SetLinkDomain, "setLinkDomain",                                            \
    "(Ljava/lang/String;)"                                                     \
    "Lcom/google/firebase/auth/ActionCodeSettings$Builder;"),                  \
  X(Build, "build",                                                            \
    "()Lcom/google/firebase/auth/ActionCodeSettings;")
// clang-format on
METHOD_LOOKUP_DECLARATION(action_code_settings_builder,
                          ACTION_CODE_SETTINGS_BUILDER_METHODS)
METHOD_LOOKUP_DEFINITION(action_code_settings_builder,
                         PROGUARD_KEEP_CLASS
                         "com/google/firebase/auth/ActionCodeSettings$Builder",
                         ACTION_CODE_SETTINGS_BUILDER_METHODS)

// clang-format off
#define SIGNIN_METHOD_QUERY_RESULT_METHODS(X)                                  \
  X(GetSignInMethods, "getSignInMethods", "()Ljava/util/List;")
// clang-format on
METHOD_LOOKUP_DECLARATION(signinmethodquery, SIGNIN_METHOD_QUERY_RESULT_METHODS)
METHOD_LOOKUP_DEFINITION(signinmethodquery,
                         PROGUARD_KEEP_CLASS
                         "com/google/firebase/auth/SignInMethodQueryResult",
                         SIGNIN_METHOD_QUERY_RESULT_METHODS)

// clang-format off
#define JNI_LISTENER_CALLBACK_METHODS(X)                                       \
  X(Constructor, "<init>", "(J)V"),                                            \
  X(Disconnect, "disconnect", "()V")
// clang-format on
METHOD_LOOKUP_DECLARATION(jnilistener, JNI_LISTENER_CALLBACK_METHODS)
METHOD_LOOKUP_DEFINITION(
    jnilistener, "com/google/firebase/auth/internal/cpp/JniAuthStateListener",
    JNI_LISTENER_CALLBACK_METHODS)

// clang-format off
#define JNI_ID_TOKEN_LISTENER_CALLBACK_METHODS(X)                              \
  X(Constructor, "<init>", "(J)V"),                                            \
  X(Disconnect, "disconnect", "()V")
// clang-format on
METHOD_LOOKUP_DECLARATION(jni_id_token_listener,
                          JNI_ID_TOKEN_LISTENER_CALLBACK_METHODS)
METHOD_LOOKUP_DEFINITION(
    jni_id_token_listener,
    "com/google/firebase/auth/internal/cpp/JniIdTokenListener",
    JNI_ID_TOKEN_LISTENER_CALLBACK_METHODS)

static int g_initialized_count = 0;
static const char* kErrorEmptyEmailPassword =
    "Empty email or password are not allowed.";

JNIEXPORT void JNICALL JniAuthStateListener_nativeOnAuthStateChanged(
    JNIEnv* env, jobject clazz, jlong callback_data);

static const JNINativeMethod kNativeOnAuthStateChangedMethod = {
    "nativeOnAuthStateChanged", "(J)V",
    reinterpret_cast<void*>(JniAuthStateListener_nativeOnAuthStateChanged)};

JNIEXPORT void JNICALL JniIdTokenListener_nativeOnIdTokenChanged(
    JNIEnv* env, jobject clazz, jlong callback_data);

static const JNINativeMethod kNativeOnIdTokenChangedMethod = {
    "nativeOnIdTokenChanged", "(J)V",
    reinterpret_cast<void*>(JniIdTokenListener_nativeOnIdTokenChanged)};

bool CacheAuthMethodIds(
    JNIEnv* env, jobject activity,
    const std::vector<internal::EmbeddedFile>& embedded_files) {
  if (!(auth::CacheMethodIds(env, activity) &&
        signinmethodquery::CacheMethodIds(env, activity) &&
        action_code_settings::CacheMethodIds(env, activity) &&
        action_code_settings_builder::CacheMethodIds(env, activity))) {
    return false;
  }

  // Cache the JniAuthStateListener and JniIdTokenListener classes.
  if (!(jnilistener::CacheClassFromFiles(env, activity, &embedded_files) &&
        jnilistener::CacheMethodIds(env, activity) &&
        jnilistener::RegisterNatives(env, &kNativeOnAuthStateChangedMethod,
                                     1) &&
        jni_id_token_listener::CacheClassFromFiles(env, activity,
                                                   &embedded_files) &&
        jni_id_token_listener::CacheMethodIds(env, activity) &&
        jni_id_token_listener::RegisterNatives(
            env, &kNativeOnIdTokenChangedMethod, 1))) {
    return false;
  }

  return true;
}

void ReleaseAuthClasses(JNIEnv* env) {
  auth::ReleaseClass(env);
  signinmethodquery::ReleaseClass(env);
  action_code_settings::ReleaseClass(env);
  action_code_settings_builder::ReleaseClass(env);
  jnilistener::ReleaseClass(env);
  jni_id_token_listener::ReleaseClass(env);
}

void UpdateCurrentUser(AuthData* auth_data) {
  JNIEnv* env = Env(auth_data);

  MutexLock lock(auth_data->future_impl.mutex());

  const void* original_user_impl = auth_data->user_impl;

  // Update our pointer to the Android FirebaseUser that we're wrapping.
  jobject j_user = env->CallObjectMethod(
      AuthImpl(auth_data), auth::GetMethodId(auth::kGetCurrentUser));
  if (firebase::util::CheckAndClearJniExceptions(env)) {
    j_user = nullptr;
  }
  SetImplFromLocalRef(env, j_user, &auth_data->user_impl);

  // Log debug message when user sign-in status has changed.
  if (original_user_impl != auth_data->user_impl) {
    LogDebug("CurrentUser changed from %X to %X",
             reinterpret_cast<uintptr_t>(original_user_impl),
             reinterpret_cast<uintptr_t>(auth_data->user_impl));
  }
}

void SetEmulatorJni(AuthData* auth_data, const char* host, uint32_t port) {
  JNIEnv* env = Env(auth_data);

  jstring j_host = env->NewStringUTF(host);
  env->CallVoidMethod(AuthImpl(auth_data),
                      auth::GetMethodId(auth::kUseEmulator), j_host, port);
  env->DeleteLocalRef(j_host);
  firebase::util::CheckAndClearJniExceptions(env);
}

const char* const kEmulatorLocalHost = "10.0.2.2";
const char* const kEmulatorPort = "9099";
void CheckEmulator(AuthData* auth_data) {
  // Use emulator as long as this env variable is set, regardless its value.
  if (std::getenv("USE_AUTH_EMULATOR") == nullptr) {
    LogInfo("Using Auth Prod for testing.");
    return;
  }

  LogInfo("Using Auth Emulator for testing.");

  // Use AUTH_EMULATOR_PORT if it is set to non empty string,
  // otherwise use the default port.
  uint32_t port = std::stoi(kEmulatorPort);
  if (std::getenv("AUTH_EMULATOR_PORT") != nullptr) {
    port = std::stoi(std::getenv("AUTH_EMULATOR_PORT"));
  }
  SetEmulatorJni(auth_data, kEmulatorLocalHost, port);
}

// Release cached Java classes.
static void ReleaseClasses(JNIEnv* env) {
  ReleaseAuthClasses(env);
  ReleaseUserClasses(env);
  ReleaseCredentialClasses(env);
  ReleaseCommonClasses(env);
}

void* CreatePlatformAuth(App* app) {
  // Grab varous java objects from the app.
  JNIEnv* env = app->GetJNIEnv();
  jobject activity = app->activity();

  // Cache the JNI method ids so we only have to look them up by name once.
  if (!g_initialized_count) {
    if (!util::Initialize(env, activity)) return nullptr;

    // Cache embedded files and load embedded classes.
    const std::vector<internal::EmbeddedFile> embedded_files =
        util::CacheEmbeddedFiles(env, activity,
                                 internal::EmbeddedFile::ToVector(
                                     firebase_auth::auth_resources_filename,
                                     firebase_auth::auth_resources_data,
                                     firebase_auth::auth_resources_size));

    if (!(CacheAuthMethodIds(env, activity, embedded_files) &&
          CacheUserMethodIds(env, activity) &&
          CacheCredentialMethodIds(env, activity, embedded_files) &&
          CacheCommonMethodIds(env, activity))) {
      ReleaseClasses(env);
      util::Terminate(env);
      return nullptr;
    }
  }
  g_initialized_count++;

  // Create the FirebaseAuth class in Java.
  jobject platform_app = app->GetPlatformApp();
  jobject j_auth_impl = env->CallStaticObjectMethod(
      auth::GetClass(), auth::GetMethodId(auth::kGetInstance), platform_app);
  FIREBASE_ASSERT(!util::CheckAndClearJniExceptions(env));
  env->DeleteLocalRef(platform_app);

  // Ensure the reference hangs around.
  void* auth_impl = nullptr;
  SetImplFromLocalRef(env, j_auth_impl, &auth_impl);
  return auth_impl;
}

void Auth::InitPlatformAuth(AuthData* auth_data) {
  JNIEnv* env = Env(auth_data);

  // Create the JniAuthStateListener class to redirect the state-change
  // from Java to C++.
  jobject j_listener =
      env->NewObject(jnilistener::GetClass(),
                     jnilistener::GetMethodId(jnilistener::kConstructor),
                     reinterpret_cast<jlong>(auth_data));
  // Register the listener with the Java FirebaseAuth class.
  env->CallVoidMethod(AuthImpl(auth_data),
                      auth::GetMethodId(auth::kAddAuthStateListener),
                      j_listener);
  assert(env->ExceptionCheck() == false);
  // Convert listener from local to global ref, so it stays around.
  SetImplFromLocalRef(env, j_listener, &auth_data->listener_impl);

  // Create the JniIdTokenListener class to redirect the token changes
  // from Java to C++.
  jobject j_id_token_listener = env->NewObject(
      jni_id_token_listener::GetClass(),
      jni_id_token_listener::GetMethodId(jni_id_token_listener::kConstructor),
      reinterpret_cast<jlong>(auth_data));
  // Register the listener with the Java FirebaseAuth class.
  env->CallVoidMethod(AuthImpl(auth_data),
                      auth::GetMethodId(auth::kAddIdTokenListener),
                      j_id_token_listener);
  assert(env->ExceptionCheck() == false);
  // Convert listener from local to global ref, so it stays around.
  SetImplFromLocalRef(env, j_id_token_listener,
                      &auth_data->id_token_listener_impl);

  // Ensure our User is in-line with underlying API's user.
  // It's possible for a user to already be logged-in on start-up.
  UpdateCurrentUser(auth_data);

  CheckEmulator(auth_data);
}

void Auth::DestroyPlatformAuth(AuthData* auth_data) {
  JNIEnv* env = Env(auth_data);

  util::CancelCallbacks(env, auth_data->future_api_id.c_str());

  // Unregister the JniAuthStateListener and IdTokenListener from the
  // FirebaseAuth class.
  env->CallVoidMethod(static_cast<jobject>(auth_data->listener_impl),
                      jnilistener::GetMethodId(jnilistener::kDisconnect));
  assert(env->ExceptionCheck() == false);
  env->CallVoidMethod(AuthImpl(auth_data),
                      auth::GetMethodId(auth::kRemoveAuthStateListener),
                      static_cast<jobject>(auth_data->listener_impl));
  assert(env->ExceptionCheck() == false);
  env->CallVoidMethod(
      static_cast<jobject>(auth_data->id_token_listener_impl),
      jni_id_token_listener::GetMethodId(jni_id_token_listener::kDisconnect));
  assert(env->ExceptionCheck() == false);
  env->CallVoidMethod(AuthImpl(auth_data),
                      auth::GetMethodId(auth::kRemoveIdTokenListener),
                      static_cast<jobject>(auth_data->id_token_listener_impl));
  assert(env->ExceptionCheck() == false);

  // Deleting our global references should trigger the FirebaseAuth class and
  // FirebaseUser Java objects to be deleted.
  SetImplFromLocalRef(env, nullptr, &auth_data->listener_impl);
  SetImplFromLocalRef(env, nullptr, &auth_data->id_token_listener_impl);
  SetImplFromLocalRef(env, nullptr, &auth_data->user_impl);
  SetImplFromLocalRef(env, nullptr, &auth_data->auth_impl);

  FIREBASE_ASSERT(g_initialized_count);
  g_initialized_count--;
  if (g_initialized_count == 0) {
    ReleaseClasses(env);
    util::Terminate(env);
  }
}

void LogHeartbeat(Auth* auth) {
  // Calling the native getter is sufficient to cause a Heartbeat to be logged.
  JNIEnv* env = Env(auth->auth_data_);
  jobject platform_app = auth->app().GetPlatformApp();
  jobject j_auth_impl = env->CallStaticObjectMethod(
      auth::GetClass(), auth::GetMethodId(auth::kGetInstance), platform_app);
  util::CheckAndClearJniExceptions(env);
  env->DeleteLocalRef(j_auth_impl);
  env->DeleteLocalRef(platform_app);
}

JNIEXPORT void JNICALL JniAuthStateListener_nativeOnAuthStateChanged(
    JNIEnv* env, jobject clazz, jlong callback_data) {
  AuthData* auth_data = reinterpret_cast<AuthData*>(callback_data);
  // Update our pointer to the Android FirebaseUser that we're wrapping.
  UpdateCurrentUser(auth_data);
  NotifyAuthStateListeners(auth_data);
}

JNIEXPORT void JNICALL JniIdTokenListener_nativeOnIdTokenChanged(
    JNIEnv* env, jobject clazz, jlong callback_data) {
  AuthData* auth_data = reinterpret_cast<AuthData*>(callback_data);
  auth_data->SetExpectIdTokenListenerCallback(false);
  // Update our pointer to the Android FirebaseUser that we're wrapping.
  UpdateCurrentUser(auth_data);
  NotifyIdTokenListeners(auth_data);
}

// Record the provider data returned from Java.
static void ReadProviderResult(
    jobject result, FutureCallbackData<Auth::FetchProvidersResult>* d,
    bool success, void* void_data) {
  auto data = static_cast<Auth::FetchProvidersResult*>(void_data);
  JNIEnv* env = Env(d->auth_data);

  // `result` comes from the successfully completed Task in Java. If the Task
  // completed successfully, `result` should be valid.
  FIREBASE_ASSERT(!success || result != nullptr);
  // `result` is of type SignInMethodQueryResult when `success` is true.
  jobject list = success
                     ? env->CallObjectMethod(
                           result, signinmethodquery::GetMethodId(
                                       signinmethodquery::kGetSignInMethods))
                     : nullptr;
  if (firebase::util::CheckAndClearJniExceptions(env)) list = nullptr;

  // `list` is of type List<String>. Loop through it.
  if (list != nullptr) {
    const int num_providers =
        env->CallIntMethod(list, util::list::GetMethodId(util::list::kSize));
    assert(env->ExceptionCheck() == false);
    data->providers.resize(num_providers);

    for (int i = 0; i < num_providers; ++i) {
      // provider local reference is released in JniStringToString().
      jstring provider = static_cast<jstring>(env->CallObjectMethod(
          list, util::list::GetMethodId(util::list::kGet), i));
      assert(env->ExceptionCheck() == false);
      data->providers[i] = JniStringToString(env, provider);
    }
    env->DeleteLocalRef(list);
  }
}

Future<Auth::FetchProvidersResult> Auth::FetchProvidersForEmail(
    const char* email) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle = futures.SafeAlloc<Auth::FetchProvidersResult>(
      kAuthFn_FetchProvidersForEmail);
  JNIEnv* env = Env(auth_data_);

  jstring j_email = env->NewStringUTF(email);
  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_),
      auth::GetMethodId(auth::kFetchSignInMethodsForEmail), j_email);
  env->DeleteLocalRef(j_email);

  if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
    RegisterCallback(pending_result, handle, auth_data_, ReadProviderResult);
    env->DeleteLocalRef(pending_result);
  }
  return MakeFuture(&futures, handle);
}

Future<AuthResult> Auth::SignInWithCustomToken(const char* token) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle =
      futures.SafeAlloc<AuthResult>(kAuthFn_SignInWithCustomToken);
  JNIEnv* env = Env(auth_data_);

  jstring j_token = env->NewStringUTF(token);
  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kSignInWithCustomToken),
      j_token);
  env->DeleteLocalRef(j_token);

  if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
    RegisterCallback(pending_result, handle, auth_data_, ReadAuthResult);
    env->DeleteLocalRef(pending_result);
  }
  return MakeFuture(&futures, handle);
}

Future<User> Auth::SignInWithCredential(const Credential& credential) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle = futures.SafeAlloc<User>(kAuthFn_SignInWithCredential);
  JNIEnv* env = Env(auth_data_);

  // If the credential itself is in an error state, don't try signing in.
  if (credential.error_code_ != kAuthErrorNone) {
    futures.Complete(handle, credential.error_code_,
                     credential.error_message_.c_str());
  } else if (!credential.is_valid()) {
    futures.Complete(handle, kAuthErrorInvalidCredential,
                     "Invalid credential is not allowed.");
  } else {
    jobject pending_result = env->CallObjectMethod(
        AuthImpl(auth_data_), auth::GetMethodId(auth::kSignInWithCredential),
        CredentialFromImpl(credential.impl_));

    if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
      RegisterCallback(pending_result, handle, auth_data_,
                       ReadUserFromAuthResult);
      env->DeleteLocalRef(pending_result);
    }
  }
  return MakeFuture(&futures, handle);
}

Future<AuthResult> Auth::SignInAndRetrieveDataWithCredential(
    const Credential& credential) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle = futures.SafeAlloc<AuthResult>(
      kAuthFn_SignInAndRetrieveDataWithCredential);
  JNIEnv* env = Env(auth_data_);

  // If the credential itself is in an error state, don't try signing in.
  if (credential.error_code_ != kAuthErrorNone) {
    futures.Complete(handle, credential.error_code_,
                     credential.error_message_.c_str());
  } else if (!credential.is_valid()) {
    futures.Complete(handle, kAuthErrorInvalidCredential,
                     "Invalid credential is not allowed.");
  } else {
    jobject pending_result = env->CallObjectMethod(
        AuthImpl(auth_data_), auth::GetMethodId(auth::kSignInWithCredential),
        CredentialFromImpl(credential.impl_));

    if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
      RegisterCallback(pending_result, handle, auth_data_, ReadAuthResult);
      env->DeleteLocalRef(pending_result);
    }
  }
  return MakeFuture(&futures, handle);
}

Future<AuthResult> Auth::SignInWithProvider(FederatedAuthProvider* provider) {
  FIREBASE_ASSERT_RETURN(Future<AuthResult>(), provider);
  return provider->SignIn(auth_data_);
}

Future<AuthResult> Auth::SignInAnonymously() {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle = futures.SafeAlloc<AuthResult>(kAuthFn_SignInAnonymously);
  JNIEnv* env = Env(auth_data_);

  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kSignInAnonymously));

  if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
    RegisterCallback(pending_result, handle, auth_data_, ReadAuthResult);
    env->DeleteLocalRef(pending_result);
  }

  return MakeFuture(&futures, handle);
}

Future<AuthResult> Auth::SignInWithEmailAndPassword(const char* email,
                                                    const char* password) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle =
      futures.SafeAlloc<AuthResult>(kAuthFn_SignInWithEmailAndPassword);

  if (!email || strlen(email) == 0 || !password || strlen(password) == 0) {
    futures.Complete(handle,
                     (!email || strlen(email) == 0) ? kAuthErrorMissingEmail
                                                    : kAuthErrorMissingPassword,
                     kErrorEmptyEmailPassword);
    return MakeFuture(&futures, handle);
  }

  JNIEnv* env = Env(auth_data_);
  jstring j_email = env->NewStringUTF(email);
  jstring j_password = env->NewStringUTF(password);
  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_),
      auth::GetMethodId(auth::kSignInWithEmailAndPassword), j_email,
      j_password);
  env->DeleteLocalRef(j_email);
  env->DeleteLocalRef(j_password);

  if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
    RegisterCallback(pending_result, handle, auth_data_, ReadAuthResult);
    env->DeleteLocalRef(pending_result);
  }

  return MakeFuture(&futures, handle);
}

Future<AuthResult> Auth::CreateUserWithEmailAndPassword(const char* email,
                                                        const char* password) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle =
      futures.SafeAlloc<AuthResult>(kAuthFn_CreateUserWithEmailAndPassword);

  if (!email || strlen(email) == 0 || !password || strlen(password) == 0) {
    futures.Complete(handle,
                     (!email || strlen(email) == 0) ? kAuthErrorMissingEmail
                                                    : kAuthErrorMissingPassword,
                     kErrorEmptyEmailPassword);
    return MakeFuture(&futures, handle);
  }
  JNIEnv* env = Env(auth_data_);

  jstring j_email = env->NewStringUTF(email);
  jstring j_password = env->NewStringUTF(password);
  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_),
      auth::GetMethodId(auth::kCreateUserWithEmailAndPassword), j_email,
      j_password);
  env->DeleteLocalRef(j_email);
  env->DeleteLocalRef(j_password);

  if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
    RegisterCallback(pending_result, handle, auth_data_, ReadAuthResult);
    env->DeleteLocalRef(pending_result);
  }
  return MakeFuture(&futures, handle);
}

User Auth::current_user() {
  if (!auth_data_) {
    // Return an invalid user.
    return User(nullptr);
  }
  MutexLock lock(auth_data_->future_impl.mutex());

  // auth_data_->current_user should be available after Auth is created because
  // persistent is loaded during the constructor of Android FirebaseAuth.
  // This may change to make FirebaseAuth.getCurrentUser() to block and wait for
  // persistent loading.  However, it is safe to access auth_data_->current_user
  // here since FirebaseAuth.getCurrentUser() (Android) is called in
  // InitPlatformAuth().
  if (auth_data_->user_impl == nullptr) {
    // return an invalid user.
    return User(nullptr);
  }
  return auth_data_->current_user;
}

std::string Auth::language_code() const {
  if (!auth_data_) return std::string();
  JNIEnv* env = Env(auth_data_);
  jobject j_pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kGetLanguageCode));
  if (firebase::util::CheckAndClearJniExceptions(env) ||
      j_pending_result == nullptr) {
    return std::string();
  }
  return util::JniStringToString(env, j_pending_result);
}

void Auth::set_language_code(const char* language_code) {
  if (!auth_data_) return;
  JNIEnv* env = Env(auth_data_);
  jstring j_language_code = nullptr;
  if (language_code != nullptr) {
    j_language_code = env->NewStringUTF(language_code);
  }
  env->CallVoidMethod(AuthImpl(auth_data_),
                      auth::GetMethodId(auth::kSetLanguageCode),
                      j_language_code);
  firebase::util::CheckAndClearJniExceptions(env);
  if (j_language_code != nullptr) {
    env->DeleteLocalRef(j_language_code);
  }
}

void Auth::UseAppLanguage() {
  if (!auth_data_) return;
  JNIEnv* env = Env(auth_data_);
  env->CallVoidMethod(AuthImpl(auth_data_),
                      auth::GetMethodId(auth::kUseAppLanguage));
  firebase::util::CheckAndClearJniExceptions(env);
}

void Auth::SignOut() {
  JNIEnv* env = Env(auth_data_);
  env->CallVoidMethod(AuthImpl(auth_data_), auth::GetMethodId(auth::kSignOut));
  firebase::util::CheckAndClearJniExceptions(env);

  // Release our current user implementation in Java.
  MutexLock lock(auth_data_->future_impl.mutex());
  SetImplFromLocalRef(env, nullptr, &auth_data_->user_impl);
}

Future<void> Auth::SendPasswordResetEmail(const char* email) {
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle = futures.SafeAlloc<void>(kAuthFn_SendPasswordResetEmail);

  if (!email || strlen(email) == 0) {
    futures.Complete(handle, kAuthErrorMissingEmail, "Empty email address.");
    return MakeFuture(&futures, handle);
  }
  JNIEnv* env = Env(auth_data_);
  jstring j_email = env->NewStringUTF(email);
  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kSendPasswordResetEmail),
      j_email);
  env->DeleteLocalRef(j_email);

  if (!CheckAndCompleteFutureOnError(env, &futures, handle)) {
    RegisterCallback(pending_result, handle, auth_data_, nullptr);
    env->DeleteLocalRef(pending_result);
  }
  return MakeFuture(&futures, handle);
}

namespace {

AuthError ClearBuilderException(JNIEnv* env, AuthError fallback_error,
                                std::string* error_message_out) {
  AuthError error = CheckAndClearJniAuthExceptions(env, error_message_out);
  if (error == kAuthErrorUnimplemented || error == kAuthErrorNone) {
    error = fallback_error;
  }
  return error;
}

// Constructs a local jobject reference to
// com.google.firebase.auth.ActionCodeSettings with per-step JNI exception
// checking and local-reference cleanup. Returns nullptr on failure and sets
// error_out / error_message_out.
jobject BuildJavaActionCodeSettings(JNIEnv* env,
                                    const ActionCodeSettings& settings,
                                    AuthError* error_out,
                                    std::string* error_message_out) {
  *error_out = kAuthErrorNone;
  error_message_out->clear();

  // 1. ActionCodeSettings.newBuilder()
  jobject j_builder = env->CallStaticObjectMethod(
      action_code_settings::GetClass(),
      action_code_settings::GetMethodId(action_code_settings::kNewBuilder));
  if (env->ExceptionCheck()) {
    if (j_builder != nullptr) {
      env->DeleteLocalRef(j_builder);
    }
    *error_out =
        ClearBuilderException(env, kAuthErrorFailure, error_message_out);
    return nullptr;
  }
  if (j_builder == nullptr) {
    *error_out = kAuthErrorFailure;
    *error_message_out = "Failed to create ActionCodeSettings.Builder.";
    return nullptr;
  }

  // 2. setUrl(String)
  jstring j_url = env->NewStringUTF(settings.url.c_str());
  if (env->ExceptionCheck() || j_url == nullptr) {
    if (j_url != nullptr) {
      env->DeleteLocalRef(j_url);
    }
    *error_out = ClearBuilderException(env, kAuthErrorInvalidContinueUri,
                                       error_message_out);
    env->DeleteLocalRef(j_builder);
    return nullptr;
  }
  jobject j_ret =
      env->CallObjectMethod(j_builder,
                            action_code_settings_builder::GetMethodId(
                                action_code_settings_builder::kSetUrl),
                            j_url);
  env->DeleteLocalRef(j_url);
  if (j_ret != nullptr) {
    env->DeleteLocalRef(j_ret);
  }
  if (env->ExceptionCheck()) {
    *error_out = ClearBuilderException(env, kAuthErrorInvalidContinueUri,
                                       error_message_out);
    env->DeleteLocalRef(j_builder);
    return nullptr;
  }

  // 3. setHandleCodeInApp(boolean)
  j_ret = env->CallObjectMethod(
      j_builder,
      action_code_settings_builder::GetMethodId(
          action_code_settings_builder::kSetHandleCodeInApp),
      static_cast<jboolean>(settings.handle_code_in_app ? JNI_TRUE
                                                        : JNI_FALSE));
  if (j_ret != nullptr) {
    env->DeleteLocalRef(j_ret);
  }
  if (env->ExceptionCheck()) {
    *error_out =
        ClearBuilderException(env, kAuthErrorFailure, error_message_out);
    env->DeleteLocalRef(j_builder);
    return nullptr;
  }

  // 4. setIOSBundleId(String)
  if (!settings.ios_bundle_id.empty()) {
    jstring j_ios_bundle_id = env->NewStringUTF(settings.ios_bundle_id.c_str());
    if (env->ExceptionCheck() || j_ios_bundle_id == nullptr) {
      if (j_ios_bundle_id != nullptr) {
        env->DeleteLocalRef(j_ios_bundle_id);
      }
      *error_out =
          ClearBuilderException(env, kAuthErrorFailure, error_message_out);
      env->DeleteLocalRef(j_builder);
      return nullptr;
    }
    j_ret = env->CallObjectMethod(
        j_builder,
        action_code_settings_builder::GetMethodId(
            action_code_settings_builder::kSetIOSBundleId),
        j_ios_bundle_id);
    env->DeleteLocalRef(j_ios_bundle_id);
    if (j_ret != nullptr) {
      env->DeleteLocalRef(j_ret);
    }
    if (env->ExceptionCheck()) {
      *error_out =
          ClearBuilderException(env, kAuthErrorFailure, error_message_out);
      env->DeleteLocalRef(j_builder);
      return nullptr;
    }
  }

  // 5. setAndroidPackageName(String, boolean, String)
  if (!settings.android_package_name.empty()) {
    jstring j_pkg = env->NewStringUTF(settings.android_package_name.c_str());
    if (env->ExceptionCheck() || j_pkg == nullptr) {
      if (j_pkg != nullptr) {
        env->DeleteLocalRef(j_pkg);
      }
      *error_out =
          ClearBuilderException(env, kAuthErrorFailure, error_message_out);
      env->DeleteLocalRef(j_builder);
      return nullptr;
    }
    jstring j_min_ver = nullptr;
    if (!settings.android_minimum_version.empty()) {
      j_min_ver = env->NewStringUTF(settings.android_minimum_version.c_str());
      if (env->ExceptionCheck() || j_min_ver == nullptr) {
        env->DeleteLocalRef(j_pkg);
        if (j_min_ver != nullptr) {
          env->DeleteLocalRef(j_min_ver);
        }
        *error_out =
            ClearBuilderException(env, kAuthErrorFailure, error_message_out);
        env->DeleteLocalRef(j_builder);
        return nullptr;
      }
    }
    j_ret = env->CallObjectMethod(
        j_builder,
        action_code_settings_builder::GetMethodId(
            action_code_settings_builder::kSetAndroidPackageName),
        j_pkg,
        static_cast<jboolean>(
            settings.android_install_if_not_available ? JNI_TRUE : JNI_FALSE),
        j_min_ver);
    env->DeleteLocalRef(j_pkg);
    if (j_min_ver != nullptr) {
      env->DeleteLocalRef(j_min_ver);
    }
    if (j_ret != nullptr) {
      env->DeleteLocalRef(j_ret);
    }
    if (env->ExceptionCheck()) {
      *error_out =
          ClearBuilderException(env, kAuthErrorFailure, error_message_out);
      env->DeleteLocalRef(j_builder);
      return nullptr;
    }
  }

  // 6. setLinkDomain(String)
  if (!settings.link_domain.empty()) {
    jstring j_link_domain = env->NewStringUTF(settings.link_domain.c_str());
    if (env->ExceptionCheck() || j_link_domain == nullptr) {
      if (j_link_domain != nullptr) {
        env->DeleteLocalRef(j_link_domain);
      }
      *error_out =
          ClearBuilderException(env, kAuthErrorFailure, error_message_out);
      env->DeleteLocalRef(j_builder);
      return nullptr;
    }
    j_ret =
        env->CallObjectMethod(j_builder,
                              action_code_settings_builder::GetMethodId(
                                  action_code_settings_builder::kSetLinkDomain),
                              j_link_domain);
    env->DeleteLocalRef(j_link_domain);
    if (j_ret != nullptr) {
      env->DeleteLocalRef(j_ret);
    }
    if (env->ExceptionCheck()) {
      *error_out =
          ClearBuilderException(env, kAuthErrorFailure, error_message_out);
      env->DeleteLocalRef(j_builder);
      return nullptr;
    }
  }

  // 7. build()
  jobject j_settings = env->CallObjectMethod(
      j_builder, action_code_settings_builder::GetMethodId(
                     action_code_settings_builder::kBuild));
  env->DeleteLocalRef(j_builder);
  if (env->ExceptionCheck()) {
    if (j_settings != nullptr) {
      env->DeleteLocalRef(j_settings);
    }
    *error_out =
        ClearBuilderException(env, kAuthErrorFailure, error_message_out);
    return nullptr;
  }
  if (j_settings == nullptr) {
    *error_out = kAuthErrorFailure;
    *error_message_out = "ActionCodeSettings.Builder.build() returned null.";
    return nullptr;
  }
  return j_settings;
}

}  // namespace

Future<void> Auth::SendSignInLinkToEmail(
    const char* email, const ActionCodeSettings& action_code_settings) {
  if (!auth_data_) {
    return Future<void>();
  }
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle = futures.SafeAlloc<void>(kAuthFn_SendSignInLinkToEmail);

  if (!email || email[0] == '\0') {
    futures.Complete(handle, kAuthErrorMissingEmail,
                     "An email address must be provided.");
    return MakeFuture(&futures, handle);
  }
  if (action_code_settings.url.empty()) {
    futures.Complete(handle, kAuthErrorMissingContinueUri,
                     "A continue URL must be provided in the request.");
    return MakeFuture(&futures, handle);
  }
  if (!IsValidContinueUrl(action_code_settings.url)) {
    futures.Complete(handle, kAuthErrorInvalidContinueUri,
                     "The continue URL provided in the request is invalid.");
    return MakeFuture(&futures, handle);
  }
  if (!action_code_settings.handle_code_in_app) {
    futures.Complete(
        handle, kAuthErrorFailure,
        "ActionCodeSettings::handle_code_in_app must be true for email-link "
        "sign-in.");
    return MakeFuture(&futures, handle);
  }
  if (action_code_settings.android_package_name.empty() &&
      (action_code_settings.android_install_if_not_available ||
       !action_code_settings.android_minimum_version.empty())) {
    futures.Complete(
        handle, kAuthErrorFailure,
        "ActionCodeSettings::android_package_name must be non-empty when "
        "android_install_if_not_available or android_minimum_version is set.");
    return MakeFuture(&futures, handle);
  }

  JNIEnv* env = Env(auth_data_);
  AuthError build_error = kAuthErrorNone;
  std::string error_message;
  jobject j_settings = BuildJavaActionCodeSettings(
      env, action_code_settings, &build_error, &error_message);
  if (j_settings == nullptr) {
    futures.Complete(handle, build_error, error_message.c_str());
    return MakeFuture(&futures, handle);
  }

  jstring j_email = env->NewStringUTF(email);
  if (env->ExceptionCheck() || j_email == nullptr) {
    if (j_email != nullptr) {
      env->DeleteLocalRef(j_email);
    }
    env->DeleteLocalRef(j_settings);
    AuthError error_code =
        ClearBuilderException(env, kAuthErrorFailure, &error_message);
    futures.Complete(handle, error_code, error_message.c_str());
    return MakeFuture(&futures, handle);
  }

  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kSendSignInLinkToEmail),
      j_email, j_settings);
  env->DeleteLocalRef(j_email);
  env->DeleteLocalRef(j_settings);

  AuthError error_code = CheckAndClearJniAuthExceptions(env, &error_message);
  if (error_code != kAuthErrorNone) {
    if (error_code == kAuthErrorUnimplemented) {
      error_code = kAuthErrorFailure;
    }
    if (pending_result != nullptr) {
      env->DeleteLocalRef(pending_result);
    }
    futures.Complete(handle, error_code, error_message.c_str());
    return MakeFuture(&futures, handle);
  }

  RegisterCallback(pending_result, handle, auth_data_, nullptr);
  env->DeleteLocalRef(pending_result);
  return MakeFuture(&futures, handle);
}

bool Auth::IsSignInWithEmailLink(const char* email_link) const {
  if (!auth_data_ || !email_link || email_link[0] == '\0') {
    return false;
  }
  JNIEnv* env = Env(auth_data_);
  jstring j_link = env->NewStringUTF(email_link);
  if (firebase::util::CheckAndClearJniExceptions(env) || j_link == nullptr) {
    if (j_link != nullptr) {
      env->DeleteLocalRef(j_link);
    }
    return false;
  }
  jboolean result = env->CallBooleanMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kIsSignInWithEmailLink),
      j_link);
  env->DeleteLocalRef(j_link);
  if (firebase::util::CheckAndClearJniExceptions(env)) {
    return false;
  }
  return result == JNI_TRUE;
}

Future<AuthResult> Auth::SignInWithEmailLink(const char* email,
                                             const char* email_link) {
  if (!auth_data_) {
    return Future<AuthResult>();
  }
  ReferenceCountedFutureImpl& futures = auth_data_->future_impl;
  const auto handle =
      futures.SafeAlloc<AuthResult>(kAuthFn_SignInWithEmailLink);

  if (!email || email[0] == '\0') {
    futures.Complete(handle, kAuthErrorMissingEmail,
                     "An email address must be provided.");
    return MakeFuture(&futures, handle);
  }
  if (!email_link || email_link[0] == '\0' ||
      !IsSignInWithEmailLink(email_link)) {
    futures.Complete(handle, kAuthErrorInvalidActionCode,
                     "The email sign-in link is invalid.");
    return MakeFuture(&futures, handle);
  }

  JNIEnv* env = Env(auth_data_);
  std::string error_message;
  jstring j_email = env->NewStringUTF(email);
  if (env->ExceptionCheck() || j_email == nullptr) {
    if (j_email != nullptr) {
      env->DeleteLocalRef(j_email);
    }
    AuthError error_code =
        ClearBuilderException(env, kAuthErrorFailure, &error_message);
    futures.Complete(handle, error_code, error_message.c_str());
    return MakeFuture(&futures, handle);
  }
  jstring j_link = env->NewStringUTF(email_link);
  if (env->ExceptionCheck() || j_link == nullptr) {
    env->DeleteLocalRef(j_email);
    if (j_link != nullptr) {
      env->DeleteLocalRef(j_link);
    }
    AuthError error_code =
        ClearBuilderException(env, kAuthErrorInvalidActionCode, &error_message);
    futures.Complete(handle, error_code, error_message.c_str());
    return MakeFuture(&futures, handle);
  }

  jobject pending_result = env->CallObjectMethod(
      AuthImpl(auth_data_), auth::GetMethodId(auth::kSignInWithEmailLink),
      j_email, j_link);
  env->DeleteLocalRef(j_email);
  env->DeleteLocalRef(j_link);

  AuthError error_code = CheckAndClearJniAuthExceptions(env, &error_message);
  if (error_code != kAuthErrorNone) {
    if (error_code == kAuthErrorUnimplemented) {
      error_code = kAuthErrorInvalidActionCode;
    }
    if (pending_result != nullptr) {
      env->DeleteLocalRef(pending_result);
    }
    futures.Complete(handle, error_code, error_message.c_str());
    return MakeFuture(&futures, handle);
  }

  RegisterCallback(pending_result, handle, auth_data_, ReadAuthResult);
  env->DeleteLocalRef(pending_result);
  return MakeFuture(&futures, handle);
}

void Auth::UseEmulator(std::string host, uint32_t port) {
  SetEmulatorJni(auth_data_, host.c_str(), port);
}

// Not implemented for Android.
void EnableTokenAutoRefresh(AuthData* auth_data) {}
void DisableTokenAutoRefresh(AuthData* auth_data) {}
void InitializeTokenRefresher(AuthData* auth_data) {}
void DestroyTokenRefresher(AuthData* auth_data) {}

}  // namespace auth
}  // namespace firebase
