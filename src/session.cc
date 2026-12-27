// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "session.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "loom/serve/voice/protocol.h"

namespace loom_serve_voice {

namespace {

constexpr size_t kMaxTextMessageBytes = 1u << 20;
constexpr size_t kMaxRequestIdBytes = 256;
constexpr size_t kMaxModelNameBytes = 128;
constexpr size_t kMaxContextStringBytes = 4096;

uint32_t ReadU32Le(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadU64Le(const uint8_t* p) {
  uint64_t value = 0;
  for (int i = 7; i >= 0; --i) {
    value = (value << 8) | static_cast<uint64_t>(p[i]);
  }
  return value;
}

bool GetRequiredUint(const JsonValue& object, std::string_view key,
                     uint64_t* out) {
  const JsonValue* field = object.Find(key);
  return field != nullptr && field->is_number() && field->GetUint64(out);
}

// Adapter presenting the deterministic fixture stream through StreamBackend.
class FixtureStreamBackend : public StreamBackend {
 public:
  FixtureStreamBackend(const FixtureConfig& config, uint32_t output_mask)
      : stream_(config, output_mask) {}

  const StreamGeometry& geometry() const override { return stream_.geometry(); }
  const StreamLimits& limits() const override { return stream_.limits(); }
  uint32_t supported_outputs() const override { return kOutputAll; }

  void Write(const std::vector<int16_t>& samples,
             uint64_t frame_count) override {
    stream_.Write(samples, frame_count);
  }
  void Finish() override { stream_.Finish(); }

  bool Advance(uint64_t max_events, BackendOutput* output) override {
    if (!stream_.HasPendingStep()) {
      return false;
    }
    if (stream_.NextStepEventCount() > max_events) {
      return false;
    }
    uint64_t consumed = 0;
    stream_.ProcessStep(&consumed, &output->events);
    output->consumed_frames += consumed;
    return true;
  }

  bool done() const override { return stream_.done(); }

 private:
  FixtureStream stream_;
};

}  // namespace

StreamSession::StreamSession(SessionCallbacks* callbacks, std::string stream_id,
                             FixtureConfig default_config,
                             MoonshineHost* moonshine)
    : callbacks_(callbacks),
      stream_id_(std::move(stream_id)),
      default_config_(default_config),
      moonshine_(moonshine),
      backend_(nullptr) {}

StreamSession::~StreamSession() = default;

double StreamSession::ElapsedMs() const {
  if (!start_time_set_) {
    return 0.0;
  }
  const auto now = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(now - start_time_).count();
}

void StreamSession::MarkOutputWaitStart() {
  if (!output_wait_started_) {
    output_wait_started_ = true;
    output_wait_start_ = std::chrono::steady_clock::now();
  }
}

void StreamSession::MaybeEndOutputWait() {
  if (output_wait_started_) {
    const auto now = std::chrono::steady_clock::now();
    output_wait_ms_ +=
        std::chrono::duration<double, std::milli>(now - output_wait_start_)
            .count();
    output_wait_started_ = false;
  }
}

bool StreamSession::SendJson(const JsonValue& value) {
  const bool ok = callbacks_->SendText(SerializeJson(value));
  if (!ok) {
    if (phase_ != Phase::kTerminal) {
      phase_ = Phase::kTerminal;
      if (backend_) {
        backend_->Cancel();
        backend_.reset();
      }
    }
    return false;
  }
  return true;
}

void StreamSession::Fail(const std::string& code, const std::string& message,
                         bool retryable) {
  if (phase_ == Phase::kTerminal) {
    return;
  }
  JsonValue::Object fields;
  fields.emplace_back("type", JsonValue::String("error"));
  fields.emplace_back("code", JsonValue::String(code));
  fields.emplace_back("message", JsonValue::String(message));
  fields.emplace_back("retryable", JsonValue::Bool(retryable));
  if (!request_id_.empty()) {
    fields.emplace_back("request_id", JsonValue::String(request_id_));
  }
  if (opened_) {
    fields.emplace_back("stream_id", JsonValue::String(stream_id_));
  }
  phase_ = Phase::kTerminal;
  if (backend_) {
    backend_->Cancel();
    backend_.reset();
  }
  SendJson(JsonValue::ObjectValue(std::move(fields)));
  callbacks_->RequestClose();
}

void StreamSession::SendPong(const JsonValue& ping) {
  JsonValue::Object fields;
  fields.emplace_back("type", JsonValue::String("pong"));
  const JsonValue* ts = ping.Find("ts");
  if (ts != nullptr) {
    fields.emplace_back("ts", *ts);
  }
  SendJson(JsonValue::ObjectValue(std::move(fields)));
}

void StreamSession::HandleText(std::string_view text) {
  if (phase_ == Phase::kTerminal) {
    return;
  }
  if (text.size() > kMaxTextMessageBytes) {
    Fail(error_code::kInvalidMessage, "text message exceeds size limit");
    return;
  }
  JsonValue message;
  std::string parse_error;
  if (!ParseJson(text, &message, &parse_error)) {
    Fail(error_code::kInvalidMessage, "malformed JSON: " + parse_error);
    return;
  }
  if (!message.is_object()) {
    Fail(error_code::kInvalidMessage, "message must be a JSON object");
    return;
  }
  const JsonValue* type_value = message.Find("type");
  if (type_value == nullptr || !type_value->is_string() ||
      type_value->string_value().empty()) {
    Fail(error_code::kInvalidMessage,
         "message requires a non-empty string 'type'");
    return;
  }
  const std::string& type = type_value->string_value();
  if (type == "ping") {
    SendPong(message);
    return;
  }
  if (type == "stream.open") {
    if (phase_ == Phase::kOpen) {
      Fail(error_code::kStreamAlreadyOpen, "stream is already open");
      return;
    }
    HandleOpen(message);
    return;
  }
  const bool known_stream_message =
      type == "events.ack" || type == "input.eof" || type == "cancel";
  if (!known_stream_message) {
    Fail(error_code::kInvalidMessage,
         "unknown or invalid client message type '" + type + "'");
    return;
  }
  if (phase_ == Phase::kAwaitingOpen) {
    Fail(error_code::kNotOpened,
         "message '" + type + "' received before stream.open");
    return;
  }
  if (type == "events.ack") {
    HandleAck(message);
    return;
  }
  if (type == "input.eof") {
    HandleEof();
    return;
  }
  HandleCancel(message);
}

void StreamSession::HandleOpen(const JsonValue& message) {
  const JsonValue* request_id = message.Find("request_id");
  if (request_id == nullptr || !request_id->is_string() ||
      request_id->string_value().empty() ||
      request_id->string_value().size() > kMaxRequestIdBytes) {
    Fail(error_code::kInvalidMessage,
         "stream.open requires a non-empty string request_id (<= 256 bytes)");
    return;
  }
  request_id_ = request_id->string_value();

  const JsonValue* model = message.Find("model");
  if (model == nullptr || !model->is_string() ||
      model->string_value().empty() ||
      model->string_value().size() > kMaxModelNameBytes) {
    Fail(error_code::kInvalidMessage,
         "stream.open requires a non-empty string model");
    return;
  }
  const std::string requested_model = model->string_value();
  const bool is_fixture = requested_model == "fixture";
  const bool is_moonshine = !is_fixture && moonshine_ != nullptr &&
                            moonshine_->AcceptsModel(requested_model);
  if (!is_fixture && !is_moonshine) {
    Fail(error_code::kModelNotFound, "unknown model '" + requested_model + "'");
    return;
  }
  model_name_ = requested_model;

  if (const JsonValue* preset = message.Find("preset"); preset != nullptr) {
    if (!preset->is_string() ||
        preset->string_value().size() > kMaxModelNameBytes) {
      Fail(error_code::kInvalidMessage, "preset must be a short string");
      return;
    }
  }
  language_.clear();
  prompt_.clear();
  for (const char* key : {"language", "prompt"}) {
    if (const JsonValue* value = message.Find(key); value != nullptr) {
      if (!value->is_string() ||
          value->string_value().size() > kMaxContextStringBytes) {
        Fail(error_code::kInvalidMessage,
             std::string(key) + " must be a string (<= 4096 bytes)");
        return;
      }
      if (std::string(key) == "language") {
        language_ = value->string_value();
      } else {
        prompt_ = value->string_value();
      }
    }
  }

  FixtureConfig config = default_config_;
  const JsonValue* fixture_options = nullptr;
  if (const JsonValue* options = message.Find("options"); options != nullptr) {
    if (!options->is_object()) {
      Fail(error_code::kInvalidMessage, "options must be an object");
      return;
    }
    if (is_fixture) {
      for (const auto& field : options->object_items()) {
        if (field.first != "fixture") {
          Fail(error_code::kInvalidMessage,
               "unknown options field '" + field.first + "'");
          return;
        }
        if (!field.second.is_object()) {
          Fail(error_code::kInvalidMessage,
               "options.fixture must be an object");
          return;
        }
        fixture_options = &field.second;
      }
    } else if (!options->object_items().empty()) {
      Fail(error_code::kInvalidMessage,
           "model '" + requested_model + "' accepts no options");
      return;
    }
  }
  if (is_fixture) {
    std::string option_error;
    if (!ParseFixtureOptions(fixture_options, default_config_, &config,
                             &option_error)) {
      Fail(error_code::kInvalidMessage, option_error);
      return;
    }
  }

  bool outputs_provided = false;
  bool seen_transcript = false;
  bool seen_activity = false;
  bool seen_observation = false;
  if (const JsonValue* outputs = message.Find("outputs"); outputs != nullptr) {
    outputs_provided = true;
    if (!outputs->is_array()) {
      Fail(error_code::kInvalidMessage, "outputs must be an array");
      return;
    }
    if (outputs->array_items().empty()) {
      Fail(error_code::kUnsupportedOutput, "outputs must be non-empty");
      return;
    }
    for (const auto& item : outputs->array_items()) {
      if (!item.is_string()) {
        Fail(error_code::kInvalidMessage, "outputs entries must be strings");
        return;
      }
      const std::string& name = item.string_value();
      if (name == "transcript") {
        if (seen_transcript) {
          Fail(error_code::kInvalidMessage, "duplicate output 'transcript'");
          return;
        }
        seen_transcript = true;
      } else if (name == "activity") {
        if (seen_activity) {
          Fail(error_code::kInvalidMessage, "duplicate output 'activity'");
          return;
        }
        seen_activity = true;
      } else if (name == "observation") {
        if (seen_observation) {
          Fail(error_code::kInvalidMessage, "duplicate output 'observation'");
          return;
        }
        seen_observation = true;
      } else {
        Fail(error_code::kUnsupportedOutput, "unknown output '" + name + "'");
        return;
      }
    }
  }
  uint32_t requested_mask = 0;
  if (seen_transcript) {
    requested_mask |= kOutputTranscript;
  }
  if (seen_activity) {
    requested_mask |= kOutputActivity;
  }
  if (seen_observation) {
    requested_mask |= kOutputObservation;
  }

  const JsonValue* input = message.Find("input");
  if (input == nullptr || !input->is_object()) {
    Fail(error_code::kInvalidMessage,
         "stream.open requires an input geometry object");
    return;
  }
  uint64_t input_sample_rate = 0;
  uint64_t input_channels = 0;
  const JsonValue* input_format = input->Find("format");
  if (!GetRequiredUint(*input, "sample_rate", &input_sample_rate) ||
      !GetRequiredUint(*input, "channels", &input_channels) ||
      input_format == nullptr || !input_format->is_string()) {
    Fail(error_code::kInvalidMessage,
         "input requires integer sample_rate/channels and string format");
    return;
  }

  if (is_fixture) {
    output_mask_ = outputs_provided ? requested_mask : kOutputAll;
    backend_ = std::make_unique<FixtureStreamBackend>(config, output_mask_);
  } else {
    const uint32_t supported_mask =
        moonshine_->SupportedOutputs(requested_model);
    if (supported_mask == 0) {
      Fail(error_code::kSourceError,
           "model '" + requested_model + "' advertises no outputs");
      return;
    }
    const uint32_t mask = outputs_provided ? requested_mask : supported_mask;
    if ((mask & ~supported_mask) != 0) {
      Fail(error_code::kUnsupportedOutput,
           "model '" + requested_model +
               "' does not support every requested output");
      return;
    }
    if (mask == 0) {
      Fail(error_code::kUnsupportedOutput,
           "model supports no requested output");
      return;
    }
    output_mask_ = mask;
    MoonshineStreamRequest backend_request;
    backend_request.language = language_;
    backend_request.prompt = prompt_;
    backend_request.output_mask = mask;
    bool retryable = false;
    std::string open_error;
    backend_ = moonshine_->OpenStream(requested_model, backend_request,
                                      &retryable, &open_error);
    if (!backend_) {
      Fail(error_code::kSourceError,
           open_error.empty() ? "native recognition stream unavailable"
                              : open_error,
           retryable);
      return;
    }
  }
  geometry_ = backend_->geometry();
  limits_ = backend_->limits();

  output_names_.clear();
  if ((output_mask_ & kOutputTranscript) != 0) {
    output_names_.emplace_back("transcript");
  }
  if ((output_mask_ & kOutputActivity) != 0) {
    output_names_.emplace_back("activity");
  }
  if ((output_mask_ & kOutputObservation) != 0) {
    output_names_.emplace_back("observation");
  }

  if (input_sample_rate != geometry_.sample_rate ||
      input_channels != geometry_.channels ||
      input_format->string_value() != geometry_.format) {
    backend_.reset();
    Fail(error_code::kUnsupportedGeometry,
         "unsupported input geometry; model requires sample_rate=" +
             std::to_string(geometry_.sample_rate) +
             ", channels=" + std::to_string(geometry_.channels) +
             ", format=" + geometry_.format);
    return;
  }

  phase_ = Phase::kOpen;
  opened_ = true;
  start_time_ = std::chrono::steady_clock::now();
  start_time_set_ = true;
  accepted_frames_ = 0;
  consumed_frames_ = 0;
  next_seq_ = 1;
  last_published_seq_ = 0;
  last_acked_seq_ = 0;
  event_count_ = 0;
  transcript_event_count_ = 0;
  activity_event_count_ = 0;
  observation_event_count_ = 0;
  steps_processed_ = 0;
  finalized_segments_.clear();
  has_first_transcript_ = false;
  first_transcript_ms_ = 0.0;
  has_recognition_complete_ = false;
  recognition_complete_ms_ = 0.0;
  service_ms_ = 0.0;
  output_wait_ms_ = 0.0;
  output_wait_started_ = false;
  eof_ = false;

  JsonValue::Array outputs_json;
  for (const auto& name : output_names_) {
    outputs_json.push_back(JsonValue::String(name));
  }
  JsonValue::Object geometry_json;
  geometry_json.emplace_back("sample_rate",
                             JsonValue::Uint(geometry_.sample_rate));
  geometry_json.emplace_back("channels", JsonValue::Uint(geometry_.channels));
  geometry_json.emplace_back("format", JsonValue::String(geometry_.format));
  JsonValue::Object limits_json;
  limits_json.emplace_back("max_input_frames",
                           JsonValue::Uint(limits_.max_input_frames));
  limits_json.emplace_back("input_credit_frames",
                           JsonValue::Uint(limits_.input_credit_frames));
  limits_json.emplace_back("max_unacked_events",
                           JsonValue::Uint(limits_.max_unacked_events));
  JsonValue::Object opened;
  opened.emplace_back("type", JsonValue::String("opened"));
  opened.emplace_back("protocol", JsonValue::String(kWireProtocol));
  opened.emplace_back("stream_id", JsonValue::String(stream_id_));
  opened.emplace_back("request_id", JsonValue::String(request_id_));
  opened.emplace_back("model", JsonValue::String(model_name_));
  opened.emplace_back("outputs",
                      JsonValue::ArrayValue(std::move(outputs_json)));
  opened.emplace_back("stream_geometry",
                      JsonValue::ObjectValue(std::move(geometry_json)));
  opened.emplace_back("limits", JsonValue::ObjectValue(std::move(limits_json)));
  if (!SendJson(JsonValue::ObjectValue(std::move(opened)))) {
    return;
  }

  JsonValue::Object credit;
  credit.emplace_back("type", JsonValue::String("input.credit"));
  credit.emplace_back("frames", JsonValue::Uint(limits_.input_credit_frames));
  SendJson(JsonValue::ObjectValue(std::move(credit)));
}

void StreamSession::HandleBinary(std::string_view frame) {
  if (phase_ == Phase::kAwaitingOpen) {
    Fail(error_code::kNotOpened, "binary audio before stream.open");
    return;
  }
  if (phase_ != Phase::kOpen || !backend_) {
    return;
  }
  if (frame.size() < kAudioHeaderBytes) {
    Fail(error_code::kInvalidMessage,
         "binary audio frame shorter than the 16-byte header");
    return;
  }
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame.data());
  const uint8_t version = bytes[0];
  const uint8_t kind = bytes[1];
  const uint8_t format = bytes[2];
  const uint8_t channels = bytes[3];
  const uint32_t sample_rate = ReadU32Le(bytes + 4);
  const uint64_t start_frame = ReadU64Le(bytes + 8);
  if (version != kAudioFrameVersion) {
    Fail(error_code::kInvalidMessage, "unsupported binary audio frame version");
    return;
  }
  if (kind != kAudioKindInput) {
    Fail(error_code::kInvalidMessage, "unsupported binary audio frame kind");
    return;
  }
  if (format != geometry_.format_code() || channels != geometry_.channels ||
      sample_rate != geometry_.sample_rate) {
    Fail(error_code::kUnsupportedGeometry,
         "binary audio frame geometry does not match stream_geometry");
    return;
  }
  const size_t payload_bytes = frame.size() - kAudioHeaderBytes;
  const uint32_t bytes_per_frame = geometry_.bytes_per_frame();
  if (bytes_per_frame == 0 || payload_bytes % bytes_per_frame != 0) {
    Fail(error_code::kInvalidMessage,
         "binary audio payload is not frame-aligned");
    return;
  }
  const uint64_t frames = payload_bytes / bytes_per_frame;
  if (frames == 0) {
    Fail(error_code::kInvalidMessage, "binary audio frame contains no frames");
    return;
  }
  if (eof_) {
    Fail(error_code::kSequenceError, "binary audio after input.eof");
    return;
  }
  if (start_frame != accepted_frames_) {
    Fail(error_code::kSequenceError,
         "binary audio start_frame " + std::to_string(start_frame) +
             " does not match expected contiguous frame " +
             std::to_string(accepted_frames_));
    return;
  }
  if (accepted_frames_ > limits_.max_input_frames ||
      frames > limits_.max_input_frames - accepted_frames_) {
    Fail(error_code::kInputLimit, "audio frame would exceed max_input_frames " +
                                      std::to_string(limits_.max_input_frames));
    return;
  }
  const uint64_t buffered = accepted_frames_ - consumed_frames_;
  const uint64_t available_credit =
      buffered >= limits_.input_credit_frames
          ? 0
          : limits_.input_credit_frames - buffered;
  if (frames > available_credit) {
    Fail(error_code::kFlowControlViolation,
         "binary audio frame of " + std::to_string(frames) +
             " frames exceeds available input credit " +
             std::to_string(available_credit));
    return;
  }

