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

package com.google.firebase.auth;

import android.app.Activity;
import com.google.android.gms.tasks.Task;
import com.google.firebase.FirebaseApiNotAvailableException;
import com.google.firebase.FirebaseApp;
import com.google.firebase.FirebaseException;
import com.google.firebase.FirebaseNetworkException;
import com.google.firebase.FirebaseTooManyRequestsException;
import com.google.firebase.testing.cppsdk.ConfigAndroid;
import com.google.firebase.testing.cppsdk.ConfigRow;
import com.google.firebase.testing.cppsdk.FakeListener;
import com.google.firebase.testing.cppsdk.TickerAndroid;
import java.util.ArrayList;
import java.util.Random;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Fake FirebaseAuth */
public final class FirebaseAuth {
  // This makes the signed-in status consistent and thus makes setting up test data config easier.
  private boolean signedIn = false;

  // Random number generator for listener callback delays.
  private final Random randomDelay = new Random();

  private final ArrayList<AuthStateListener> authStateListeners = new ArrayList<>();
  private final ArrayList<IdTokenListener> idTokenListeners = new ArrayList<>();

  private String languageCode;

  public static FirebaseAuth getInstance(FirebaseApp firebaseApp) {
    return new FirebaseAuth();
  }

  public FirebaseUser getCurrentUser() {
    if (signedIn) {
      return new FirebaseUser();
    } else {
      return null;
    }
  }

