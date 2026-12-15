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

#include "auth/src/email_link_util.h"

#include <optional>
#include <string>

#include "gtest/gtest.h"

namespace firebase {
namespace auth {
namespace {

TEST(EmailLinkUtilTest, ParsesDirectEmailSignInLink) {
  const std::string url =
      "https://example.firebaseapp.com/__/auth/action"
      "?apiKey=AIzaSyTestKey123&mode=signIn&oobCode=code_abc_789"
      "&continueUrl=https%3A%2F%2Fapp.example.com%2FfinishSignIn";

  const std::optional<ParsedEmailLink> parsed = ParseEmailLink(url);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->oob_code, "code_abc_789");
  EXPECT_EQ(parsed->api_key, "AIzaSyTestKey123");

  const std::optional<std::string> oob = ParseEmailLinkOobCode(url);
  ASSERT_TRUE(oob.has_value());
  EXPECT_EQ(*oob, "code_abc_789");
}

TEST(EmailLinkUtilTest, UnwrapsLinkParameter) {
  const std::string url =
      "https://myapp.page.link/"
      "?link=https%3A%2F%2Fexample.firebaseapp.com%2F__%2Fauth%2Faction"
      "%3FapiKey%3DKeyOne%26mode%3DsignIn%26oobCode%3DWrappedCode1"
      "&apn=com.example.android";

  const std::optional<ParsedEmailLink> parsed = ParseEmailLink(url);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->oob_code, "WrappedCode1");
  EXPECT_EQ(parsed->api_key, "KeyOne");
}

TEST(EmailLinkUtilTest, UnwrapsDeepLinkIdParameter) {
  const std::string url =
      "myapp://google/link/"
      "?deep_link_id=https%3A%2F%2Fexample.firebaseapp.com%2F__%2Fauth%2Faction"
      "%3FapiKey%3DKeyTwo%26mode%3DsignIn%26oobCode%3DDeepCode2";

  const std::optional<ParsedEmailLink> parsed = ParseEmailLink(url);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->oob_code, "DeepCode2");
  EXPECT_EQ(parsed->api_key, "KeyTwo");
}

TEST(EmailLinkUtilTest, UnwrapsTwoHopsDeepLinkIdThenLinkWithDecoyOuterMode) {
  // Hop 0 has decoy mode=app and deep_link_id -> Hop 1 has link -> Hop 2 has
  // mode=signIn&oobCode=TwoHopCode&apiKey=TwoHopKey.
  const std::string url =
      "myapp://open/?mode=app&deep_link_id="
      "https%3A%2F%2Fwrapper.example.com%2F%3Flink%3D"
      "https%253A%252F%252Fproj.firebaseapp.com%252F__%252Fauth%252Faction"
      "%253Fmode%253DsignIn%2526oobCode%253DTwoHopCode%2526apiKey%"
      "253DTwoHopKey";

  const std::optional<ParsedEmailLink> parsed = ParseEmailLink(url);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->oob_code, "TwoHopCode");
  EXPECT_EQ(parsed->api_key, "TwoHopKey");
}

TEST(EmailLinkUtilTest, RejectsNestingBeyondTwoHops) {
  // Hop 0 -> Hop 1 -> Hop 2 -> Hop 3 (exceeds max 2 unwrap hops).
  const std::string url =
      "https://h0.example.com/?link="
      "https%3A%2F%2Fh1.example.com%2F%3Flink%3D"
      "https%253A%252F%252Fh2.example.com%252F%253Flink%253D"
      "https%25253A%25252F%25252Fh3.example.com%25252F%25253Fmode%25253DsignIn"
      "%252526oobCode%25253DTooDeep%252526apiKey%25253DK";

  EXPECT_FALSE(ParseEmailLink(url).has_value());
}

TEST(EmailLinkUtilTest, StripsFragmentsOnInitialAndWrappedHops) {
  const std::string direct =
      "https://example.firebaseapp.com/__/auth/action"
      "?mode=signIn&apiKey=FragKey&oobCode=FragCode#section";
  const std::optional<ParsedEmailLink> parsed_direct = ParseEmailLink(direct);
  ASSERT_TRUE(parsed_direct.has_value());
  EXPECT_EQ(parsed_direct->oob_code, "FragCode");
  EXPECT_EQ(parsed_direct->api_key, "FragKey");

  const std::string wrapped =
      "https://wrapper.example.com/?link="
      "https%3A%2F%2Fexample.firebaseapp.com%2F__%2Fauth%2Faction"
      "%3Fmode%3DsignIn%26apiKey%3DWrappedFragKey%26oobCode%3DWrappedFragCode"
      "%23inner_frag#outer_frag";
  const std::optional<ParsedEmailLink> parsed_wrapped = ParseEmailLink(wrapped);
  ASSERT_TRUE(parsed_wrapped.has_value());
  EXPECT_EQ(parsed_wrapped->oob_code, "WrappedFragCode");
  EXPECT_EQ(parsed_wrapped->api_key, "WrappedFragKey");
}

