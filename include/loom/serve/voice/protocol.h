// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_PROTOCOL_H_
#define LOOM_SERVE_VOICE_PROTOCOL_H_

#include <cstdint>

namespace loom_serve_voice {

// Candidate wire protocol name (kept in sync with docs/protocol.md).
inline constexpr const char* kWireProtocol = "loom.stream.v1";

// WebSocket endpoint path on the reference server.
inline constexpr const char* kWsEndpointPath = "/v1/stream";

// Binary audio frame envelope: 16-byte little-endian header + PCM payload.
inline constexpr uint64_t kAudioHeaderBytes = 16;
inline constexpr uint8_t kAudioFrameVersion = 1;
inline constexpr uint8_t kAudioKindInput = 1;
inline constexpr uint8_t kAudioFormatPcm16Le = 1;
inline constexpr uint8_t kAudioFormatF32Le = 2;
inline constexpr uint8_t kAudioFormatOpusReserved = 3;

// Fixture limit defaults (overridable in stream.open options.fixture).
inline constexpr uint64_t kDefaultMaxInputFrames = 655360;
inline constexpr uint64_t kDefaultInputCreditFrames = 8000;
inline constexpr uint64_t kDefaultMaxUnackedEvents = 64;
inline constexpr uint64_t kDefaultQuantumFrames = 4000;
inline constexpr uint64_t kDefaultSegmentFrames = 8000;
inline constexpr uint64_t kMinMaxUnackedEvents = 4;

// Stable error codes carried by terminal `error` messages.
namespace error_code {
inline constexpr const char* kInvalidMessage = "invalid_message";
inline constexpr const char* kStreamAlreadyOpen = "stream_already_open";
inline constexpr const char* kNotOpened = "not_opened";
inline constexpr const char* kModelNotFound = "model_not_found";
inline constexpr const char* kUnsupportedOutput = "unsupported_output";
inline constexpr const char* kUnsupportedGeometry = "unsupported_geometry";
inline constexpr const char* kSequenceError = "sequence_error";
inline constexpr const char* kFlowControlViolation = "flow_control_violation";
inline constexpr const char* kInputLimit = "input_limit";
inline constexpr const char* kSourceError = "source_error";
inline constexpr const char* kCancelled = "cancelled";
inline constexpr const char* kInternalError = "internal_error";
}  // namespace error_code

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_PROTOCOL_H_