  public static <T> Task<T> applyAuthExceptionFromConfig(Task<T> task, String exceptionMsg) {
    Pattern r = Pattern.compile("^\\[(.*)[?!:]:?(.*)\\] (.*)");
    Matcher matcher = r.matcher(exceptionMsg);
    if (matcher.find()) {
      String exceptionName = matcher.group(1);
      String errorCode = matcher.group(2);
      String errorMessage = matcher.group(3);
      if (exceptionName.equals("FirebaseAuthInvalidCredentialsException")) {
        task.setException(new FirebaseAuthInvalidCredentialsException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthActionCodeException")) {
        task.setException(new FirebaseAuthActionCodeException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthEmailException")) {
        task.setException(new FirebaseAuthEmailException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthException")) {
        task.setException(new FirebaseAuthException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthInvalidUserException")) {
        task.setException(new FirebaseAuthInvalidUserException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthRecentLoginRequiredException")) {
        task.setException(new FirebaseAuthRecentLoginRequiredException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthUserCollisionException")) {
        task.setException(new FirebaseAuthUserCollisionException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseAuthWeakPasswordException")) {
        task.setException(new FirebaseAuthWeakPasswordException(errorCode, errorMessage));
      } else if (exceptionName.equals("FirebaseApiNotAvailableException")) {
        task.setException(new FirebaseApiNotAvailableException(errorMessage));
      } else if (exceptionName.equals("FirebaseException")) {
        task.setException(new FirebaseException(errorMessage));
      } else if (exceptionName.equals("FirebaseNetworkException")) {
        task.setException(new FirebaseNetworkException(errorMessage));
      } else if (exceptionName.equals("FirebaseTooManyRequestsException")) {
        task.setException(new FirebaseTooManyRequestsException(errorMessage));
      }
    }
    return task;
  }

  /**
   * Delay the calling thread between 0..100ms.
   */
  private void randomDelayThread() {
    try {
      Thread.sleep(randomDelay.nextInt(100));
    } catch (InterruptedException e) {
      // ignore
    }
  }

  public void addAuthStateListener(final AuthStateListener listener) {
    authStateListeners.add(listener);
    new Thread(new Runnable() {
      @Override
      public void run() {
        randomDelayThread();
        listener.onAuthStateChanged(FirebaseAuth.this);
      }
    }).start();
  }

  public void removeAuthStateListener(AuthStateListener listener) {
    authStateListeners.remove(listener);
  }

  public void addIdTokenListener(final IdTokenListener listener) {
    idTokenListeners.add(listener);
    new Thread(new Runnable() {
      @Override
      public void run() {
        randomDelayThread();
        listener.onIdTokenChanged(FirebaseAuth.this);
      }
    }).start();
  }

  public void removeIdTokenListener(IdTokenListener listener) {
    idTokenListeners.remove(listener);
  }

  public void signOut() {
    signedIn = false;
  }

  public void setLanguageCode(String languageCode) {
    this.languageCode = languageCode;
  }

  public String getLanguageCode() {
    return languageCode;
  }

  /** Sets the user-facing language code to be the default app language. */
  public void useAppLanguage() {
    languageCode = "en-US";
  }

  public Task<SignInMethodQueryResult> fetchSignInMethodsForEmail(String email) {
    return null;
  }

  /** A generic helper function to mimic all types of sign-in actions. */
  private Task<AuthResult> signInHelper(String configKey) {
    Task<AuthResult> result = Task.forResult(configKey, new AuthResult());

    ConfigRow row = ConfigAndroid.get(configKey);
    if (!row.futuregeneric().throwexception()) {
      result.addListener(new FakeListener<AuthResult>() {
        @Override
        public void onSuccess(AuthResult res) {
          signedIn = true;
          for (AuthStateListener listener : authStateListeners) {
            listener.onAuthStateChanged(FirebaseAuth.this);
          }
        }
      });
    } else {
      result = applyAuthExceptionFromConfig(result, row.futuregeneric().exceptionmsg());
    }

    TickerAndroid.register(result);
    return result;
  }

  public Task<AuthResult> signInWithCustomToken(String token) {
    return signInHelper("FirebaseAuth.signInWithCustomToken");
  }

  public Task<AuthResult> signInWithCredential(AuthCredential credential) {
    return signInHelper("FirebaseAuth.signInWithCredential");
  }

  public Task<AuthResult> signInAnonymously() {
    return signInHelper("FirebaseAuth.signInAnonymously");
  }

  public Task<AuthResult> signInWithEmailAndPassword(String email, String password) {
    return signInHelper("FirebaseAuth.signInWithEmailAndPassword");
  }

  /**
   * Signs in the user using the mobile browser (either a Custom Chrome Tab or the device's default
   * browser) for the given {@code provider}.
   *
   * <p>Note: this call has a UI associated with it, unlike the majority of calls in FirebaseAuth.
   *
   * <h5>Exceptions</h5>
   *
   * <ul>
   *   <li>{@link FirebaseAuthInvalidCredentialsException} thrown if the credential generated from
   *       the flow is malformed or expired.
   *   <li>{@link FirebaseAuthInvalidUserException} thrown if the user has been disabled by an
   *       administrator.
   *   <li>{@link FirebaseAuthUserCollisionException} thrown if the email that keys the user that is
   *       signing in is already in use.
   *   <li>{@link FirebaseAuthWebException} thrown if there is an operation already in progress, the
   *       pending operation was canceled, there is a problem with 3rd party cookies in the browser,
   *       or some other error in the web context has occurred.
   *   <li>{@link FirebaseAuthException} thrown if signing in via this method has been disabled in
   *       the Firebase Console, or if the {@code provider} passed is configured improperly.
   * </ul>
   *
   * @param activity the current {@link Activity} from which you intend to launch this flow.
   * @param federatedAuthProvider an {@link FederatedAuthProvider} configured with information about
   *     how you intend the user to sign in.
   * @return a {@link Task} with a reference to an {@link AuthResult} with user information upon
   *     success
   */
  public Task<AuthResult> startActivityForSignInWithProvider(
      Activity activity, FederatedAuthProvider federatedAuthProvider) {
    return signInHelper("FirebaseAuth.startActivityForSignInWithProvider");
  }

  public Task<AuthResult> createUserWithEmailAndPassword(String email, String password) {
    return signInHelper("FirebaseAuth.createUserWithEmailAndPassword");
  }

  public Task<Void> sendPasswordResetEmail(String email) {
    Task<Void> result = Task.forResult("FirebaseAuth.sendPasswordResetEmail", null);
    ConfigRow row = ConfigAndroid.get("FirebaseAuth.sendPasswordResetEmail");
    if (row.futuregeneric().throwexception()) {
      result = applyAuthExceptionFromConfig(result, row.futuregeneric().exceptionmsg());
    }
    TickerAndroid.register(result);
    return result;
  }

  public Task<Void> sendSignInLinkToEmail(String email, ActionCodeSettings actionCodeSettings) {
    Task<Void> result = Task.forResult("FirebaseAuth.sendSignInLinkToEmail", null);
    ConfigRow row = ConfigAndroid.get("FirebaseAuth.sendSignInLinkToEmail");
    if (row.futuregeneric().throwexception()) {
      result = applyAuthExceptionFromConfig(result, row.futuregeneric().exceptionmsg());
    }
    TickerAndroid.register(result);
    return result;
  }

  private static int hexDigitValue(char c) {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
      return 10 + (c - 'A');
    }
    if (c >= 'a' && c <= 'f') {
      return 10 + (c - 'a');
    }
    return -1;
  }

  private static String strictPercentDecode(String input) {
    StringBuilder sb = new StringBuilder(input.length());
    for (int i = 0; i < input.length(); ++i) {
      char c = input.charAt(i);
      if (c == '%') {
        if (i + 2 >= input.length()) {
          return null;
        }
        int hi = hexDigitValue(input.charAt(i + 1));
        int lo = hexDigitValue(input.charAt(i + 2));
        if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) {
          return null;
        }
        sb.append((char) ((hi << 4) | lo));
        i += 2;
      } else {
        sb.append(c);
      }
    }
    return sb.toString();
  }

  static boolean isValidSignInEmailLink(String emailLink) {
    if (emailLink == null || emailLink.isEmpty()) {
      return false;
    }
    String active = emailLink;
    for (int hop = 0; hop <= 2; ++hop) {
      int hashIdx = active.indexOf('#');
      if (hashIdx >= 0) {
        active = active.substring(0, hashIdx);
      }
      int queryIdx = active.indexOf('?');
      if (queryIdx < 0) {
        return false;
      }
      String query = active.substring(queryIdx + 1);
      String mode = null;
      String oobCode = null;
      String apiKey = null;
      String deepLinkId = null;
      String link = null;
      for (String segment : query.split("&")) {
        if (segment.isEmpty()) {
          continue;
        }
        int eqIdx = segment.indexOf('=');
        String rawKey = eqIdx < 0 ? segment : segment.substring(0, eqIdx);
        String rawVal = eqIdx < 0 ? "" : segment.substring(eqIdx + 1);
        String key = strictPercentDecode(rawKey);
        String val = strictPercentDecode(rawVal);
        if (key == null || val == null) {
          return false;
        }
        if ("mode".equals(key) && mode == null) {
          mode = val;
        } else if ("oobCode".equals(key) && oobCode == null) {
          oobCode = val;
        } else if ("apiKey".equals(key) && apiKey == null) {
          apiKey = val;
        } else if ("deep_link_id".equals(key) && deepLinkId == null) {
          deepLinkId = val;
        } else if ("link".equals(key) && link == null) {
          link = val;
        }
      }
      if ("signIn".equals(mode) && oobCode != null && !oobCode.isEmpty() && apiKey != null
          && !apiKey.isEmpty()) {
        return true;
      }
      if (hop == 2) {
        return false;
      }
      if (deepLinkId != null && !deepLinkId.isEmpty()) {
        active = deepLinkId;
      } else if (link != null && !link.isEmpty()) {
        active = link;
      } else {
        return false;
      }
    }
    return false;
  }

  public boolean isSignInWithEmailLink(String emailLink) {
    return isValidSignInEmailLink(emailLink);
  }

  public Task<AuthResult> signInWithEmailLink(String email, String emailLink) {
    return signInHelper("FirebaseAuth.signInWithEmailLink");
  }

  /** AuthStateListener */
  public interface AuthStateListener {
    void onAuthStateChanged(FirebaseAuth auth);
  }

  /** IdTokenListener */
  public interface IdTokenListener {
    void onIdTokenChanged(FirebaseAuth auth);
  }
}
