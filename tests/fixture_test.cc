// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "src/fixture_backend.h"
#include "test_util.h"

namespace {

using loom_serve_voice::FixtureConfig;
using loom_serve_voice::FixtureStream;
using loom_serve_voice::JsonValue;
using loom_serve_voice::kOutputActivity;
using loom_serve_voice::kOutputAll;
using loom_serve_voice::kOutputObservation;
using loom_serve_voice::kOutputTranscript;
using loom_serve_voice::ParseFixtureOptions;
using loom_serve_voice::StreamEvent;
using loom_serve_voice::StreamEventKind;

JsonValue MakeObject(
    std::initializer_list<std::pair<std::string, JsonValue>> fields) {
  JsonValue::Object object;
  for (const auto& field : fields) {
    object.push_back(field);
  }
  return JsonValue::ObjectValue(std::move(object));
}

FixtureConfig SmallConfig() {
  FixtureConfig config;
  config.quantum_frames = 4;
  config.segment_frames = 8;
  config.limits.max_input_frames = 1000;
  config.limits.input_credit_frames = 8;
  config.limits.max_unacked_events = 64;
  return config;
}

std::vector<int16_t> Samples(uint64_t count, int16_t value) {
  return std::vector<int16_t>(static_cast<size_t>(count), value);
}

void TestOptions() {
  FixtureConfig defaults;
  FixtureConfig out;
  std::string error;
  CHECK(ParseFixtureOptions(nullptr, defaults, &out, &error));
  CHECK_EQ_U(out.quantum_frames, defaults.quantum_frames);
  CHECK_EQ_U(out.segment_frames, defaults.segment_frames);
  CHECK_EQ_U(out.limits.input_credit_frames,
             defaults.limits.input_credit_frames);
  CHECK_EQ_U(out.limits.max_unacked_events, defaults.limits.max_unacked_events);

  JsonValue options = MakeObject({
      {"quantum_frames", JsonValue::Uint(1000)},
      {"segment_frames", JsonValue::Uint(2000)},
      {"input_credit_frames", JsonValue::Uint(2000)},
      {"max_input_frames", JsonValue::Uint(8000)},
      {"max_unacked_events", JsonValue::Uint(8)},
      {"processing_delay_ms", JsonValue::Uint(2)},
  });
  CHECK(ParseFixtureOptions(&options, defaults, &out, &error));
  CHECK_EQ_U(out.quantum_frames, 1000);
  CHECK_EQ_U(out.segment_frames, 2000);
  CHECK_EQ_U(out.limits.input_credit_frames, 2000);
  CHECK_EQ_U(out.limits.max_input_frames, 8000);
  CHECK_EQ_U(out.limits.max_unacked_events, 8);
  CHECK_EQ_U(out.processing_delay_ms, 2);

  auto expect_error = [&](const JsonValue& bad) {
    FixtureConfig result;
    std::string err;
    CHECK(!ParseFixtureOptions(&bad, defaults, &result, &err));
    CHECK(!err.empty());
  };
  expect_error(MakeObject({{"unknown", JsonValue::Uint(1)}}));
  expect_error(MakeObject({{"quantum_frames", JsonValue::Double(1.5)}}));
  expect_error(MakeObject({{"quantum_frames", JsonValue::Uint(0)}}));
  expect_error(MakeObject({
      {"quantum_frames", JsonValue::Uint(2000)},
      {"segment_frames", JsonValue::Uint(1000)},
  }));
  expect_error(MakeObject({
      {"quantum_frames", JsonValue::Uint(2000)},
      {"input_credit_frames", JsonValue::Uint(1000)},
  }));
  expect_error(MakeObject({
      {"max_input_frames", JsonValue::Uint(1000)},
      {"input_credit_frames", JsonValue::Uint(2000)},
  }));
  expect_error(MakeObject({{"max_unacked_events", JsonValue::Uint(3)}}));
  expect_error(MakeObject({{"processing_delay_ms", JsonValue::Uint(1001)}}));
  expect_error(JsonValue::Uint(1));
}

void TestFullOutputSteps() {
  FixtureConfig config = SmallConfig();
  FixtureStream stream(config, kOutputAll);
  CHECK_EQ_U(stream.geometry().sample_rate, 16000);
  CHECK_EQ_U(stream.geometry().channels, 1);
  CHECK_EQ_STR(stream.geometry().format, "pcm16le");
  CHECK(!stream.HasPendingStep());

  stream.Write(Samples(4, 0), 4);
  CHECK(stream.HasPendingStep());
  CHECK_EQ_U(stream.NextStepEventCount(), 3);
  uint64_t consumed = 0;
  std::vector<StreamEvent> events;
  stream.ProcessStep(&consumed, &events);
  CHECK_EQ_U(consumed, 4);
  CHECK_EQ_U(events.size(), 3);
  CHECK(events[0].kind == StreamEventKind::kTranscript);
  CHECK_EQ_U(events[0].segment_id, 0);
  CHECK_EQ_U(events[0].revision, 1);
  CHECK(!events[0].final);
  CHECK_EQ_STR(events[0].text, "alpha");
  CHECK(events[0].has_frames);
  CHECK_EQ_U(events[0].begin_frame, 0);
  CHECK_EQ_U(events[0].end_frame, 4);
  CHECK(events[1].kind == StreamEventKind::kActivity);
  CHECK_EQ_U(events[1].begin_frame, 0);
  CHECK_EQ_U(events[1].end_frame, 4);
  CHECK_NEAR(events[1].speech_probability, 0.0, 1e-12);
  CHECK(events[2].kind == StreamEventKind::kObservation);
  CHECK_EQ_STR(events[2].name, "turn_complete");
  CHECK_NEAR(events[2].value, 0.0, 1e-12);
  CHECK_EQ_U(events[2].frame, 4);
  CHECK(events[2].has_window);
  CHECK_EQ_U(events[2].window_begin, 0);
  CHECK_EQ_U(events[2].window_end, 4);

  stream.Write(Samples(4, 16384), 4);
  CHECK_EQ_U(stream.NextStepEventCount(), 4);
  events.clear();
  stream.ProcessStep(&consumed, &events);
  CHECK_EQ_U(consumed, 4);
  CHECK_EQ_U(events.size(), 4);
  CHECK(events[0].kind == StreamEventKind::kTranscript);
  CHECK_EQ_U(events[0].revision, 2);
  CHECK(!events[0].final);
  CHECK_EQ_STR(events[0].text, "alpha bravo");
  CHECK_EQ_U(events[0].begin_frame, 0);
  CHECK_EQ_U(events[0].end_frame, 8);
  CHECK(events[1].kind == StreamEventKind::kTranscript);
  CHECK_EQ_U(events[1].revision, 3);
  CHECK(events[1].final);
  CHECK_EQ_STR(events[1].text, "alpha bravo");
  CHECK(events[2].kind == StreamEventKind::kActivity);
  CHECK_EQ_U(events[2].begin_frame, 4);
  CHECK_EQ_U(events[2].end_frame, 8);
  CHECK_NEAR(events[2].speech_probability, 1.0, 1e-12);
  CHECK(events[3].kind == StreamEventKind::kObservation);
  CHECK_NEAR(events[3].value, 0.5, 1e-12);
  CHECK_EQ_U(events[3].frame, 8);
  CHECK(stream.buffered_frames() == 0);
  CHECK(!stream.done());
  stream.Finish();
  CHECK(stream.done());
  CHECK(!stream.HasPendingStep());
}

void TestEofPartialFlush() {
  FixtureConfig config = SmallConfig();
  FixtureStream stream(config, kOutputAll);
  stream.Write(Samples(6, 4096), 6);
  stream.Finish();
  CHECK(!stream.done());
  CHECK_EQ_U(stream.NextStepEventCount(), 3);
  uint64_t consumed = 0;
  std::vector<StreamEvent> events;
  stream.ProcessStep(&consumed, &events);
  CHECK_EQ_U(consumed, 4);
  CHECK_EQ_U(events.size(), 3);
  CHECK_NEAR(events[1].speech_probability, 0.5, 1e-12);
  CHECK_NEAR(events[2].value, 0.125, 1e-12);

  CHECK(stream.HasPendingStep());
  CHECK_EQ_U(stream.NextStepEventCount(), 4);
  events.clear();
  stream.ProcessStep(&consumed, &events);
  CHECK_EQ_U(consumed, 2);
  CHECK_EQ_U(events.size(), 4);
  CHECK(events[0].kind == StreamEventKind::kTranscript);
  CHECK_EQ_U(events[0].revision, 2);
  CHECK(!events[0].final);
  CHECK_EQ_STR(events[0].text, "alpha bravo");
  CHECK_EQ_U(events[0].begin_frame, 0);
  CHECK_EQ_U(events[0].end_frame, 6);
  CHECK(events[1].final);
  CHECK_EQ_U(events[1].revision, 3);
  CHECK_EQ_U(events[2].begin_frame, 4);
  CHECK_EQ_U(events[2].end_frame, 6);
  CHECK_EQ_U(events[3].frame, 6);
  CHECK_EQ_U(events[3].window_begin, 4);
  CHECK_EQ_U(events[3].window_end, 6);
  CHECK(stream.done());
  CHECK(!stream.HasPendingStep());
}

void TestMultipleSegmentsAndOutputMasks() {
  FixtureConfig config = SmallConfig();
  config.segment_frames = 4;
  {
    FixtureStream stream(config, kOutputTranscript);
    std::vector<StreamEvent> events;
    const char* words[] = {"alpha", "bravo", "charlie"};
    for (int segment = 0; segment < 3; ++segment) {
      stream.Write(Samples(4, 0), 4);
      CHECK_EQ_U(stream.NextStepEventCount(), 2);
      uint64_t consumed = 0;
      events.clear();
      stream.ProcessStep(&consumed, &events);
      CHECK_EQ_U(consumed, 4);
      CHECK_EQ_U(events.size(), 2);
      CHECK_EQ_U(events[0].segment_id, segment);
      CHECK_EQ_U(events[0].revision, 1);
      CHECK(!events[0].final);
      CHECK_EQ_STR(events[0].text, words[segment]);
      CHECK_EQ_U(events[1].segment_id, segment);
      CHECK_EQ_U(events[1].revision, 2);
      CHECK(events[1].final);
      CHECK_EQ_STR(events[1].text, words[segment]);
    }
  }
  {
    FixtureStream stream(config, kOutputObservation);
    stream.Write(Samples(4, 0), 4);
    CHECK_EQ_U(stream.NextStepEventCount(), 1);
    uint64_t consumed = 0;
    std::vector<StreamEvent> events;
    stream.ProcessStep(&consumed, &events);
    CHECK_EQ_U(events.size(), 1);
    CHECK(events[0].kind == StreamEventKind::kObservation);
  }
  {
    FixtureStream stream(config, kOutputActivity);
    stream.Write(Samples(4, 0), 4);
    CHECK_EQ_U(stream.NextStepEventCount(), 1);
    uint64_t consumed = 0;
    std::vector<StreamEvent> events;
    stream.ProcessStep(&consumed, &events);
    CHECK_EQ_U(events.size(), 1);
    CHECK(events[0].kind == StreamEventKind::kActivity);
  }
}

void TestEofFinalizesOpenSegmentAtQuantumBoundary() {
  FixtureConfig config = SmallConfig();
  FixtureStream stream(config, kOutputAll);
  stream.Write(Samples(4, 0), 4);
  uint64_t consumed = 0;
  std::vector<StreamEvent> events;
  stream.ProcessStep(&consumed, &events);
  CHECK_EQ_U(consumed, 4);
  CHECK_EQ_U(events.size(), 3);
  CHECK(!events[0].final);
  CHECK(!stream.done());
  stream.Finish();
  CHECK(!stream.done());
  CHECK(stream.HasPendingStep());
  CHECK_EQ_U(stream.NextStepEventCount(), 1);
  events.clear();
  stream.ProcessStep(&consumed, &events);
  CHECK_EQ_U(consumed, 0);
  CHECK_EQ_U(events.size(), 1);
  CHECK(events[0].kind == StreamEventKind::kTranscript);
  CHECK_EQ_U(events[0].segment_id, 0);
  CHECK_EQ_U(events[0].revision, 2);
  CHECK(events[0].final);
  CHECK_EQ_STR(events[0].text, "alpha");
  CHECK_EQ_U(events[0].begin_frame, 0);
  CHECK_EQ_U(events[0].end_frame, 4);
  CHECK(stream.done());
  CHECK(!stream.HasPendingStep());
}

}  // namespace

int main() {
  TestOptions();
  TestFullOutputSteps();
  TestEofPartialFlush();
  TestMultipleSegmentsAndOutputMasks();
  TestEofFinalizesOpenSegmentAtQuantumBoundary();
  return 0;
}