TEST(EmailLinkUtilTest,
     StrictPercentDecodingPreservesPlusAndRejectsBadEscapes) {
  const std::string with_plus_and_hex =
      "https://example.firebaseapp.com/__/auth/action"
      "?mode=signIn&oobCode=a+b%2Bc%2Fd%3De&apiKey=Key%2B1";
  const std::optional<ParsedEmailLink> parsed =
      ParseEmailLink(with_plus_and_hex);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->oob_code, "a+b+c/d=e");
  EXPECT_EQ(parsed->api_key, "Key+1");

  // Non-hex escape.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=abc%ZZ&apiKey=K")
          .has_value());
  // Trailing '%'.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=abc%&apiKey=K")
          .has_value());
  // Incomplete '%A'.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=abc%A&apiKey=K")
          .has_value());
  // Embedded NUL '%00'.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=abc%00def&apiKey=K")
          .has_value());
  // Malformed escape in key.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=C&apiKey=K&bad%2G=1")
          .has_value());
}

TEST(EmailLinkUtilTest, StrictPercentDecodingValidatesUtf8) {
  // Valid multi-byte UTF-8 sequences (2-byte, 3-byte, 4-byte, and boundaries).
  const std::optional<ParsedEmailLink> valid_utf8 = ParseEmailLink(
      "https://e.com/?mode=signIn"
      "&oobCode=caf%C3%A9_%E2%82%AC_%F0%9F%98%80"
      "&apiKey=%E0%A0%80%ED%9F%BF%EE%80%80%F0%90%80%80%F4%8F%BF%BF");
  ASSERT_TRUE(valid_utf8.has_value());
  EXPECT_EQ(valid_utf8->oob_code, "caf\xC3\xA9_\xE2\x82\xAC_\xF0\x9F\x98\x80");
  EXPECT_EQ(valid_utf8->api_key,
            "\xE0\xA0\x80\xED\x9F\xBF\xEE\x80\x80\xF0\x90\x80\x80"
            "\xF4\x8F\xBF\xBF");

  // Invalid bytes %FF%FE.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%FF%FE&apiKey=K")
          .has_value());
  // Lone continuation byte.
  EXPECT_FALSE(ParseEmailLink("https://e.com/?mode=signIn&oobCode=%80&apiKey=K")
                   .has_value());
  // Truncated 2-byte, 3-byte, and 4-byte sequences.
  EXPECT_FALSE(ParseEmailLink("https://e.com/?mode=signIn&oobCode=%C3&apiKey=K")
                   .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%E2%82&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%F0%9F%98&apiKey=K")
          .has_value());
  // Overlong encodings (2-byte, 3-byte, 4-byte).
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%C0%AF&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%C1%BF&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%E0%9F%BF&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%F0%8F%BF%BF&apiKey=K")
          .has_value());
  // UTF-16 surrogates (U+D800 and U+DFFF).
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%ED%A0%80&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%ED%BF%BF&apiKey=K")
          .has_value());
  // Code points above U+10FFFF.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%F4%90%80%80&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=%F5%80%80%80&apiKey=K")
          .has_value());
  // Invalid raw non-UTF-8 bytes in value and key.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=\xFF\xFE&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=C&apiKey=K&\xFF=1")
          .has_value());
  // Invalid UTF-8 in apiKey.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=C&apiKey=%ED%A0%80")
          .has_value());
}

TEST(EmailLinkUtilTest, DuplicateQueryKeysUseFirstWinsPrecedence) {
  const std::string first_wins_valid =
      "https://example.firebaseapp.com/__/auth/action"
      "?mode=signIn&mode=resetPassword&oobCode=FIRST&oobCode=SECOND"
      "&apiKey=FIRST_KEY&apiKey=SECOND_KEY";
  const std::optional<ParsedEmailLink> parsed =
      ParseEmailLink(first_wins_valid);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->oob_code, "FIRST");
  EXPECT_EQ(parsed->api_key, "FIRST_KEY");

  // First mode is resetPassword; later mode=signIn must be ignored.
  const std::string first_wins_invalid_mode =
      "https://example.firebaseapp.com/__/auth/action"
      "?mode=resetPassword&mode=signIn&oobCode=CODE&apiKey=KEY";
  EXPECT_FALSE(ParseEmailLink(first_wins_invalid_mode).has_value());

  // First oobCode is empty; later oobCode must be ignored.
  const std::string first_wins_empty_oob =
      "https://example.firebaseapp.com/__/auth/action"
      "?mode=signIn&oobCode=&oobCode=SECOND&apiKey=KEY";
  EXPECT_FALSE(ParseEmailLink(first_wins_empty_oob).has_value());
}

