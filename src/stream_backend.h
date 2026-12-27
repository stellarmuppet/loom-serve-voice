// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_SRC_STREAM_BACKEND_H_
#define LOOM_SERVE_VOICE_SRC_STREAM_BACKEND_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fixture_backend.h"
#include "json.h"

namespace loom_serve_voice {

// One advance of a backend: newly consumed input frames (returned as wire
// input credit), source-ordered events ready for publication, or a fatal
// source error.
struct BackendOutput {
  uint64_t consumed_frames = 0;
  std::vector<StreamEvent> events;
  bool fatal = false;
  std::string error;
};

// Transport-neutral per-stream backend used by StreamSession. The fixture and
// the Moonshine/Loom native-stream adapter share this surface so wire protocol
// accounting and invariants remain identical across models.
class StreamBackend {
 public:
  virtual ~StreamBackend() = default;

  virtual const StreamGeometry& geometry() const = 0;
  virtual const StreamLimits& limits() const = 0;
  // Bitmask of OutputMask values supported by this model.
  virtual uint32_t supported_outputs() const = 0;

  // Accepted wire PCM16 frames (already validated/counted by the session).
  virtual void Write(const std::vector<int16_t>& samples,
                     uint64_t frame_count) = 0;
  virtual void Finish() = 0;

  // Advances backend work until it produces events/consumed-frame credit,
  // reaches completion, or cannot progress without more input/credit.
  // At most `max_events` events are appended to output->events.
  virtual bool Advance(uint64_t max_events, BackendOutput* output) = 0;
  virtual bool done() const = 0;
  virtual void Cancel() {}

  // Optional backend-specific statistics fields (native timing breakdown).
  virtual void AugmentStatistics(
      std::vector<std::pair<std::string, JsonValue>>* stats) {}
};

struct MoonshineStreamRequest {
  std::string language;
  std::string prompt;
  uint32_t output_mask = kOutputTranscript;
};

// Abstract interface for an initialized Moonshine/Loom recognition host.
// Implemented by MoonshineService; kept abstract so the protocol shell and
// fixture tests do not link the Loom runtime.
class MoonshineHost {
 public:
  virtual ~MoonshineHost() = default;
  virtual bool AcceptsModel(std::string_view model) const = 0;
  // Bitmask of OutputMask values supported by the named model.
  virtual uint32_t SupportedOutputs(const std::string& model) const = 0;
  // Returns nullptr on failure with `error` set; `retryable` reports bounded
  // admission pressure (all resident source slots busy).
  virtual std::unique_ptr<StreamBackend> OpenStream(
      const std::string& model, const MoonshineStreamRequest& request,
      bool* retryable, std::string* error) = 0;
};

inline void SetStatField(std::vector<std::pair<std::string, JsonValue>>* fields,
                         const std::string& key, JsonValue value) {
  for (auto& field : *fields) {
    if (field.first == key) {
      field.second = std::move(value);
      return;
    }
  }
  fields->emplace_back(key, std::move(value));
}

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_SRC_STREAM_BACKEND_H_
