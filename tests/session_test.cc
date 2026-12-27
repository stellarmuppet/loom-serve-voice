// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "src/session.h"

#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "loom/serve/voice/protocol.h"
#include "src/json.h"
#include "test_util.h"

namespace {

using loom_serve_voice::FixtureConfig;
using loom_serve_voice::JsonValue;
using loom_serve_voice::ParseJson;
using loom_serve_voice::SerializeJson;
using loom_serve_voice::SessionCallbacks;
using loom_serve_voice::StreamSession;

JsonValue MakeObject(
    std::initializer_list<std::pair<std::string, JsonValue>> fields) {
  JsonValue::Object object;
  for (const auto& field : fields) {
    object.push_back(field);
  }
  return JsonValue::ObjectValue(std::move(object));
}

JsonValue ParseText(const std::string& text) {
  JsonValue value;
  std::string error;
  if (!ParseJson(text, &value, &error)) {
    loom_serve_voice_test::Fail(__FILE__, __LINE__,
                                "ParseJson failed: " + error + " for " + text);
  }
  return value;
}

const JsonValue& Field(const JsonValue& value, const std::string& key) {
  const JsonValue* field = value.Find(key);
  if (field == nullptr) {
    loom_serve_voice_test::Fail(
        __FILE__, __LINE__,
        "missing field '" + key + "' in " + SerializeJson(value));
  }
  return *field;
}

std::string TypeOf(const JsonValue& value) {
  return Field(value, "type").string_value();
}

std::string StringField(const JsonValue& value, const std::string& key) {
  return Field(value, key).string_value();
}

uint64_t UintField(const JsonValue& value, const std::string& key) {
  uint64_t out = 0;
  if (!Field(value, key).GetUint64(&out)) {
    loom_serve_voice_test::Fail(__FILE__, __LINE__,
                                "field '" + key + "' is not uint");
  }
  return out;
}

bool BoolField(const JsonValue& value, const std::string& key) {
  return Field(value, key).bool_value();
}

double DoubleField(const JsonValue& value, const std::string& key) {
  return Field(value, key).double_value();
}

class MemoryTransport : public SessionCallbacks {
 public:
  bool SendText(const std::string& message) override {
    if (!send_ok) {
      return false;
    }
    sent.push_back(message);
    return true;
  }
  void RequestClose() override { ++close_requests; }
  bool send_ok = true;
  std::vector<std::string> sent;
  int close_requests = 0;
};

class FakeMoonshineBackend : public loom_serve_voice::StreamBackend {
 public:
  FakeMoonshineBackend() {
    geometry_.sample_rate = 16000;
    geometry_.channels = 1;
    geometry_.format = "pcm16le";
    limits_.max_input_frames = 1000;
    limits_.input_credit_frames = 100;
    limits_.max_unacked_events = 8;
  }
  const loom_serve_voice::StreamGeometry& geometry() const override {
    return geometry_;
  }
  const loom_serve_voice::StreamLimits& limits() const override {
    return limits_;
  }
  uint32_t supported_outputs() const override {
    return loom_serve_voice::kOutputTranscript;
  }
  void Write(const std::vector<int16_t>&, uint64_t frame_count) override {
    buffered_ += frame_count;
    if (!emitted_ && buffered_ >= 100) {
      loom_serve_voice::StreamEvent event;
      event.kind = loom_serve_voice::StreamEventKind::kTranscript;
      event.segment_id = 0;
      event.revision = 1;
      event.final = true;
      event.text = "hello";
      event.has_frames = true;
      event.begin_frame = 0;
      event.end_frame = buffered_;
      queued_.push_back(event);
      consumed_ += buffered_;
      buffered_ = 0;
      emitted_ = true;
    }
  }
  void Finish() override { finished_ = true; }
  bool Advance(uint64_t max_events,
               loom_serve_voice::BackendOutput* output) override {
    if (!queued_.empty() && max_events > 0) {
      output->events.push_back(queued_.front());
      queued_.erase(queued_.begin());
      output->consumed_frames += consumed_;
      consumed_ = 0;
      return true;
    }
    if (finished_ && queued_.empty()) {
      done_ = true;
    }
    return false;
  }
  bool done() const override { return done_; }
  void AugmentStatistics(
      std::vector<std::pair<std::string, JsonValue>>* stats) override {
    loom_serve_voice::SetStatField(stats, "fake_backend_field",
                                   JsonValue::Uint(42));
  }

 private:
  loom_serve_voice::StreamGeometry geometry_;
  loom_serve_voice::StreamLimits limits_;
  std::vector<loom_serve_voice::StreamEvent> queued_;
  uint64_t buffered_ = 0;
  uint64_t consumed_ = 0;
  bool emitted_ = false;
  bool finished_ = false;
  bool done_ = false;
};

class FakeMoonshineHost : public loom_serve_voice::MoonshineHost {
 public:
  bool AcceptsModel(std::string_view model) const override {
    return model == "moonshine";
  }
  uint32_t SupportedOutputs(const std::string&) const override {
    return loom_serve_voice::kOutputTranscript;
  }
  std::unique_ptr<loom_serve_voice::StreamBackend> OpenStream(
      const std::string&,
      const loom_serve_voice::MoonshineStreamRequest& request, bool* retryable,
      std::string* error) override {
    ++open_calls;
    last_request = request;
    if (busy) {
      *retryable = true;
      *error = "all slots busy";
      return nullptr;
    }
    if (fail) {
      *retryable = false;
      *error = "backend open failed";
      return nullptr;
    }
    return std::make_unique<FakeMoonshineBackend>();
  }
  bool busy = false;
  bool fail = false;
  int open_calls = 0;
  loom_serve_voice::MoonshineStreamRequest last_request;
};

class Harness {
 public:
  explicit Harness(loom_serve_voice::MoonshineHost* host = nullptr)
      : session(&transport, "s-test", FixtureConfig{}, host) {}