  std::vector<int16_t> samples;
  samples.reserve(static_cast<size_t>(frames));
  const uint8_t* payload = bytes + kAudioHeaderBytes;
  for (uint64_t i = 0; i < frames; ++i) {
    const uint16_t raw = static_cast<uint16_t>(payload[2 * i]) |
                         (static_cast<uint16_t>(payload[2 * i + 1]) << 8);
    samples.push_back(static_cast<int16_t>(raw));
  }
  backend_->Write(samples, frames);
  accepted_frames_ += frames;
  Pump();
}

void StreamSession::HandleAck(const JsonValue& message) {
  if (phase_ != Phase::kOpen) {
    return;
  }
  uint64_t up_to_seq = 0;
  if (!GetRequiredUint(message, "up_to_seq", &up_to_seq)) {
    Fail(error_code::kInvalidMessage,
         "events.ack requires a non-negative integer up_to_seq");
    return;
  }
  if (up_to_seq > last_published_seq_) {
    Fail(error_code::kSequenceError, "events.ack up_to_seq " +
                                         std::to_string(up_to_seq) +
                                         " exceeds last published seq " +
                                         std::to_string(last_published_seq_));
    return;
  }
  if (up_to_seq > last_acked_seq_) {
    last_acked_seq_ = up_to_seq;
    if (last_acked_seq_ == last_published_seq_) {
      MaybeEndOutputWait();
    }
  }
  Pump();
}

void StreamSession::HandleEof() {
  if (phase_ != Phase::kOpen || !backend_) {
    return;
  }
  if (!eof_) {
    eof_ = true;
    backend_->Finish();
  }
  Pump();
}

void StreamSession::HandleCancel(const JsonValue& message) {
  if (phase_ != Phase::kOpen) {
    return;
  }
  if (const JsonValue* reason = message.Find("reason");
      reason != nullptr && !reason->is_string()) {
    Fail(error_code::kInvalidMessage, "cancel reason must be a string");
    return;
  }
  if (backend_) {
    backend_->Cancel();
    backend_.reset();
  }
  MaybeEndOutputWait();
  JsonValue::Object fields;
  fields.emplace_back("type", JsonValue::String("cancelled"));
  fields.emplace_back("stream_id", JsonValue::String(stream_id_));
  phase_ = Phase::kTerminal;
  SendJson(JsonValue::ObjectValue(std::move(fields)));
  callbacks_->RequestClose();
}

bool StreamSession::PublishEvent(const StreamEvent& event) {
  const uint64_t seq = next_seq_++;
  last_published_seq_ = seq;
  ++event_count_;
  JsonValue::Object fields;
  fields.emplace_back("type", JsonValue::Null());
  fields.emplace_back("seq", JsonValue::Uint(seq));
  switch (event.kind) {
    case StreamEventKind::kTranscript: {
      ++transcript_event_count_;
      fields[0].second = JsonValue::String("transcript");
      fields.emplace_back("segment_id", JsonValue::Uint(event.segment_id));
      fields.emplace_back("revision", JsonValue::Uint(event.revision));
      fields.emplace_back("final", JsonValue::Bool(event.final));
      fields.emplace_back("text", JsonValue::String(event.text));
      if (event.has_frames) {
        fields.emplace_back("begin_frame", JsonValue::Uint(event.begin_frame));
        fields.emplace_back("end_frame", JsonValue::Uint(event.end_frame));
      }
      if (!has_first_transcript_) {
        has_first_transcript_ = true;
        first_transcript_ms_ = ElapsedMs();
      }
      if (event.final) {
        finalized_segments_.push_back(event.text);
      }
      break;
    }
    case StreamEventKind::kActivity: {
      ++activity_event_count_;
      fields[0].second = JsonValue::String("activity");
      fields.emplace_back("begin_frame", JsonValue::Uint(event.begin_frame));
      fields.emplace_back("end_frame", JsonValue::Uint(event.end_frame));
      fields.emplace_back("speech_probability",
                          JsonValue::Double(event.speech_probability));
      break;
    }
    case StreamEventKind::kObservation: {
      ++observation_event_count_;
      fields[0].second = JsonValue::String("observation");
      fields.emplace_back("name", JsonValue::String(event.name));
      fields.emplace_back("value", JsonValue::Double(event.value));
      fields.emplace_back("frame", JsonValue::Uint(event.frame));
      if (event.has_window) {
        JsonValue::Object window;
        window.emplace_back("begin_frame", JsonValue::Uint(event.window_begin));
        window.emplace_back("end_frame", JsonValue::Uint(event.window_end));
        fields.emplace_back("window",
                            JsonValue::ObjectValue(std::move(window)));
      }
      if (event.has_horizon_ms) {
        fields.emplace_back("horizon_ms", JsonValue::Double(event.horizon_ms));
      }
      break;
    }
  }
  return SendJson(JsonValue::ObjectValue(std::move(fields)));
}

std::string StreamSession::FinalTranscript() const {
  std::string transcript;
  for (size_t i = 0; i < finalized_segments_.size(); ++i) {
    if (i != 0) {
      transcript.push_back('\n');
    }
    transcript.append(finalized_segments_[i]);
  }
  return transcript;
}

JsonValue StreamSession::StatisticsJson(double stream_complete_ms) {
  const std::string transcript = FinalTranscript();
  std::vector<std::pair<std::string, JsonValue>> stats;
  stats.emplace_back("sample_rate", JsonValue::Uint(geometry_.sample_rate));
  stats.emplace_back("channels", JsonValue::Uint(geometry_.channels));
  stats.emplace_back("input_frames", JsonValue::Uint(accepted_frames_));
  stats.emplace_back("event_count", JsonValue::Uint(event_count_));
  stats.emplace_back("transcript_event_count",
                     JsonValue::Uint(transcript_event_count_));
  stats.emplace_back("activity_event_count",
                     JsonValue::Uint(activity_event_count_));
  stats.emplace_back("observation_event_count",
                     JsonValue::Uint(observation_event_count_));
  stats.emplace_back("transcript_segment_count",
                     JsonValue::Uint(finalized_segments_.size()));
  stats.emplace_back("transcript_bytes", JsonValue::Uint(transcript.size()));
  stats.emplace_back("has_first_transcript",
                     JsonValue::Bool(has_first_transcript_));
  stats.emplace_back("first_transcript_ms",
                     JsonValue::Double(first_transcript_ms_));
  stats.emplace_back("has_recognition_complete",
                     JsonValue::Bool(has_recognition_complete_));
  stats.emplace_back("recognition_complete_ms",
                     JsonValue::Double(recognition_complete_ms_));
  stats.emplace_back("service_ms", JsonValue::Double(service_ms_));
  stats.emplace_back("stream_complete_ms",
                     JsonValue::Double(stream_complete_ms));
  stats.emplace_back("output_wait_ms", JsonValue::Double(output_wait_ms_));
  stats.emplace_back("input_wait_ms", JsonValue::Double(0.0));
  stats.emplace_back("batch_count", JsonValue::Uint(steps_processed_));
  stats.emplace_back("batch_size_sum", JsonValue::Uint(steps_processed_));
  stats.emplace_back("batch_size_min",
                     JsonValue::Uint(steps_processed_ > 0 ? 1u : 0u));
  stats.emplace_back("batch_size_max",
                     JsonValue::Uint(steps_processed_ > 0 ? 1u : 0u));
  if (backend_) {
    backend_->AugmentStatistics(&stats);
  }
  return JsonValue::ObjectValue(std::move(stats));
}

void StreamSession::Pump() {
  if (phase_ != Phase::kOpen || !backend_) {
    return;
  }
  while (true) {
    const uint64_t unacked = last_published_seq_ - last_acked_seq_;
    if (unacked >= limits_.max_unacked_events) {
      MarkOutputWaitStart();
      return;
    }
    const uint64_t free_slots = limits_.max_unacked_events - unacked;
    BackendOutput output;
    const bool progressed = backend_->Advance(free_slots, &output);
    if (output.fatal) {
      Fail(error_code::kSourceError,
           output.error.empty() ? "source error" : output.error);
      return;
    }
    if (output.events.size() > free_slots) {
      Fail(error_code::kInternalError, "backend exceeded event window");
      return;
    }
    bool published = false;
    for (const auto& event : output.events) {
      if (!PublishEvent(event)) {
        return;
      }
      published = true;
    }
    bool credited = false;
    if (output.consumed_frames > 0) {
      if (output.consumed_frames > accepted_frames_ - consumed_frames_) {
        Fail(error_code::kInternalError,
             "backend reported consumed frames beyond accepted input");
        return;
      }
      consumed_frames_ += output.consumed_frames;
      credited = true;
      if (!eof_) {
        JsonValue::Object credit;
        credit.emplace_back("type", JsonValue::String("input.credit"));
        credit.emplace_back("frames", JsonValue::Uint(output.consumed_frames));
        if (!SendJson(JsonValue::ObjectValue(std::move(credit)))) {
          return;
        }
      }
    }
    if (progressed && (published || credited)) {
      ++steps_processed_;
      continue;
    }
    if (backend_->done()) {
      const double now_ms = ElapsedMs();
      if (!has_recognition_complete_) {
        has_recognition_complete_ = true;
        recognition_complete_ms_ = now_ms;
        service_ms_ = now_ms;
      }
      if (last_published_seq_ - last_acked_seq_ > 0) {
        MarkOutputWaitStart();
        return;
      }
      MaybeEndOutputWait();
      const double stream_complete_ms = ElapsedMs();
      JsonValue::Object fields;
      fields.emplace_back("type", JsonValue::String("completed"));
      fields.emplace_back("stream_id", JsonValue::String(stream_id_));
      fields.emplace_back("input_frames", JsonValue::Uint(accepted_frames_));
      fields.emplace_back("transcript", JsonValue::String(FinalTranscript()));
      fields.emplace_back("statistics", StatisticsJson(stream_complete_ms));
      phase_ = Phase::kTerminal;
      if (backend_) {
        backend_->Cancel();
        backend_.reset();
      }
      SendJson(JsonValue::ObjectValue(std::move(fields)));
      callbacks_->RequestClose();
      return;
    }
    if (progressed) {
      continue;
    }
    if (!published && !credited) {
      if (last_published_seq_ - last_acked_seq_ > 0) {
        MarkOutputWaitStart();
      }
      return;
    }
  }
}

void StreamSession::OnDisconnect() {
  if (phase_ == Phase::kTerminal) {
    return;
  }
  phase_ = Phase::kTerminal;
  if (backend_) {
    backend_->Cancel();
    backend_.reset();
  }
}

}  // namespace loom_serve_voice