TEST(EmailLinkUtilTest, RejectsInvalidAndNonSignInLinks) {
  EXPECT_FALSE(ParseEmailLink("").has_value());
  EXPECT_FALSE(ParseEmailLink("https://example.com/no-query").has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://example.com/?oobCode=C&apiKey=K").has_value());

  // Non-signIn modes and wrong casing.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=resetPassword&oobCode=C&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=verifyEmail&oobCode=C&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=recoverEmail&oobCode=C&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink(
          "https://e.com/?mode=verifyAndChangeEmail&oobCode=C&apiKey=K")
          .has_value());
  EXPECT_FALSE(
      ParseEmailLink(
          "https://e.com/?mode=verifyBeforeChangeEmail&oobCode=C&apiKey=K")
          .has_value());
  EXPECT_FALSE(ParseEmailLink("https://e.com/?mode=SIGNIN&oobCode=C&apiKey=K")
                   .has_value());
  EXPECT_FALSE(ParseEmailLink("https://e.com/?mode=signin&oobCode=C&apiKey=K")
                   .has_value());

  // Missing or empty oobCode / apiKey.
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&apiKey=K").has_value());
  EXPECT_FALSE(ParseEmailLink("https://e.com/?mode=signIn&oobCode=&apiKey=K")
                   .has_value());
  EXPECT_FALSE(
      ParseEmailLink("https://e.com/?mode=signIn&oobCode=C").has_value());
  EXPECT_FALSE(ParseEmailLink("https://e.com/?mode=signIn&oobCode=C&apiKey=")
                   .has_value());

  // Must never unwrap continueUrl.
  EXPECT_FALSE(
      ParseEmailLink(
          "https://e.com/?continueUrl="
          "https%3A%2F%2Fe.com%2F%3Fmode%3DsignIn%26oobCode%3DX%26apiKey%3DK")
          .has_value());
}

TEST(EmailLinkUtilTest, BuildNormalizedEmailLinkRoundTripsReservedCharacters) {
  const ParsedEmailLink original{"code+with/chars=and&percent%#hash",
                                 "key+1/2=3&4%5#6"};
  const std::string normalized = BuildNormalizedEmailLink(original);
  EXPECT_EQ(normalized,
            "https://localhost/__/auth/action?mode=signIn"
            "&oobCode=code%2Bwith%2Fchars%3Dand%26percent%25%23hash"
            "&apiKey=key%2B1%2F2%3D3%264%255%236");

  const std::optional<ParsedEmailLink> round_tripped =
      ParseEmailLink(normalized);
  ASSERT_TRUE(round_tripped.has_value());
  EXPECT_EQ(round_tripped->oob_code, original.oob_code);
  EXPECT_EQ(round_tripped->api_key, original.api_key);
}

TEST(EmailLinkUtilTest, ValidatesContinueUrls) {
  EXPECT_TRUE(IsValidContinueUrl("https://example.com"));
  EXPECT_TRUE(IsValidContinueUrl("https://example.com/finishSignIn?foo=1"));
  EXPECT_TRUE(IsValidContinueUrl("http://localhost:8080/callback"));
  EXPECT_TRUE(IsValidContinueUrl("my-app+v1.0://auth/complete"));
  EXPECT_TRUE(IsValidContinueUrl("https://[::1]:8443/path"));
  EXPECT_TRUE(IsValidContinueUrl("https://user@example.com/path"));
  EXPECT_TRUE(IsValidContinueUrl("https://example.com/caf\xC3\xA9"));

  EXPECT_FALSE(IsValidContinueUrl(""));
  EXPECT_FALSE(IsValidContinueUrl("example.com/finish"));
  EXPECT_FALSE(IsValidContinueUrl("/relative/path"));
  EXPECT_FALSE(IsValidContinueUrl("://example.com"));
  EXPECT_FALSE(IsValidContinueUrl("1http://example.com"));
  EXPECT_FALSE(IsValidContinueUrl("ht_tp://example.com"));
  EXPECT_FALSE(IsValidContinueUrl("https://"));
  EXPECT_FALSE(IsValidContinueUrl("https:///path"));
  EXPECT_FALSE(IsValidContinueUrl("https://?query=1"));
  EXPECT_FALSE(IsValidContinueUrl("https://#frag"));
  EXPECT_FALSE(IsValidContinueUrl("https://:8080/path"));
  EXPECT_FALSE(IsValidContinueUrl("https://user@/path"));
  EXPECT_FALSE(IsValidContinueUrl("https://[]/path"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/has space"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\tbad"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\nbad"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\rbad"));
  EXPECT_FALSE(
      IsValidContinueUrl(std::string_view("https://example.com/\x7f", 21)));
  EXPECT_FALSE(
      IsValidContinueUrl(std::string_view("https://example.com/\0bad", 24)));
  // Invalid raw UTF-8 sequences in continue URL.
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\xFF\xFE"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\xC3"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\xC0\xAF"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\xED\xA0\x80"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\xF4\x90\x80\x80"));
  EXPECT_FALSE(IsValidContinueUrl("https://example.com/\x80"));
}

}  // namespace
}  // namespace auth
}  // namespace firebase