  void Send(const JsonValue& message) {
    session.HandleText(SerializeJson(message));
  }
  void SendRawText(const std::string& text) { session.HandleText(text); }
  void SendBinary(const std::string& frame) { session.HandleBinary(frame); }

  std::vector<JsonValue> Read() {
    std::vector<JsonValue> messages;
    for (; cursor < transport.sent.size(); ++cursor) {
      messages.push_back(ParseText(transport.sent[cursor]));
    }
    return messages;
  }
  JsonValue ReadOne() {
    std::vector<JsonValue> messages = Read();
    CHECK_EQ_U(messages.size(), 1);
    return messages[0];
  }
  JsonValue ReadLast() {
    std::vector<JsonValue> messages = Read();
    CHECK(!messages.empty());
    return messages.back();
  }

  MemoryTransport transport;
  StreamSession session;
  size_t cursor = 0;
};

JsonValue MakeOpen(const std::string& request_id,
                   const JsonValue* fixture_options,
                   const std::vector<std::string>& outputs,
                   bool include_outputs = true,
                   const std::string& model = "fixture",
                   uint64_t sample_rate = 16000, uint64_t channels = 1,
                   const std::string& format = "pcm16le",
                   bool include_request_id = true) {
  JsonValue::Object fields;
  fields.emplace_back("type", JsonValue::String("stream.open"));
  if (include_request_id) {
    fields.emplace_back("request_id", JsonValue::String(request_id));
  }
  fields.emplace_back("model", JsonValue::String(model));
  if (include_outputs) {
    JsonValue::Array output_array;
    for (const auto& output : outputs) {
      output_array.push_back(JsonValue::String(output));
    }
    fields.emplace_back("outputs",
                        JsonValue::ArrayValue(std::move(output_array)));
  }
  JsonValue::Object input;
  input.emplace_back("sample_rate", JsonValue::Uint(sample_rate));
  input.emplace_back("channels", JsonValue::Uint(channels));
  input.emplace_back("format", JsonValue::String(format));
  fields.emplace_back("input", JsonValue::ObjectValue(std::move(input)));
  if (fixture_options != nullptr) {
    JsonValue::Object options;
    options.emplace_back("fixture", *fixture_options);
    fields.emplace_back("options", JsonValue::ObjectValue(std::move(options)));
  }
  return JsonValue::ObjectValue(std::move(fields));
}

JsonValue MakeAck(uint64_t up_to_seq) {
  return MakeObject({
      {"type", JsonValue::String("events.ack")},
      {"up_to_seq", JsonValue::Uint(up_to_seq)},
  });
}

std::string BinaryFrame(uint64_t start_frame, uint64_t frames, int16_t sample,
                        uint8_t version = 1, uint8_t kind = 1,
                        uint8_t format = 1, uint8_t channels = 1,
                        uint32_t sample_rate = 16000) {
  std::string frame(loom_serve_voice::kAudioHeaderBytes, '\0');
  frame[0] = static_cast<char>(version);
  frame[1] = static_cast<char>(kind);
  frame[2] = static_cast<char>(format);
  frame[3] = static_cast<char>(channels);
  for (int i = 0; i < 4; ++i) {
    frame[4 + i] = static_cast<char>((sample_rate >> (8 * i)) & 0xFF);
  }
  for (int i = 0; i < 8; ++i) {
    frame[8 + i] = static_cast<char>((start_frame >> (8 * i)) & 0xFF);
  }
  const uint16_t raw = static_cast<uint16_t>(sample);
  frame.reserve(frame.size() + static_cast<size_t>(frames * channels * 2));
  for (uint64_t i = 0; i < frames * channels; ++i) {
    frame.push_back(static_cast<char>(raw & 0xFF));
    frame.push_back(static_cast<char>((raw >> 8) & 0xFF));
  }
  return frame;
}

JsonValue SmallOptions(uint64_t quantum = 4000, uint64_t segment = 8000,
                       uint64_t credit = 4000, uint64_t max_input = 16000,
                       uint64_t max_unacked = 8) {
  return MakeObject({
      {"quantum_frames", JsonValue::Uint(quantum)},
      {"segment_frames", JsonValue::Uint(segment)},
      {"input_credit_frames", JsonValue::Uint(credit)},
      {"max_input_frames", JsonValue::Uint(max_input)},
      {"max_unacked_events", JsonValue::Uint(max_unacked)},
  });
}

JsonValue OpenAndRead(Harness* harness, const JsonValue& options) {
  harness->Send(
      MakeOpen("r-test", &options, {"transcript", "activity", "observation"}));
  std::vector<JsonValue> messages = harness->Read();
  CHECK_EQ_U(messages.size(), 2);
  CHECK_EQ_STR(TypeOf(messages[0]), "opened");
  CHECK_EQ_STR(TypeOf(messages[1]), "input.credit");
  return messages[0];
}

void ExpectError(const JsonValue& message, const std::string& code,
                 bool expect_request_id, bool expect_stream_id,
                 bool expect_retryable = false) {
  CHECK_EQ_STR(TypeOf(message), "error");
  CHECK_EQ_STR(StringField(message, "code"), code);
  CHECK_EQ_I(BoolField(message, "retryable"), expect_retryable);
  CHECK(message.Find("request_id") != nullptr || !expect_request_id);
  CHECK(message.Find("stream_id") != nullptr || !expect_stream_id);
}

void OpenErrorCase(const JsonValue& open, const std::string& code,
                   bool expect_request_id, bool expect_stream_id) {
  Harness harness;
  harness.Send(open);
  ExpectError(harness.ReadOne(), code, expect_request_id, expect_stream_id);
  CHECK(harness.session.terminal());
  CHECK_EQ_I(harness.transport.close_requests, 1);
}

void TestHappyPathAndStats() {
  Harness harness;
  harness.Send(
      MakeOpen("r-happy", nullptr, {"transcript", "activity", "observation"}));
  std::vector<JsonValue> messages = harness.Read();
  CHECK_EQ_U(messages.size(), 2);
  const JsonValue& opened = messages[0];
  CHECK_EQ_STR(TypeOf(opened), "opened");
  CHECK_EQ_STR(StringField(opened, "protocol"), "loom.stream.v1");
  CHECK_EQ_STR(StringField(opened, "stream_id"), "s-test");
  CHECK_EQ_STR(StringField(opened, "request_id"), "r-happy");
  CHECK_EQ_STR(StringField(opened, "model"), "fixture");
  CHECK_EQ_U(Field(opened, "outputs").array_items().size(), 3);
  CHECK_EQ_STR(Field(opened, "outputs").array_items()[0].string_value(),
               "transcript");
  const JsonValue& geometry = Field(opened, "stream_geometry");
  CHECK_EQ_U(UintField(geometry, "sample_rate"), 16000);
  CHECK_EQ_U(UintField(geometry, "channels"), 1);
  CHECK_EQ_STR(StringField(geometry, "format"), "pcm16le");
  const JsonValue& limits = Field(opened, "limits");
  CHECK_EQ_U(UintField(limits, "max_input_frames"), 655360);
  CHECK_EQ_U(UintField(limits, "input_credit_frames"), 8000);
  CHECK_EQ_U(UintField(limits, "max_unacked_events"), 64);
  CHECK_EQ_STR(TypeOf(messages[1]), "input.credit");
  CHECK_EQ_U(UintField(messages[1], "frames"), 8000);

  harness.SendBinary(BinaryFrame(0, 4000, 0));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 4);
  CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
  CHECK_EQ_U(UintField(messages[0], "seq"), 1);
  CHECK_EQ_U(UintField(messages[0], "segment_id"), 0);
  CHECK_EQ_U(UintField(messages[0], "revision"), 1);
  CHECK(!BoolField(messages[0], "final"));
  CHECK_EQ_STR(StringField(messages[0], "text"), "alpha");
  CHECK_EQ_U(UintField(messages[0], "begin_frame"), 0);
  CHECK_EQ_U(UintField(messages[0], "end_frame"), 4000);
  CHECK_EQ_STR(TypeOf(messages[1]), "activity");
  CHECK_EQ_U(UintField(messages[1], "seq"), 2);
  CHECK_EQ_U(UintField(messages[1], "begin_frame"), 0);
  CHECK_EQ_U(UintField(messages[1], "end_frame"), 4000);
  CHECK_NEAR(DoubleField(messages[1], "speech_probability"), 0.0, 1e-12);
  CHECK_EQ_STR(TypeOf(messages[2]), "observation");
  CHECK_EQ_U(UintField(messages[2], "seq"), 3);
  CHECK_EQ_STR(StringField(messages[2], "name"), "turn_complete");
  CHECK_NEAR(DoubleField(messages[2], "value"), 0.0, 1e-12);
  CHECK_EQ_U(UintField(messages[2], "frame"), 4000);
  const JsonValue& window = Field(messages[2], "window");
  CHECK_EQ_U(UintField(window, "begin_frame"), 0);
  CHECK_EQ_U(UintField(window, "end_frame"), 4000);
  CHECK_EQ_STR(TypeOf(messages[3]), "input.credit");
  CHECK_EQ_U(UintField(messages[3], "frames"), 4000);

