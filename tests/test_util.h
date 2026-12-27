// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_TESTS_TEST_UTIL_H_
#define LOOM_SERVE_VOICE_TESTS_TEST_UTIL_H_

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace loom_serve_voice_test {

[[noreturn]] inline void Fail(const char* file, int line,
                              const std::string& message) {
  std::fprintf(stderr, "%s:%d: FAIL: %s\n", file, line, message.c_str());
  std::exit(1);
}

}  // namespace loom_serve_voice_test

#define CHECK(cond)                                           \
  do {                                                        \
    if (!(cond)) {                                            \
      loom_serve_voice_test::Fail(__FILE__, __LINE__, #cond); \
    }                                                         \
  } while (0)

#define CHECK_EQ_U(a, b)                                                     \
  do {                                                                       \
    const uint64_t _check_a = static_cast<uint64_t>(a);                      \
    const uint64_t _check_b = static_cast<uint64_t>(b);                      \
    if (_check_a != _check_b) {                                              \
      loom_serve_voice_test::Fail(                                           \
          __FILE__, __LINE__,                                                \
          std::string(#a) + " (" + std::to_string(_check_a) + ") != " + #b + \
              " (" + std::to_string(_check_b) + ")");                        \
    }                                                                        \
  } while (0)

#define CHECK_EQ_I(a, b)                                                     \
  do {                                                                       \
    const int64_t _check_a = static_cast<int64_t>(a);                        \
    const int64_t _check_b = static_cast<int64_t>(b);                        \
    if (_check_a != _check_b) {                                              \
      loom_serve_voice_test::Fail(                                           \
          __FILE__, __LINE__,                                                \
          std::string(#a) + " (" + std::to_string(_check_a) + ") != " + #b + \
              " (" + std::to_string(_check_b) + ")");                        \
    }                                                                        \
  } while (0)

#define CHECK_EQ_STR(a, b)                                                     \
  do {                                                                         \
    const std::string _check_a = (a);                                          \
    const std::string _check_b = (b);                                          \
    if (_check_a != _check_b) {                                                \
      loom_serve_voice_test::Fail(__FILE__, __LINE__,                          \
                                  std::string(#a) + " = '" + _check_a +        \
                                      "' != " + #b + " = '" + _check_b + "'"); \
    }                                                                          \
  } while (0)

#define CHECK_NEAR(a, b, tol)                                                \
  do {                                                                       \
    const double _check_a = static_cast<double>(a);                          \
    const double _check_b = static_cast<double>(b);                          \
    if (std::fabs(_check_a - _check_b) > (tol)) {                            \
      loom_serve_voice_test::Fail(                                           \
          __FILE__, __LINE__,                                                \
          std::string(#a) + " (" + std::to_string(_check_a) + ") != " + #b + \
              " (" + std::to_string(_check_b) + ")");                        \
    }                                                                        \
  } while (0)

#endif  // LOOM_SERVE_VOICE_TESTS_TEST_UTIL_H_
