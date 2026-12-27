// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "json.h"

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>

namespace loom_serve_voice {

JsonValue::JsonValue() = default;

JsonValue JsonValue::Null() { return JsonValue(); }

JsonValue JsonValue::Bool(bool value) {
  JsonValue out;
  out.type_ = Type::kBool;
  out.bool_value_ = value;
  return out;
}

JsonValue JsonValue::String(std::string value) {
  JsonValue out;
  out.type_ = Type::kString;
  out.string_value_ = std::move(value);
  return out;
}

JsonValue JsonValue::Uint(uint64_t value) {
  JsonValue out;
  out.type_ = Type::kNumber;
  out.is_integer_ = true;
  out.is_negative_ = false;
  out.uint_value_ = value;
  out.double_value_ = static_cast<double>(value);
  return out;
}

JsonValue JsonValue::Int(int64_t value) {
  JsonValue out;
  out.type_ = Type::kNumber;
  out.is_integer_ = true;
  out.double_value_ = static_cast<double>(value);
  if (value >= 0) {
    out.is_negative_ = false;
    out.uint_value_ = static_cast<uint64_t>(value);
  } else {
    out.is_negative_ = true;
    out.uint_value_ = static_cast<uint64_t>(-(value + 1)) + 1u;
  }
  return out;
}

JsonValue JsonValue::Double(double value) {
  JsonValue out;
  out.type_ = Type::kNumber;
  out.is_integer_ = false;
  out.is_negative_ = value < 0.0 || (value == 0.0 && std::signbit(value));
  out.double_value_ = value;
  return out;
}

JsonValue JsonValue::ArrayValue(Array value) {
  JsonValue out;
  out.type_ = Type::kArray;
  out.array_value_ = std::move(value);
  return out;
}

JsonValue JsonValue::ObjectValue(Object value) {
  JsonValue out;
  out.type_ = Type::kObject;
  out.object_value_ = std::move(value);
  return out;
}

bool JsonValue::GetUint64(uint64_t* out) const {
  if (type_ != Type::kNumber || !is_integer_ || is_negative_) {
    return false;
  }
  *out = uint_value_;
  return true;
}

bool JsonValue::GetInt64(int64_t* out) const {
  if (type_ != Type::kNumber || !is_integer_) {
    return false;
  }
  if (!is_negative_) {
    if (uint_value_ >
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    *out = static_cast<int64_t>(uint_value_);
    return true;
  }
  const uint64_t limit =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1u;
  if (uint_value_ > limit) {
    return false;
  }
  if (uint_value_ == limit) {
    *out = std::numeric_limits<int64_t>::min();
    return true;
  }
  *out = -static_cast<int64_t>(uint_value_);
  return true;
}

const JsonValue* JsonValue::Find(std::string_view key) const {
  if (type_ != Type::kObject) {
    return nullptr;
  }
  for (const auto& entry : object_value_) {
    if (entry.first == key) {
      return &entry.second;
    }
  }
  return nullptr;
}

bool IsValidUtf8(std::string_view text) {
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t need = 0;
    uint32_t cp = 0;
    if (c >= 0xC2 && c <= 0xDF) {
      need = 1;
      cp = c & 0x1Fu;
    } else if (c >= 0xE0 && c <= 0xEF) {
      need = 2;
      cp = c & 0x0Fu;
    } else if (c >= 0xF0 && c <= 0xF4) {
      need = 3;
      cp = c & 0x07u;
    } else {
      return false;
    }
    if (i + need >= n) {
      return false;
    }
    for (size_t k = 1; k <= need; ++k) {
      const uint8_t cc = static_cast<uint8_t>(text[i + k]);
      if ((cc & 0xC0u) != 0x80u) {
        return false;
      }
      cp = (cp << 6) | (cc & 0x3Fu);
    }
    if (need == 1 && cp < 0x80) {
      return false;
    }
    if (need == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) {
      return false;
    }
    if (need == 3 && (cp < 0x10000 || cp > 0x10FFFF)) {
      return false;
    }
    i += need + 1;
  }
  return true;
}

namespace {

class Parser {
 public:
  explicit Parser(std::string_view text) : text_(text) {}

  bool Parse(JsonValue* out) {
    SkipWhitespace();
    if (!ParseValue(out, 0)) {
      return false;
    }
    SkipWhitespace();
    if (pos_ != text_.size()) {
      return Fail("unexpected trailing data");
    }
    return true;
  }

  const std::string& error() const { return error_; }

 private:
  bool Fail(const std::string& message) {
    if (error_.empty()) {
      error_ = message + " at byte " + std::to_string(pos_);
    }
    return false;
  }