  harness.Send(MakeAck(3));
  CHECK(harness.Read().empty());

  harness.SendBinary(BinaryFrame(4000, 4000, 4096));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 5);
  CHECK_EQ_U(UintField(messages[0], "seq"), 4);
  CHECK_EQ_U(UintField(messages[0], "revision"), 2);
  CHECK(!BoolField(messages[0], "final"));
  CHECK_EQ_STR(StringField(messages[0], "text"), "alpha bravo");
  CHECK_EQ_U(UintField(messages[1], "seq"), 5);
  CHECK_EQ_U(UintField(messages[1], "revision"), 3);
  CHECK(BoolField(messages[1], "final"));
  CHECK_EQ_STR(StringField(messages[1], "text"), "alpha bravo");
  CHECK_EQ_STR(TypeOf(messages[2]), "activity");
  CHECK_EQ_U(UintField(messages[2], "seq"), 6);
  CHECK_NEAR(DoubleField(messages[2], "speech_probability"), 0.5, 1e-12);
  CHECK_EQ_STR(TypeOf(messages[3]), "observation");
  CHECK_EQ_U(UintField(messages[3], "seq"), 7);
  CHECK_NEAR(DoubleField(messages[3], "value"), 0.125, 1e-12);
  CHECK_EQ_STR(TypeOf(messages[4]), "input.credit");
  CHECK_EQ_U(UintField(messages[4], "frames"), 4000);

  harness.Send(MakeAck(7));
  CHECK(harness.Read().empty());

  harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 1);
  const JsonValue& completed = messages[0];
  CHECK_EQ_STR(TypeOf(completed), "completed");
  CHECK_EQ_STR(StringField(completed, "stream_id"), "s-test");
  CHECK_EQ_U(UintField(completed, "input_frames"), 8000);
  CHECK_EQ_STR(StringField(completed, "transcript"), "alpha bravo");
  const JsonValue& stats = Field(completed, "statistics");
  CHECK_EQ_U(UintField(stats, "sample_rate"), 16000);
  CHECK_EQ_U(UintField(stats, "channels"), 1);
  CHECK_EQ_U(UintField(stats, "input_frames"), 8000);
  CHECK_EQ_U(UintField(stats, "event_count"), 7);
  CHECK_EQ_U(UintField(stats, "transcript_event_count"), 3);
  CHECK_EQ_U(UintField(stats, "activity_event_count"), 2);
  CHECK_EQ_U(UintField(stats, "observation_event_count"), 2);
  CHECK_EQ_U(UintField(stats, "transcript_segment_count"), 1);
  CHECK_EQ_U(UintField(stats, "transcript_bytes"), 11);
  CHECK(BoolField(stats, "has_first_transcript"));
  CHECK(DoubleField(stats, "first_transcript_ms") >= 0.0);
  CHECK(BoolField(stats, "has_recognition_complete"));
  CHECK(DoubleField(stats, "recognition_complete_ms") >= 0.0);
  CHECK(DoubleField(stats, "service_ms") >= 0.0);
  CHECK(DoubleField(stats, "stream_complete_ms") >= 0.0);
  CHECK(DoubleField(stats, "output_wait_ms") >= 0.0);
  CHECK(DoubleField(stats, "input_wait_ms") >= 0.0);
  CHECK_EQ_U(UintField(stats, "batch_count"), 2);
  CHECK_EQ_U(UintField(stats, "batch_size_sum"), 2);
  CHECK_EQ_U(UintField(stats, "batch_size_min"), 1);
  CHECK_EQ_U(UintField(stats, "batch_size_max"), 1);
  CHECK(harness.session.terminal());
  CHECK_EQ_I(harness.transport.close_requests, 1);

  harness.Send(MakeAck(7));
  harness.SendBinary(BinaryFrame(8000, 1, 0));
  CHECK(harness.Read().empty());
}

