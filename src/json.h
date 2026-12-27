// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_SRC_JSON_H_
#define LOOM_SERVE_VOICE_SRC_JSON_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace loom_serve_voice {

// Minimal RFC 8259 JSON value used by the protocol shell. Integer numbers keep
// their exact uint64/int64 value so frame/seq accounting is lossless.
class JsonValue {
 public:
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
  using Array = std::vector<JsonValue>;
  using Object = std::vector<std::pair<std::string, JsonValue>>;

  JsonValue();

  static JsonValue Null();
  static JsonValue Bool(bool value);
  static JsonValue String(std::string value);
  static JsonValue Uint(uint64_t value);
  static JsonValue Int(int64_t value);
  static JsonValue Double(double value);
  static JsonValue ArrayValue(Array value);
  static JsonValue ObjectValue(Object value);

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::kNull; }
  bool is_bool() const { return type_ == Type::kBool; }
  bool is_number() const { return type_ == Type::kNumber; }
  bool is_string() const { return type_ == Type::kString; }
  bool is_array() const { return type_ == Type::kArray; }
  bool is_object() const { return type_ == Type::kObject; }

  bool bool_value() const { return bool_value_; }
  const std::string& string_value() const { return string_value_; }
  double double_value() const { return double_value_; }
  bool is_integer() const { return is_integer_; }

  // Returns true only for exact non-negative/negative integers.
  bool GetUint64(uint64_t* out) const;
  bool GetInt64(int64_t* out) const;

  const Array& array_items() const { return array_value_; }
  const Object& object_items() const { return object_value_; }

  // Returns the first field with `key`, or nullptr.
  const JsonValue* Find(std::string_view key) const;

 private:
  Type type_ = Type::kNull;
  bool bool_value_ = false;
  bool is_integer_ = false;
  bool is_negative_ = false;
  uint64_t uint_value_ = 0;
  double double_value_ = 0.0;
  std::string string_value_;
  Array array_value_;
  Object object_value_;
};

// Parses one complete JSON text. Rejects invalid UTF-8, duplicate object keys,
// trailing data and nesting deeper than 64 levels.
bool ParseJson(std::string_view text, JsonValue* out, std::string* error);

// Serializes to compact JSON. Callers must not construct non-finite doubles.
std::string SerializeJson(const JsonValue& value);

// Validates strict UTF-8.
bool IsValidUtf8(std::string_view text);

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_SRC_JSON_H_