  void SkipWhitespace() {
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool ParseValue(JsonValue* out, int depth) {
    if (depth > 64) {
      return Fail("nesting too deep");
    }
    if (pos_ >= text_.size()) {
      return Fail("unexpected end of input");
    }
    const char c = text_[pos_];
    switch (c) {
      case 'n':
        return ParseLiteral("null", JsonValue::Null(), out);
      case 't':
        return ParseLiteral("true", JsonValue::Bool(true), out);
      case 'f':
        return ParseLiteral("false", JsonValue::Bool(false), out);
      case '"': {
        std::string value;
        if (!ParseString(&value)) {
          return false;
        }
        *out = JsonValue::String(std::move(value));
        return true;
      }
      case '[':
        return ParseArray(out, depth);
      case '{':
        return ParseObject(out, depth);
      default:
        if (c == '-' || (c >= '0' && c <= '9')) {
          return ParseNumber(out);
        }
        return Fail("unexpected character");
    }
  }

  bool ParseLiteral(std::string_view literal, JsonValue value, JsonValue* out) {
    if (text_.substr(pos_, literal.size()) != literal) {
      return Fail("invalid literal");
    }
    pos_ += literal.size();
    *out = std::move(value);
    return true;
  }

  static int HexDigit(char c) {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  }

  bool ParseHex4(uint32_t* out) {
    if (pos_ + 4 > text_.size()) {
      return Fail("truncated unicode escape");
    }
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
      const int digit = HexDigit(text_[pos_ + i]);
      if (digit < 0) {
        return Fail("invalid unicode escape");
      }
      value = (value << 4) | static_cast<uint32_t>(digit);
    }
    pos_ += 4;
    *out = value;
    return true;
  }

  static void AppendUtf8(uint32_t cp, std::string* out) {
    if (cp <= 0x7F) {
      out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
      out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
      out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  bool ParseString(std::string* out) {
    if (pos_ >= text_.size() || text_[pos_] != '"') {
      return Fail("expected string");
    }
    ++pos_;
    out->clear();
    while (pos_ < text_.size()) {
      const unsigned char c = static_cast<unsigned char>(text_[pos_]);
      if (c == '"') {
        ++pos_;
        return true;
      }
      if (c < 0x20) {
        return Fail("unescaped control character in string");
      }
      if (c != '\\') {
        out->push_back(static_cast<char>(c));
        ++pos_;
        continue;
      }
      ++pos_;
      if (pos_ >= text_.size()) {
        return Fail("truncated escape");
      }
      const char esc = text_[pos_++];
      switch (esc) {
        case '"':
          out->push_back('"');
          break;
        case '\\':
          out->push_back('\\');
          break;
        case '/':
          out->push_back('/');
          break;
        case 'b':
          out->push_back('\b');
          break;
        case 'f':
          out->push_back('\f');
          break;
        case 'n':
          out->push_back('\n');
          break;
        case 'r':
          out->push_back('\r');
          break;
        case 't':
          out->push_back('\t');
          break;
        case 'u': {
          uint32_t cp = 0;
          if (!ParseHex4(&cp)) {
            return false;
          }
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (pos_ + 2 > text_.size() || text_[pos_] != '\\' ||
                text_[pos_ + 1] != 'u') {
              return Fail("unpaired high surrogate");
            }
            pos_ += 2;
            uint32_t low = 0;
            if (!ParseHex4(&low)) {
              return false;
            }
            if (low < 0xDC00 || low > 0xDFFF) {
              return Fail("invalid low surrogate");
            }
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return Fail("unpaired low surrogate");
          }
          AppendUtf8(cp, out);
          break;
        }
        default:
          return Fail("invalid escape");
      }
    }
    return Fail("unterminated string");
  }

  bool ParseNumber(JsonValue* out) {
    const size_t start = pos_;
    bool negative = false;
    if (pos_ < text_.size() && text_[pos_] == '-') {
      negative = true;
      ++pos_;
    }
    if (pos_ >= text_.size()) {
      return Fail("invalid number");
    }
    if (text_[pos_] == '0') {
      ++pos_;
      if (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        return Fail("leading zero in number");
      }
    } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    } else {
      return Fail("invalid number");
    }
    bool has_fraction_or_exponent = false;
    if (pos_ < text_.size() && text_[pos_] == '.') {
      has_fraction_or_exponent = true;
      ++pos_;
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        return Fail("invalid number fraction");
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      has_fraction_or_exponent = true;
      ++pos_;
      if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        return Fail("invalid number exponent");
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    const std::string token(text_.substr(start, pos_ - start));
    if (!has_fraction_or_exponent) {
      uint64_t magnitude = 0;
      bool overflow = false;
      for (size_t i = negative ? 1 : 0; i < token.size(); ++i) {
        const uint64_t digit = static_cast<uint64_t>(token[i] - '0');
        if (magnitude > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
          overflow = true;
          break;
        }
        magnitude = magnitude * 10u + digit;
      }
      if (!overflow) {
        if (negative) {
          const uint64_t limit =
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1u;
          if (magnitude <= limit) {
            if (magnitude == 0) {
              *out = JsonValue::Int(0);
            } else if (magnitude == limit) {
              *out = JsonValue::Int(std::numeric_limits<int64_t>::min());
            } else {
              *out = JsonValue::Int(-static_cast<int64_t>(magnitude));
            }
            return true;
          }
        } else {
          *out = JsonValue::Uint(magnitude);
          return true;
        }
      }
    }
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(token.c_str(), &end);
    if (end != token.c_str() + token.size() || !std::isfinite(value)) {
      return Fail("number out of range");
    }
    *out = JsonValue::Double(value);
    return true;
  }

  bool ParseArray(JsonValue* out, int depth) {
    ++pos_;  // '['
    JsonValue::Array items;
    SkipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == ']') {
      ++pos_;
      *out = JsonValue::ArrayValue(std::move(items));
      return true;
    }
    while (true) {
      SkipWhitespace();
      JsonValue item;
      if (!ParseValue(&item, depth + 1)) {
        return false;
      }
      items.push_back(std::move(item));
      SkipWhitespace();
      if (pos_ >= text_.size()) {
        return Fail("unterminated array");
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == ']') {
        ++pos_;
        *out = JsonValue::ArrayValue(std::move(items));
        return true;
      }
      return Fail("expected ',' or ']'");
    }
  }