void TestMultipleSegmentsTranscriptOnly() {
  Harness harness;
  JsonValue options = SmallOptions(4000, 4000, 4000, 20000, 8);
  harness.Send(MakeOpen("r-multi", &options, {"transcript"}));
  std::vector<JsonValue> messages = harness.Read();
  CHECK_EQ_U(messages.size(), 2);
  CHECK_EQ_U(Field(messages[0], "outputs").array_items().size(), 1);

  harness.SendBinary(BinaryFrame(0, 4000, 0));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 3);
  CHECK_EQ_U(UintField(messages[0], "seq"), 1);
  CHECK_EQ_U(UintField(messages[0], "segment_id"), 0);
  CHECK_EQ_U(UintField(messages[0], "revision"), 1);
  CHECK(!BoolField(messages[0], "final"));
  CHECK_EQ_STR(StringField(messages[0], "text"), "alpha");
  CHECK_EQ_U(UintField(messages[1], "seq"), 2);
  CHECK_EQ_U(UintField(messages[1], "segment_id"), 0);
  CHECK_EQ_U(UintField(messages[1], "revision"), 2);
  CHECK(BoolField(messages[1], "final"));
  CHECK_EQ_STR(StringField(messages[1], "text"), "alpha");
  CHECK_EQ_STR(TypeOf(messages[2]), "input.credit");

  harness.Send(MakeAck(2));
  CHECK(harness.Read().empty());
  harness.SendBinary(BinaryFrame(4000, 4000, 0));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 3);
  CHECK_EQ_U(UintField(messages[0], "seq"), 3);
  CHECK_EQ_U(UintField(messages[0], "segment_id"), 1);
  CHECK_EQ_U(UintField(messages[0], "revision"), 1);
  CHECK_EQ_STR(StringField(messages[0], "text"), "bravo");
  CHECK_EQ_U(UintField(messages[1], "seq"), 4);
  CHECK_EQ_U(UintField(messages[1], "segment_id"), 1);
  CHECK_EQ_U(UintField(messages[1], "revision"), 2);
  CHECK(BoolField(messages[1], "final"));
  CHECK_EQ_STR(StringField(messages[1], "text"), "bravo");

  harness.Send(MakeAck(4));
  harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 1);
  CHECK_EQ_STR(TypeOf(messages[0]), "completed");
  CHECK_EQ_STR(StringField(messages[0], "transcript"), "alpha\nbravo");
  const JsonValue& stats = Field(messages[0], "statistics");
  CHECK_EQ_U(UintField(stats, "event_count"), 4);
  CHECK_EQ_U(UintField(stats, "transcript_event_count"), 4);
  CHECK_EQ_U(UintField(stats, "activity_event_count"), 0);
  CHECK_EQ_U(UintField(stats, "observation_event_count"), 0);
  CHECK_EQ_U(UintField(stats, "transcript_segment_count"), 2);
  CHECK_EQ_U(UintField(stats, "transcript_bytes"), 11);
}

