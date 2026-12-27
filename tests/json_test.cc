// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "src/json.h"

#include <cstdint>
#include <limits>
#include <string>

#include "test_util.h"

namespace {

using loom_serve_voice::IsValidUtf8;
using loom_serve_voice::JsonValue;
using loom_serve_voice::ParseJson;
using loom_serve_voice::SerializeJson;

JsonValue ParseOk(const std::string& text) {
  JsonValue value;
  std::string error;
  if (!ParseJson(text, &value, &error)) {
    loom_serve_voice_test::Fail(
        __FILE__, __LINE__, "ParseJson failed for '" + text + "': " + error);
  }
  return value;
}

void ExpectParseError(const std::string& text) {
  JsonValue value;
  std::string error;
  CHECK(!ParseJson(text, &value, &error));
  CHECK(!error.empty());
}

void TestParseBasics() {
  JsonValue object = ParseOk(
      R"({"type":"stream.open","n":42,"neg":-7,"f":1.5,"ok":true,
          "none":null,"arr":[1,"two",false]})");
  CHECK(object.is_object());
  CHECK_EQ_STR(object.Find("type")->string_value(), "stream.open");
  uint64_t u = 0;
  CHECK(object.Find("n")->GetUint64(&u));
  CHECK_EQ_U(u, 42);
  int64_t i = 0;
  CHECK(object.Find("neg")->GetInt64(&i));
  CHECK_EQ_I(i, -7);
  CHECK_NEAR(object.Find("f")->double_value(), 1.5, 1e-9);
  CHECK(object.Find("ok")->bool_value());
  CHECK(object.Find("none")->is_null());
  CHECK_EQ_U(object.Find("arr")->array_items().size(), 3);
  CHECK_EQ_STR(object.Find("arr")->array_items()[1].string_value(), "two");
  CHECK(object.Find("missing") == nullptr);
}

void TestIntegerPrecisionAndUri() {
  JsonValue big = ParseOk("18446744073709551615");
  uint64_t u = 0;
  CHECK(big.GetUint64(&u));
  CHECK_EQ_U(u, std::numeric_limits<uint64_t>::max());
  JsonValue min_int = ParseOk("-9223372036854775808");
  int64_t i = 0;
  CHECK(min_int.GetInt64(&i));
  CHECK(i == std::numeric_limits<int64_t>::min());
  JsonValue neg_zero = ParseOk("-0");
  CHECK(neg_zero.is_integer());
  CHECK(neg_zero.GetInt64(&i));
  CHECK_EQ_I(i, 0);
  JsonValue overflow = ParseOk("18446744073709551616");
  CHECK(!overflow.is_integer());
  CHECK(overflow.is_number());
}

void TestStringsAndUnicode() {
  JsonValue value = ParseOk(
      R"({"s":"quote:\" slash:\\ controls:\b\f\n\r\t",
          "u":"\u0041\u00e9\u2028\ud83d\ude00"})");
  CHECK_EQ_STR(value.Find("s")->string_value(),
               "quote:\" slash:\\ controls:\b\f\n\r\t");
  CHECK_EQ_STR(value.Find("u")->string_value(),
               "A\xC3\xA9\xE2\x80\xA8\xF0\x9F\x98\x80");
  const std::string serialized = SerializeJson(value);
  JsonValue roundtrip = ParseOk(serialized);
  CHECK_EQ_STR(roundtrip.Find("s")->string_value(),
               value.Find("s")->string_value());
  CHECK_EQ_STR(roundtrip.Find("u")->string_value(),
               value.Find("u")->string_value());
  JsonValue control = JsonValue::String(std::string("\x01\"\\", 3));
  CHECK_EQ_STR(SerializeJson(control), "\"\\u0001\\\"\\\\\"");
}

void TestSerializeContainers() {
  JsonValue::Object fields;
  fields.emplace_back("a", JsonValue::Uint(1));
  fields.emplace_back("b", JsonValue::Bool(false));
  JsonValue::Array array;
  array.push_back(JsonValue::String("x"));
  array.push_back(JsonValue::Double(0.5));
  array.push_back(JsonValue::ObjectValue(std::move(fields)));
  const std::string serialized =
      SerializeJson(JsonValue::ArrayValue(std::move(array)));
  CHECK_EQ_STR(serialized, "[\"x\",0.5,{\"a\":1,\"b\":false}]");
  JsonValue reparsed = ParseOk(serialized);
  CHECK_EQ_STR(SerializeJson(reparsed), serialized);
}

void TestParseErrors() {
  ExpectParseError("");
  ExpectParseError("   ");
  ExpectParseError("{");
  ExpectParseError("{\"a\":1,}");
  ExpectParseError("{\"a\":1} trailing");
  ExpectParseError("{\"a\":1,\"a\":2}");
  ExpectParseError("[1,2");
  ExpectParseError("\"unterminated");
  ExpectParseError("\"bad\nescape\"");
  ExpectParseError("\"\\ud800\"");
  ExpectParseError("\"\\udc00\"");
  ExpectParseError("\"\\ud800\\u0041\"");
  ExpectParseError("01");
  ExpectParseError("+1");
  ExpectParseError("-");
  ExpectParseError("1.");
  ExpectParseError("1e");
  ExpectParseError("1e9999");
  ExpectParseError("nul");
  ExpectParseError("NaN");
  ExpectParseError("\xFF");
  std::string deep(100, '[');
  deep.append(100, ']');
  ExpectParseError(deep);
}

void TestUtf8Validation() {
  CHECK(IsValidUtf8("plain ascii"));
  CHECK(IsValidUtf8("caf\xC3\xA9"));
  CHECK(IsValidUtf8("\xE2\x82\xAC"));
  CHECK(IsValidUtf8("\xF0\x9F\x98\x80"));
  CHECK(!IsValidUtf8("\xC0\xAF"));
  CHECK(!IsValidUtf8("\xE0\x80\xAF"));
  CHECK(!IsValidUtf8("\xED\xA0\x80"));
  CHECK(!IsValidUtf8("\xF4\x90\x80\x80"));
  CHECK(!IsValidUtf8("\x80"));
  CHECK(!IsValidUtf8("\xC3"));
}

}  // namespace

int main() {
  TestParseBasics();
  TestIntegerPrecisionAndUri();
  TestStringsAndUnicode();
  TestSerializeContainers();
  TestParseErrors();
  TestUtf8Validation();
  return 0;
}
