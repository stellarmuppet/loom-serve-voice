// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_VERSION_H_
#define LOOM_SERVE_VOICE_VERSION_H_

namespace loom_serve_voice {

// Candidate streaming-recognition wire protocol revision. Keep this in sync
// with docs/protocol.md until upstream loom-serve owns the profile.
inline constexpr const char* kProtocolVersion = "loom.stream.v1";

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_VERSION_H_