void TestFlowControlStallAndResume() {
  Harness harness;
  JsonValue options = SmallOptions(4000, 8000, 4000, 16000, 4);
  harness.Send(
      MakeOpen("r-flow", &options, {"transcript", "activity", "observation"}));
  std::vector<JsonValue> messages = harness.Read();
  CHECK_EQ_U(messages.size(), 2);
  CHECK_EQ_U(UintField(Field(messages[0], "limits"), "max_unacked_events"), 4);

  harness.SendBinary(BinaryFrame(0, 4000, 0));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 4);
  CHECK_EQ_U(UintField(messages[0], "seq"), 1);
  CHECK_EQ_U(UintField(messages[2], "seq"), 3);
  CHECK_EQ_STR(TypeOf(messages[3]), "input.credit");
  CHECK_EQ_U(UintField(messages[3], "frames"), 4000);

  // Four events for the final segment step do not fit in the remaining
  // unacked-event window (3 unacked + 4 > 4), so the server stalls and grants
  // no more input credit.
  harness.SendBinary(BinaryFrame(4000, 4000, 0));
  CHECK(harness.Read().empty());
  const size_t sent_before_ack = harness.transport.sent.size();
  CHECK_EQ_U(sent_before_ack, 6);

  harness.Send(MakeAck(3));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 5);
  CHECK_EQ_U(UintField(messages[0], "seq"), 4);
  CHECK_EQ_U(UintField(messages[1], "seq"), 5);
  CHECK_EQ_U(UintField(messages[0], "revision"), 2);
  CHECK(!BoolField(messages[0], "final"));
  CHECK_EQ_U(UintField(messages[1], "revision"), 3);
  CHECK(BoolField(messages[1], "final"));
  CHECK_EQ_STR(TypeOf(messages[2]), "activity");
  CHECK_EQ_U(UintField(messages[2], "seq"), 6);
  CHECK_EQ_STR(TypeOf(messages[3]), "observation");
  CHECK_EQ_U(UintField(messages[3], "seq"), 7);
  CHECK_EQ_STR(TypeOf(messages[4]), "input.credit");
  CHECK_EQ_U(UintField(messages[4], "frames"), 4000);

  // EOF waits for all published events to be acknowledged.
  harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
  CHECK(harness.Read().empty());
  harness.Send(MakeAck(7));
  messages = harness.Read();
  CHECK_EQ_U(messages.size(), 1);
  CHECK_EQ_STR(TypeOf(messages[0]), "completed");
  CHECK_EQ_STR(StringField(messages[0], "transcript"), "alpha bravo");
  const JsonValue& stats = Field(messages[0], "statistics");
  CHECK(DoubleField(stats, "output_wait_ms") >= 0.0);
  CHECK(harness.session.terminal());
}

void TestFlowControlViolationAndInputLimit() {
  {
    Harness harness;
    JsonValue options = SmallOptions(4000, 8000, 4000, 16000, 8);
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 4000, 0));
    harness.Read();
    harness.SendBinary(BinaryFrame(4000, 4001, 0));
    ExpectError(harness.ReadOne(), "flow_control_violation", true, true);
    CHECK(harness.session.terminal());
    CHECK_EQ_I(harness.transport.close_requests, 1);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions(4000, 8000, 4000, 8000, 8);
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 4000, 0));
    harness.Read();
    harness.SendBinary(BinaryFrame(4000, 4000, 0));
    harness.Read();
    harness.SendBinary(BinaryFrame(8000, 1, 0));
    ExpectError(harness.ReadOne(), "input_limit", true, true);
    CHECK(harness.session.terminal());
  }
}

