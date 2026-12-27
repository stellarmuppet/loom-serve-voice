// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_SRC_WEBSOCKET_H_
#define LOOM_SERVE_VOICE_SRC_WEBSOCKET_H_

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "fixture_backend.h"

namespace loom_serve_voice {

class MoonshineHost;

// RFC 6455 Sec-WebSocket-Accept for a client Sec-WebSocket-Key (exposed for
// the server handshake and conformance client tests).
std::string ComputeWebSocketAccept(std::string_view key);

struct WsMessage {
  enum class Kind { kText, kBinary };
  Kind kind = Kind::kText;
  std::string data;
};

// Server-side WebSocket connection (RFC 6455, no extensions/subprotocols).
// Owns the socket fd and closes it on destruction.
class WebSocketConnection {
 public:
  explicit WebSocketConnection(int fd, size_t max_message_bytes = 1u << 20);
  ~WebSocketConnection();

  WebSocketConnection(const WebSocketConnection&) = delete;
  WebSocketConnection& operator=(const WebSocketConnection&) = delete;

  // Validates the HTTP upgrade for `/v1/stream` and sends the 101 response.
  bool AcceptHandshake();
  // Reads the next complete text/binary data message. Answers ping, echoes
  // close, and returns false on close, protocol error, or disconnect.
  bool ReadMessage(WsMessage* out);
  bool SendText(const std::string& text);
  bool SendBinary(const std::string& data);
  bool SendClose(uint16_t code, const std::string& reason = "");
  void ShutdownWrite();

  int fd() const { return fd_; }

 private:
  bool ReadMore();
  bool ReadExact(char* dst, size_t count);
  bool WriteAll(const char* data, size_t count);
  bool SendFrame(uint8_t opcode, const std::string& payload);
  bool ProtocolError(const char* message);

  int fd_ = -1;
  size_t max_message_bytes_ = 1u << 20;
  std::string buffer_;
  bool close_sent_ = false;
  bool failed_ = false;
};

// Minimal reference streaming server: WebSocket `/v1/stream` on TCP, one
// stream per connection, concurrent connections, fixture backend only.
struct VoiceServerState;

class VoiceServer {
 public:
  struct Options {
    std::string host = "127.0.0.1";
    uint16_t port = 8088;
    FixtureConfig fixture;
    MoonshineHost* moonshine = nullptr;
    size_t max_message_bytes = 1u << 20;
  };

  explicit VoiceServer(Options options);
  ~VoiceServer();

  VoiceServer(const VoiceServer&) = delete;
  VoiceServer& operator=(const VoiceServer&) = delete;

  bool Start(std::string* error);
  // Accepts connections until Stop() or a set non-null signal stop flag.
  void Run(volatile sig_atomic_t* stop_flag = nullptr);
  void Stop();
  uint16_t port() const { return bound_port_; }

 private:
  std::shared_ptr<VoiceServerState> state_;
  std::atomic<int> listen_fd_{-1};
  uint16_t bound_port_ = 0;
  std::atomic<bool> stopping_{false};
};

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_SRC_WEBSOCKET_H_
