// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_SRC_FIXTURE_BACKEND_H_
#define LOOM_SERVE_VOICE_SRC_FIXTURE_BACKEND_H_

#include <cstdint>
#include <string>
#include <vector>

#include "json.h"

namespace loom_serve_voice {

struct StreamGeometry {
  uint32_t sample_rate = 16000;
  uint32_t channels = 1;
  std::string format = "pcm16le";

  uint8_t format_code() const;
  uint32_t bytes_per_frame() const;
};

struct StreamLimits {
  uint64_t max_input_frames = 655360;
  uint64_t input_credit_frames = 8000;
  uint64_t max_unacked_events = 64;
};

enum OutputMask : uint32_t {
  kOutputTranscript = 1u << 0,
  kOutputActivity = 1u << 1,
  kOutputObservation = 1u << 2,
  kOutputAll = kOutputTranscript | kOutputActivity | kOutputObservation,
};

struct FixtureConfig {
  uint64_t quantum_frames = 4000;
  uint64_t segment_frames = 8000;
  uint64_t processing_delay_ms = 0;
  StreamLimits limits;
};

enum class StreamEventKind { kTranscript, kActivity, kObservation };

struct StreamEvent {
  StreamEventKind kind = StreamEventKind::kTranscript;

  // Transcript fields.
  uint64_t segment_id = 0;
  uint64_t revision = 0;  // Positive; increases per segment.
  bool final = false;
  std::string text;
  bool has_frames = false;
  uint64_t begin_frame = 0;
  uint64_t end_frame = 0;

  // Activity fields.
  double speech_probability = 0.0;

  // Observation fields.
  std::string name;
  double value = 0.0;
  uint64_t frame = 0;
  bool has_window = false;
  uint64_t window_begin = 0;
  uint64_t window_end = 0;
  bool has_horizon_ms = false;
  double horizon_ms = 0.0;
};

// Parses optional stream.open options.fixture overrides on top of `defaults`.
// `fixture_options` may be null (defaults apply). Unknown/invalid options fail
// with a human-readable error.
bool ParseFixtureOptions(const JsonValue* fixture_options,
                         const FixtureConfig& defaults, FixtureConfig* out,
                         std::string* error);

// Deterministic streaming recognition/activity/observation fixture. It derives
// synthetic transcript words, activity probabilities, and a turn_complete
// observation from the input audio energy at fixed quanta. It has no learned
// state and never commits turns.
class FixtureStream {
 public:
  FixtureStream(const FixtureConfig& config, uint32_t output_mask);

  const StreamGeometry& geometry() const { return geometry_; }
  const StreamLimits& limits() const { return config_.limits; }
  const FixtureConfig& config() const { return config_; }
  uint32_t output_mask() const { return output_mask_; }
  bool HasOutput(OutputMask flag) const {
    return (output_mask_ & static_cast<uint32_t>(flag)) != 0;
  }

  // Appends mono PCM16 samples. Caller enforces credit and max input limits.
  void Write(const std::vector<int16_t>& samples, uint64_t frame_count);
  void Finish();

  bool eof() const { return eof_; }
  uint64_t buffered_frames() const { return pending_.size(); }
  bool done() const { return eof_ && pending_.empty() && !NeedsEofFinalize(); }

  bool HasPendingStep() const;
  uint64_t NextStepEventCount() const;
  void ProcessStep(uint64_t* consumed_frames, std::vector<StreamEvent>* events);

 private:
  uint64_t NextStepConsumedFrames() const;
  bool NeedsEofFinalize() const;
  bool IsNextStepFinalSegment(uint64_t consumed_frames) const;
  uint64_t StepsPerSegment() const;

  FixtureConfig config_;
  uint32_t output_mask_ = 0;
  StreamGeometry geometry_;
  std::vector<int16_t> pending_;
  bool eof_ = false;
  uint64_t consumed_frames_ = 0;
  uint64_t step_index_ = 0;
  uint64_t segment_id_ = 0;
  uint64_t segment_start_frame_ = 0;
  uint64_t segment_revision_ = 1;
  uint64_t steps_in_segment_ = 0;
  std::vector<std::string> segment_words_;
};

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_SRC_FIXTURE_BACKEND_H_
