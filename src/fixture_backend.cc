// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "fixture_backend.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "loom/serve/voice/protocol.h"

namespace loom_serve_voice {

uint8_t StreamGeometry::format_code() const {
  if (format == "pcm16le") {
    return kAudioFormatPcm16Le;
  }
  if (format == "f32le") {
    return kAudioFormatF32Le;
  }
  return 0;
}

uint32_t StreamGeometry::bytes_per_frame() const {
  const uint32_t bytes_per_sample =
      format == "pcm16le" ? 2u : (format == "f32le" ? 4u : 0u);
  return channels * bytes_per_sample;
}

namespace {

const char* const kWords[] = {
    "alpha", "bravo",  "charlie", "delta", "echo", "foxtrot",  "golf",  "hotel",
    "india", "juliet", "kilo",    "lima",  "mike", "november", "oscar", "papa",
};
constexpr size_t kWordCount = sizeof(kWords) / sizeof(kWords[0]);

bool ReadOptionUint(const JsonValue& value, const std::string& name,
                    uint64_t* out, std::string* error) {
  if (!value.is_number() || !value.GetUint64(out)) {
    if (error != nullptr) {
      *error = "options.fixture." + name + " must be a non-negative integer";
    }
    return false;
  }
  return true;
}

bool CheckMin(const std::string& name, uint64_t value, uint64_t min_value,
              std::string* error) {
  if (value < min_value) {
    if (error != nullptr) {
      *error = "options.fixture." + name +
               " must be >= " + std::to_string(min_value);
    }
    return false;
  }
  return true;
}

bool CheckMax(const std::string& name, uint64_t value, uint64_t max_value,
              std::string* error) {
  if (value > max_value) {
    if (error != nullptr) {
      *error = "options.fixture." + name +
               " must be <= " + std::to_string(max_value);
    }
    return false;
  }
  return true;
}

}  // namespace

bool ParseFixtureOptions(const JsonValue* fixture_options,
                         const FixtureConfig& defaults, FixtureConfig* out,
                         std::string* error) {
  FixtureConfig config = defaults;
  if (fixture_options != nullptr) {
    if (!fixture_options->is_object()) {
      if (error != nullptr) {
        *error = "options.fixture must be an object";
      }
      return false;
    }
    for (const auto& field : fixture_options->object_items()) {
      const std::string& key = field.first;
      const JsonValue& value = field.second;
      if (key == "quantum_frames") {
        if (!ReadOptionUint(value, key, &config.quantum_frames, error)) {
          return false;
        }
      } else if (key == "segment_frames") {
        if (!ReadOptionUint(value, key, &config.segment_frames, error)) {
          return false;
        }
      } else if (key == "processing_delay_ms") {
        if (!ReadOptionUint(value, key, &config.processing_delay_ms, error)) {
          return false;
        }
      } else if (key == "max_input_frames") {
        if (!ReadOptionUint(value, key, &config.limits.max_input_frames,
                            error)) {
          return false;
        }
      } else if (key == "input_credit_frames") {
        if (!ReadOptionUint(value, key, &config.limits.input_credit_frames,
                            error)) {
          return false;
        }
      } else if (key == "max_unacked_events") {
        if (!ReadOptionUint(value, key, &config.limits.max_unacked_events,
                            error)) {
          return false;
        }
      } else {
        if (error != nullptr) {
          *error = "unknown options.fixture field '" + key + "'";
        }
        return false;
      }
    }
  }
  if (!CheckMin("quantum_frames", config.quantum_frames, 1, error) ||
      !CheckMax("quantum_frames", config.quantum_frames, 1000000, error) ||
      !CheckMin("segment_frames", config.segment_frames, config.quantum_frames,
                error) ||
      !CheckMax("segment_frames", config.segment_frames, 10000000, error) ||
      !CheckMax("processing_delay_ms", config.processing_delay_ms, 1000,
                error) ||
      !CheckMin("max_input_frames", config.limits.max_input_frames, 1, error) ||
      !CheckMax("max_input_frames", config.limits.max_input_frames, 100000000,
                error) ||
      !CheckMin("input_credit_frames", config.limits.input_credit_frames, 1,
                error) ||
      !CheckMax("input_credit_frames", config.limits.input_credit_frames,
                100000000, error) ||
      !CheckMin("max_unacked_events", config.limits.max_unacked_events,
                kMinMaxUnackedEvents, error) ||
      !CheckMax("max_unacked_events", config.limits.max_unacked_events, 100000,
                error)) {
    return false;
  }
  if (config.limits.input_credit_frames < config.quantum_frames) {
    if (error != nullptr) {
      *error = "options.fixture.input_credit_frames must be >= quantum_frames";
    }
    return false;
  }
  if (config.limits.max_input_frames < config.limits.input_credit_frames) {
    if (error != nullptr) {
      *error =
          "options.fixture.max_input_frames must be >= input_credit_frames";
    }
    return false;
  }
  *out = config;
  return true;
}

FixtureStream::FixtureStream(const FixtureConfig& config, uint32_t output_mask)
    : config_(config), output_mask_(output_mask) {
  geometry_.sample_rate = 16000;
  geometry_.channels = 1;
  geometry_.format = "pcm16le";
}

void FixtureStream::Write(const std::vector<int16_t>& samples,
                          uint64_t frame_count) {
  pending_.insert(pending_.end(), samples.begin(),
                  samples.begin() + static_cast<size_t>(frame_count));
}

void FixtureStream::Finish() { eof_ = true; }

uint64_t FixtureStream::StepsPerSegment() const {
  return (config_.segment_frames + config_.quantum_frames - 1) /
         config_.quantum_frames;
}

uint64_t FixtureStream::NextStepConsumedFrames() const {
  if (pending_.size() >= config_.quantum_frames) {
    return config_.quantum_frames;
  }
  if (eof_ && !pending_.empty()) {
    return pending_.size();
  }
  return 0;
}

bool FixtureStream::NeedsEofFinalize() const {
  return eof_ && pending_.empty() && HasOutput(kOutputTranscript) &&
         steps_in_segment_ > 0;
}

bool FixtureStream::IsNextStepFinalSegment(uint64_t consumed_frames) const {
  if (consumed_frames == 0) {
    return false;
  }
  if (steps_in_segment_ + 1 >= StepsPerSegment()) {
    return true;
  }
  return eof_ && pending_.size() == consumed_frames;
}

bool FixtureStream::HasPendingStep() const {
  return NextStepConsumedFrames() != 0 || NeedsEofFinalize();
}

uint64_t FixtureStream::NextStepEventCount() const {
  const uint64_t consumed = NextStepConsumedFrames();
  if (consumed == 0) {
    return NeedsEofFinalize() ? 1u : 0u;
  }
  uint64_t count = 0;
  if (HasOutput(kOutputTranscript)) {
    count += 1;
    if (IsNextStepFinalSegment(consumed)) {
      count += 1;
    }
  }
  if (HasOutput(kOutputActivity)) {
    count += 1;
  }
  if (HasOutput(kOutputObservation)) {
    count += 1;
  }
  return count;
}

void FixtureStream::ProcessStep(uint64_t* consumed_frames,
                                std::vector<StreamEvent>* events) {
  const uint64_t consumed = NextStepConsumedFrames();
  if (consumed == 0) {
    if (NeedsEofFinalize()) {
      std::string text;
      for (size_t i = 0; i < segment_words_.size(); ++i) {
        if (i != 0) {
          text.push_back(' ');
        }
        text.append(segment_words_[i]);
      }
      StreamEvent final_event;
      final_event.kind = StreamEventKind::kTranscript;
      final_event.segment_id = segment_id_;
      final_event.revision = segment_revision_++;
      final_event.final = true;
      final_event.text = text;
      final_event.has_frames = true;
      final_event.begin_frame = segment_start_frame_;
      final_event.end_frame = consumed_frames_;
      events->push_back(std::move(final_event));
      ++segment_id_;
      segment_start_frame_ = consumed_frames_;
      segment_revision_ = 1;
      segment_words_.clear();
      steps_in_segment_ = 0;
    }
    if (consumed_frames != nullptr) {
      *consumed_frames = 0;
    }
    return;
  }
  const uint64_t step_begin = consumed_frames_;
  const uint64_t step_end = step_begin + consumed;
  const bool final_segment = IsNextStepFinalSegment(consumed);

  uint64_t sum_abs = 0;
  for (uint64_t i = 0; i < consumed; ++i) {
    const int32_t sample = pending_[static_cast<size_t>(i)];
    sum_abs += static_cast<uint64_t>(sample < 0 ? -sample : sample);
  }
  const double mean_abs =
      static_cast<double>(sum_abs) / (static_cast<double>(consumed) * 32768.0);
  const double clamped_mean = std::min(1.0, std::max(0.0, mean_abs));
  const double speech_probability = std::min(1.0, clamped_mean * 4.0);

  if (HasOutput(kOutputTranscript)) {
    segment_words_.push_back(kWords[step_index_ % kWordCount]);
    std::string text;
    for (size_t i = 0; i < segment_words_.size(); ++i) {
      if (i != 0) {
        text.push_back(' ');
      }
      text.append(segment_words_[i]);
    }
    StreamEvent revision;
    revision.kind = StreamEventKind::kTranscript;
    revision.segment_id = segment_id_;
    revision.revision = segment_revision_++;
    revision.final = false;
    revision.text = text;
    revision.has_frames = true;
    revision.begin_frame = segment_start_frame_;
    revision.end_frame = step_end;
    events->push_back(std::move(revision));
    if (final_segment) {
      StreamEvent final_event;
      final_event.kind = StreamEventKind::kTranscript;
      final_event.segment_id = segment_id_;
      final_event.revision = segment_revision_++;
      final_event.final = true;
      final_event.text = text;
      final_event.has_frames = true;
      final_event.begin_frame = segment_start_frame_;
      final_event.end_frame = step_end;
      events->push_back(std::move(final_event));
    }
  }

  if (HasOutput(kOutputActivity)) {
    StreamEvent activity;
    activity.kind = StreamEventKind::kActivity;
    activity.begin_frame = step_begin;
    activity.end_frame = step_end;
    activity.speech_probability = speech_probability;
    events->push_back(std::move(activity));
  }

  if (HasOutput(kOutputObservation)) {
    StreamEvent observation;
    observation.kind = StreamEventKind::kObservation;
    observation.name = "turn_complete";
    observation.value = clamped_mean;
    observation.frame = step_end;
    observation.has_window = true;
    observation.window_begin = step_begin;
    observation.window_end = step_end;
    events->push_back(std::move(observation));
  }

  pending_.erase(pending_.begin(),
                 pending_.begin() + static_cast<ptrdiff_t>(consumed));
  consumed_frames_ = step_end;
  ++step_index_;

  if (HasOutput(kOutputTranscript) && final_segment) {
    ++segment_id_;
    segment_start_frame_ = step_end;
    segment_revision_ = 1;
    segment_words_.clear();
    steps_in_segment_ = 0;
  } else if (HasOutput(kOutputTranscript)) {
    ++steps_in_segment_;
  }

  if (consumed_frames != nullptr) {
    *consumed_frames = consumed;
  }
}

}  // namespace loom_serve_voice