void TestOpenErrors() {
  {
    Harness harness;
    harness.SendRawText("{");
    ExpectError(harness.ReadOne(), "invalid_message", false, false);
    CHECK(harness.session.terminal());
  }
  {
    Harness harness;
    harness.SendRawText("[]");
    ExpectError(harness.ReadOne(), "invalid_message", false, false);
  }
  {
    Harness harness;
    harness.SendRawText("{}");
    ExpectError(harness.ReadOne(), "invalid_message", false, false);
  }
  {
    Harness harness;
    harness.Send(MakeAck(0));
    ExpectError(harness.ReadOne(), "not_opened", false, false);
  }
  {
    Harness harness;
    harness.SendBinary(BinaryFrame(0, 1, 0));
    ExpectError(harness.ReadOne(), "not_opened", false, false);
  }
  {
    Harness harness;
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    ExpectError(harness.ReadOne(), "not_opened", false, false);
  }
  {
    Harness harness;
    harness.Send(MakeObject({{"type", JsonValue::String("cancel")}}));
    ExpectError(harness.ReadOne(), "not_opened", false, false);
  }
  {
    Harness harness;
    harness.Send(MakeObject({{"type", JsonValue::String("nope")}}));
    ExpectError(harness.ReadOne(), "invalid_message", false, false);
  }
  {
    Harness harness;
    harness.Send(MakeObject({{"type", JsonValue::String("💥")}}));
    ExpectError(harness.ReadOne(), "invalid_message", false, false);
  }
  OpenErrorCase(MakeOpen("", nullptr, {"transcript"}, true, "fixture", 16000, 1,
                         "pcm16le", false),
                "invalid_message", false, false);
  OpenErrorCase(MakeOpen("r-bad-model", nullptr, {"transcript"}, true, "nope"),
                "model_not_found", true, false);
  OpenErrorCase(MakeOpen("r-bad-output", nullptr, {"caption"}),
                "unsupported_output", true, false);
  OpenErrorCase(MakeOpen("r-empty-output", nullptr, {}), "unsupported_output",
                true, false);
  OpenErrorCase(MakeOpen("r-dup-output", nullptr, {"transcript", "transcript"}),
                "invalid_message", true, false);
  OpenErrorCase(
      MakeOpen("r-bad-rate", nullptr, {"transcript"}, true, "fixture", 24000),
      "unsupported_geometry", true, false);
  OpenErrorCase(MakeOpen("r-bad-format", nullptr, {"transcript"}, true,
                         "fixture", 16000, 1, "f32le"),
                "unsupported_geometry", true, false);
  OpenErrorCase(MakeOpen("r-bad-channels", nullptr, {"transcript"}, true,
                         "fixture", 16000, 2),
                "unsupported_geometry", true, false);
  {
    JsonValue bad_options = MakeObject({{"bogus", JsonValue::Uint(1)}});
    OpenErrorCase(MakeOpen("r-bad-opt", &bad_options, {"transcript"}),
                  "invalid_message", true, false);
  }
  {
    JsonValue bad_options = MakeObject({
        {"max_unacked_events", JsonValue::Uint(3)},
    });
    OpenErrorCase(MakeOpen("r-bad-unacked", &bad_options, {"transcript"}),
                  "invalid_message", true, false);
  }
  {
    JsonValue bad_options = MakeObject({
        {"quantum_frames", JsonValue::Uint(500)},
        {"segment_frames", JsonValue::Uint(400)},
    });
    OpenErrorCase(MakeOpen("r-bad-seg", &bad_options, {"transcript"}),
                  "invalid_message", true, false);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeOpen("r-second", &options, {"transcript"}));
    ExpectError(harness.ReadOne(), "stream_already_open", true, true);
    CHECK(harness.session.terminal());
  }
  {
    Harness harness;
    harness.Send(MakeObject({
        {"type", JsonValue::String("ping")},
        {"ts", JsonValue::Uint(123)},
    }));
    JsonValue pong = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(pong), "pong");
    CHECK_EQ_U(UintField(pong, "ts"), 123);
    CHECK(!harness.session.terminal());
  }
}

void TestMalformedBinaryAndAck() {
  auto expect_binary_error = [](const std::string& frame,
                                const std::string& code) {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.SendBinary(frame);
    ExpectError(harness.ReadOne(), code, true, true);
    CHECK(harness.session.terminal());
    CHECK_EQ_I(harness.transport.close_requests, 1);
  };
  expect_binary_error("short", "invalid_message");
  expect_binary_error(BinaryFrame(0, 1, 0, 2), "invalid_message");
  expect_binary_error(BinaryFrame(0, 1, 0, 1, 2), "invalid_message");
  expect_binary_error(BinaryFrame(0, 1, 0, 1, 1, 2), "unsupported_geometry");
  expect_binary_error(BinaryFrame(0, 1, 0, 1, 1, 1, 2), "unsupported_geometry");
  {
    std::string frame(16, '\0');
    frame[0] = 1;
    frame[1] = 1;
    frame[2] = 1;
    frame[3] = 1;
    frame[4] = 0x80;
    frame[5] = 0x3E;
    frame[8] = 0;
    frame.push_back('x');
    expect_binary_error(frame, "invalid_message");
  }
  expect_binary_error(BinaryFrame(0, 0, 0), "invalid_message");
  expect_binary_error(BinaryFrame(5, 1, 0), "sequence_error");
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 4000, 0));
    harness.Read();
    harness.SendBinary(BinaryFrame(4001, 1, 0));
    ExpectError(harness.ReadOne(), "sequence_error", true, true);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeAck(1));
    ExpectError(harness.ReadOne(), "sequence_error", true, true);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeObject({
        {"type", JsonValue::String("events.ack")},
        {"up_to_seq", JsonValue::String("0")},
    }));
    ExpectError(harness.ReadOne(), "invalid_message", true, true);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeObject({
        {"type", JsonValue::String("events.ack")},
    }));
    ExpectError(harness.ReadOne(), "invalid_message", true, true);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions(4000, 8000, 4000, 16000, 4);
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 4000, 0));
    harness.Read();
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    std::vector<JsonValue> messages = harness.Read();
    CHECK_EQ_U(messages.size(), 1);
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK(BoolField(messages[0], "final"));
    CHECK_EQ_U(UintField(messages[0], "seq"), 4);
    harness.SendBinary(BinaryFrame(4000, 1, 0));
    ExpectError(harness.ReadOne(), "sequence_error", true, true);
  }
}

