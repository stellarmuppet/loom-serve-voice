// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/serve/voice/version.h"

#include <cstring>

int main() {
  return std::strcmp(loom_serve_voice::kProtocolVersion, "loom.stream.v1") == 0
             ? 0
             : 1;
}