  bool ParseObject(JsonValue* out, int depth) {
    ++pos_;  // '{'
    JsonValue::Object fields;
    SkipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == '}') {
      ++pos_;
      *out = JsonValue::ObjectValue(std::move(fields));
      return true;
    }
    while (true) {
      SkipWhitespace();
      std::string key;
      if (!ParseString(&key)) {
        return false;
      }
      for (const auto& field : fields) {
        if (field.first == key) {
          return Fail("duplicate object key");
        }
      }
      SkipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != ':') {
        return Fail("expected ':'");
      }
      ++pos_;
      SkipWhitespace();
      JsonValue value;
      if (!ParseValue(&value, depth + 1)) {
        return false;
      }
      fields.emplace_back(std::move(key), std::move(value));
      SkipWhitespace();
      if (pos_ >= text_.size()) {
        return Fail("unterminated object");
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        *out = JsonValue::ObjectValue(std::move(fields));
        return true;
      }
      return Fail("expected ',' or '}'");
    }
  }

  std::string_view text_;
  size_t pos_ = 0;
  std::string error_;
};

void AppendEscapedString(const std::string& value, std::string* out) {
  out->push_back('"');
  for (const unsigned char c : value) {
    switch (c) {
      case '"':
        out->append("\\\"");
        break;
      case '\\':
        out->append("\\\\");
        break;
      case '\b':
        out->append("\\b");
        break;
      case '\f':
        out->append("\\f");
        break;
      case '\n':
        out->append("\\n");
        break;
      case '\r':
        out->append("\\r");
        break;
      case '\t':
        out->append("\\t");
        break;
      default:
        if (c < 0x20) {
          static const char kHex[] = "0123456789abcdef";
          out->append("\\u00");
          out->push_back(kHex[(c >> 4) & 0xF]);
          out->push_back(kHex[c & 0xF]);
        } else {
          out->push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out->push_back('"');
}

void AppendValue(const JsonValue& value, std::string* out) {
  switch (value.type()) {
    case JsonValue::Type::kNull:
      out->append("null");
      return;
    case JsonValue::Type::kBool:
      out->append(value.bool_value() ? "true" : "false");
      return;
    case JsonValue::Type::kNumber: {
      if (value.is_integer()) {
        uint64_t u = 0;
        int64_t i = 0;
        if (value.GetUint64(&u)) {
          out->append(std::to_string(u));
        } else if (value.GetInt64(&i)) {
          out->append(std::to_string(i));
        } else {
          out->append("null");
        }
        return;
      }
      const double d = value.double_value();
      if (!std::isfinite(d)) {
        out->append("null");
        return;
      }
      char buffer[64];
      const auto result = std::to_chars(buffer, buffer + sizeof(buffer), d);
      if (result.ec == std::errc()) {
        out->append(buffer, result.ptr);
      } else {
        out->append("null");
      }
      return;
    }
    case JsonValue::Type::kString:
      AppendEscapedString(value.string_value(), out);
      return;
    case JsonValue::Type::kArray: {
      out->push_back('[');
      bool first = true;
      for (const auto& item : value.array_items()) {
        if (!first) {
          out->push_back(',');
        }
        first = false;
        AppendValue(item, out);
      }
      out->push_back(']');
      return;
    }
    case JsonValue::Type::kObject: {
      out->push_back('{');
      bool first = true;
      for (const auto& field : value.object_items()) {
        if (!first) {
          out->push_back(',');
        }
        first = false;
        AppendEscapedString(field.first, out);
        out->push_back(':');
        AppendValue(field.second, out);
      }
      out->push_back('}');
      return;
    }
  }
}

}  // namespace

bool ParseJson(std::string_view text, JsonValue* out, std::string* error) {
  if (!IsValidUtf8(text)) {
    if (error != nullptr) {
      *error = "invalid UTF-8";
    }
    return false;
  }
  Parser parser(text);
  if (!parser.Parse(out)) {
    if (error != nullptr) {
      *error = parser.error();
    }
    return false;
  }
  return true;
}

std::string SerializeJson(const JsonValue& value) {
  std::string out;
  AppendValue(value, &out);
  return out;
}

}  // namespace loom_serve_voice