void TestEofZeroInputRepeatedEofAndPartialFlush() {
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    JsonValue completed = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "transcript"), "");
    CHECK_EQ_U(UintField(completed, "input_frames"), 0);
    const JsonValue& stats = Field(completed, "statistics");
    CHECK_EQ_U(UintField(stats, "event_count"), 0);
    CHECK_EQ_U(UintField(stats, "transcript_segment_count"), 0);
    CHECK_EQ_U(UintField(stats, "transcript_bytes"), 0);
    CHECK(!BoolField(stats, "has_first_transcript"));
    CHECK(BoolField(stats, "has_recognition_complete"));
    CHECK_EQ_U(UintField(stats, "batch_count"), 0);
    CHECK_EQ_U(UintField(stats, "batch_size_min"), 0);
    CHECK_EQ_U(UintField(stats, "batch_size_max"), 0);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions(1000, 2000, 1000, 4000, 8);
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 600, 4096));
    CHECK(harness.Read().empty());
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    std::vector<JsonValue> messages = harness.Read();
    CHECK_EQ_U(messages.size(), 4);
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK_EQ_STR(StringField(messages[0], "text"), "alpha");
    CHECK_EQ_U(UintField(messages[0], "begin_frame"), 0);
    CHECK_EQ_U(UintField(messages[0], "end_frame"), 600);
    CHECK_EQ_STR(TypeOf(messages[1]), "transcript");
    CHECK(BoolField(messages[1], "final"));
    CHECK_EQ_STR(TypeOf(messages[2]), "activity");
    CHECK_NEAR(DoubleField(messages[2], "speech_probability"), 0.5, 1e-12);
    CHECK_EQ_U(UintField(messages[2], "begin_frame"), 0);
    CHECK_EQ_U(UintField(messages[2], "end_frame"), 600);
    CHECK_EQ_STR(TypeOf(messages[3]), "observation");
    CHECK_NEAR(DoubleField(messages[3], "value"), 0.125, 1e-12);
    CHECK_EQ_U(UintField(messages[3], "frame"), 600);

    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    CHECK(harness.Read().empty());
    harness.Send(MakeAck(4));
    JsonValue completed = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "transcript"), "alpha");
    CHECK_EQ_U(UintField(completed, "input_frames"), 600);
    const JsonValue& stats = Field(completed, "statistics");
    CHECK_EQ_U(UintField(stats, "event_count"), 4);
    CHECK_EQ_U(UintField(stats, "transcript_event_count"), 2);
    CHECK_EQ_U(UintField(stats, "activity_event_count"), 1);
    CHECK_EQ_U(UintField(stats, "observation_event_count"), 1);
    CHECK_EQ_U(UintField(stats, "transcript_segment_count"), 1);
    CHECK_EQ_U(UintField(stats, "transcript_bytes"), 5);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions(1000, 2000, 1000, 4000, 8);
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 1000, 0));
    std::vector<JsonValue> messages = harness.Read();
    CHECK_EQ_U(messages.size(), 4);
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK(!BoolField(messages[0], "final"));
    CHECK_EQ_STR(TypeOf(messages[3]), "input.credit");
    harness.Send(MakeAck(3));
    CHECK(harness.Read().empty());
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    messages = harness.Read();
    CHECK_EQ_U(messages.size(), 1);
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK_EQ_U(UintField(messages[0], "seq"), 4);
    CHECK(BoolField(messages[0], "final"));
    CHECK_EQ_STR(StringField(messages[0], "text"), "alpha");
    harness.Send(MakeAck(4));
    JsonValue completed = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "transcript"), "alpha");
    const JsonValue& stats = Field(completed, "statistics");
    CHECK_EQ_U(UintField(stats, "event_count"), 4);
    CHECK_EQ_U(UintField(stats, "transcript_event_count"), 2);
    CHECK_EQ_U(UintField(stats, "activity_event_count"), 1);
    CHECK_EQ_U(UintField(stats, "observation_event_count"), 1);
  }
}

void TestCancelDisconnectAndPing() {
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.SendBinary(BinaryFrame(0, 4000, 0));
    harness.Read();
    harness.Send(MakeObject({
        {"type", JsonValue::String("cancel")},
        {"reason", JsonValue::String("user pressed stop")},
    }));
    JsonValue cancelled = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(cancelled), "cancelled");
    CHECK_EQ_STR(StringField(cancelled, "stream_id"), "s-test");
    CHECK(harness.session.terminal());
    CHECK_EQ_I(harness.transport.close_requests, 1);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeObject({
        {"type", JsonValue::String("cancel")},
        {"reason", JsonValue::Uint(1)},
    }));
    ExpectError(harness.ReadOne(), "invalid_message", true, true);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    const size_t sent_before = harness.transport.sent.size();
    harness.session.OnDisconnect();
    CHECK(harness.session.terminal());
    CHECK_EQ_U(harness.transport.sent.size(), sent_before);
    CHECK_EQ_I(harness.transport.close_requests, 0);
    harness.Send(MakeAck(1));
    harness.SendBinary(BinaryFrame(0, 1, 0));
    CHECK_EQ_U(harness.transport.sent.size(), sent_before);
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    OpenAndRead(&harness, options);
    harness.Send(MakeObject({
        {"type", JsonValue::String("ping")},
        {"ts", JsonValue::String("p-1")},
    }));
    JsonValue pong = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(pong), "pong");
    CHECK_EQ_STR(StringField(pong, "ts"), "p-1");
    CHECK(!harness.session.terminal());
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    CHECK_EQ_STR(TypeOf(harness.ReadOne()), "completed");
  }
  {
    MemoryTransport transport;
    transport.send_ok = false;
    StreamSession session(&transport, "s-fail", FixtureConfig{});
    session.HandleText(
        SerializeJson(MakeOpen("r-fail", nullptr, {"transcript"})));
    CHECK(session.terminal());
  }
}

