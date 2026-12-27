// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_SRC_SESSION_H_
#define LOOM_SERVE_VOICE_SRC_SESSION_H_

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "fixture_backend.h"
#include "json.h"
#include "stream_backend.h"

namespace loom_serve_voice {

// Transport-independent output callback for one stream connection.
class SessionCallbacks {
 public:
  virtual ~SessionCallbacks() = default;
  // Sends one protocol text message. Returns false if the peer is gone.
  virtual bool SendText(const std::string& message) = 0;
  // Requests graceful connection close after a terminal message.
  virtual void RequestClose() = 0;
};

// One `loom.stream.v1` session (one stream per connection in v0). The session
// is transport-neutral: WebSocket, in-memory test harnesses and future local
// bindings all drive the same state machine and backend contract.
class StreamSession {
 public:
  StreamSession(SessionCallbacks* callbacks, std::string stream_id,
                FixtureConfig default_config,
                MoonshineHost* moonshine = nullptr);
  ~StreamSession();

  StreamSession(const StreamSession&) = delete;
  StreamSession& operator=(const StreamSession&) = delete;

  void HandleText(std::string_view text);
  void HandleBinary(std::string_view frame);
  void OnDisconnect();

  bool terminal() const { return phase_ == Phase::kTerminal; }
  const std::string& stream_id() const { return stream_id_; }

 private:
  enum class Phase { kAwaitingOpen, kOpen, kTerminal };

  bool SendJson(const JsonValue& value);
  void SendPong(const JsonValue& ping);
  void Fail(const std::string& code, const std::string& message,
            bool retryable = false);
  void HandleOpen(const JsonValue& message);
  void HandleAck(const JsonValue& message);
  void HandleEof();
  void HandleCancel(const JsonValue& message);
  void Pump();
  bool PublishEvent(const StreamEvent& event);
  JsonValue StatisticsJson(double stream_complete_ms);
  double ElapsedMs() const;
  void MarkOutputWaitStart();
  void MaybeEndOutputWait();
  std::string FinalTranscript() const;

  SessionCallbacks* callbacks_ = nullptr;
  std::string stream_id_;
  FixtureConfig default_config_;
  MoonshineHost* moonshine_ = nullptr;

  Phase phase_ = Phase::kAwaitingOpen;
  bool opened_ = false;
  bool eof_ = false;

  std::string request_id_;
  std::string model_name_;
  std::string language_;
  std::string prompt_;
  std::vector<std::string> output_names_;
  uint32_t output_mask_ = 0;
  std::unique_ptr<StreamBackend> backend_;
  StreamGeometry geometry_;
  StreamLimits limits_;

  uint64_t accepted_frames_ = 0;
  uint64_t consumed_frames_ = 0;

  uint64_t next_seq_ = 1;
  uint64_t last_published_seq_ = 0;
  uint64_t last_acked_seq_ = 0;

  uint64_t event_count_ = 0;
  uint64_t transcript_event_count_ = 0;
  uint64_t activity_event_count_ = 0;
  uint64_t observation_event_count_ = 0;
  uint64_t steps_processed_ = 0;

  std::vector<std::string> finalized_segments_;

  bool has_first_transcript_ = false;
  double first_transcript_ms_ = 0.0;
  bool has_recognition_complete_ = false;
  double recognition_complete_ms_ = 0.0;
  double service_ms_ = 0.0;
  bool start_time_set_ = false;
  std::chrono::steady_clock::time_point start_time_;

  double output_wait_ms_ = 0.0;
  bool output_wait_started_ = false;
  std::chrono::steady_clock::time_point output_wait_start_;
};

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_SRC_SESSION_H_