void TestMoonshineModelDispatchThroughSession() {
  {
    FakeMoonshineHost host;
    Harness harness(&host);
    harness.Send(MakeOpen("r-moonshine", nullptr, {}, false, "moonshine"));
    std::vector<JsonValue> messages = harness.Read();
    CHECK_EQ_U(messages.size(), 2);
    CHECK_EQ_STR(TypeOf(messages[0]), "opened");
    CHECK_EQ_STR(StringField(messages[0], "model"), "moonshine");
    const JsonValue& outputs = Field(messages[0], "outputs");
    CHECK_EQ_U(outputs.array_items().size(), 1);
    CHECK_EQ_STR(outputs.array_items()[0].string_value(), "transcript");
    CHECK_EQ_U(UintField(Field(messages[0], "limits"), "max_input_frames"),
               1000);
    CHECK_EQ_U(UintField(Field(messages[0], "limits"), "input_credit_frames"),
               100);
    CHECK_EQ_U(host.open_calls, 1);
    CHECK_EQ_U(host.last_request.output_mask,
               loom_serve_voice::kOutputTranscript);
    CHECK(host.last_request.language.empty());
    CHECK(host.last_request.prompt.empty());

    harness.SendBinary(BinaryFrame(0, 100, 0));
    messages = harness.Read();
    CHECK_EQ_U(messages.size(), 2);
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK_EQ_STR(StringField(messages[0], "text"), "hello");
    CHECK(BoolField(messages[0], "final"));
    CHECK_EQ_STR(TypeOf(messages[1]), "input.credit");
    CHECK_EQ_U(UintField(messages[1], "frames"), 100);
    harness.Send(MakeAck(1));
    harness.Send(MakeObject({{"type", JsonValue::String("input.eof")}}));
    JsonValue completed = harness.ReadOne();
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "transcript"), "hello");
    CHECK_EQ_U(UintField(Field(completed, "statistics"), "fake_backend_field"),
               42);
  }
  {
    FakeMoonshineHost host;
    Harness harness(&host);
    JsonValue options = MakeObject({{"bogus", JsonValue::Uint(1)}});
    harness.Send(MakeOpen("r-mo-bad-opt", &options, {}, true, "moonshine"));
    ExpectError(harness.ReadOne(), "invalid_message", true, false);
  }
  {
    FakeMoonshineHost host;
    Harness harness(&host);
    harness.Send(
        MakeOpen("r-mo-activity", nullptr, {"activity"}, true, "moonshine"));
    ExpectError(harness.ReadOne(), "unsupported_output", true, false);
    CHECK_EQ_U(host.open_calls, 0);
  }
  {
    FakeMoonshineHost host;
    host.busy = true;
    Harness harness(&host);
    harness.Send(
        MakeOpen("r-mo-busy", nullptr, {"transcript"}, true, "moonshine"));
    JsonValue error = harness.ReadOne();
    ExpectError(error, "source_error", true, false, /*expect_retryable=*/true);
    CHECK_EQ_STR(StringField(error, "message"), "all slots busy");
  }
  {
    FakeMoonshineHost host;
    Harness harness(&host);
    harness.Send(MakeOpen("r-mo-bad-geometry", nullptr, {"transcript"}, true,
                          "moonshine", 24000));
    ExpectError(harness.ReadOne(), "unsupported_geometry", true, false);
    CHECK_EQ_U(host.open_calls, 1);
  }
  {
    FakeMoonshineHost host;
    Harness harness(&host);
    harness.Send(MakeOpen("r-unknown", nullptr, {}, true, "fixture-other"));
    ExpectError(harness.ReadOne(), "model_not_found", true, false);
  }
}

void TestOutputSelectionAndOmittedOutputs() {
  {
    Harness harness;
    harness.Send(MakeOpen("r-omitted", nullptr, {}, false));
    std::vector<JsonValue> messages = harness.Read();
    CHECK_EQ_U(messages.size(), 2);
    const JsonValue& outputs = Field(messages[0], "outputs");
    CHECK_EQ_U(outputs.array_items().size(), 3);
    CHECK_EQ_STR(outputs.array_items()[0].string_value(), "transcript");
    CHECK_EQ_STR(outputs.array_items()[1].string_value(), "activity");
    CHECK_EQ_STR(outputs.array_items()[2].string_value(), "observation");
  }
  {
    Harness harness;
    JsonValue options = SmallOptions();
    harness.Send(
        MakeOpen("r-canonical", &options, {"observation", "transcript"}));
    std::vector<JsonValue> messages = harness.Read();
    CHECK_EQ_U(messages.size(), 2);
    const JsonValue& outputs = Field(messages[0], "outputs");
    CHECK_EQ_U(outputs.array_items().size(), 2);
    CHECK_EQ_STR(outputs.array_items()[0].string_value(), "transcript");
    CHECK_EQ_STR(outputs.array_items()[1].string_value(), "observation");
    harness.SendBinary(BinaryFrame(0, 4000, 0));
    messages = harness.Read();
    CHECK_EQ_U(messages.size(), 3);
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK_EQ_STR(TypeOf(messages[1]), "observation");
    CHECK_EQ_STR(TypeOf(messages[2]), "input.credit");
  }
}

}  // namespace

int main() {
  TestHappyPathAndStats();
  TestMultipleSegmentsTranscriptOnly();
  TestFlowControlStallAndResume();
  TestFlowControlViolationAndInputLimit();
  TestOpenErrors();
  TestMalformedBinaryAndAck();
  TestEofZeroInputRepeatedEofAndPartialFlush();
  TestCancelDisconnectAndPing();
  TestOutputSelectionAndOmittedOutputs();
  TestMoonshineModelDispatchThroughSession();
  return 0;
}
