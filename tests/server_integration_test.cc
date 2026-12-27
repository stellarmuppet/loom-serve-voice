// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "loom/serve/voice/protocol.h"
#include "src/fixture_backend.h"
#include "src/json.h"
#include "src/websocket.h"
#include "test_util.h"

namespace {

using loom_serve_voice::ComputeWebSocketAccept;
using loom_serve_voice::JsonValue;
using loom_serve_voice::ParseJson;
using loom_serve_voice::SerializeJson;
using loom_serve_voice::VoiceServer;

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
                                "ParseJson failed: " + error);
  }
  return value;
}

const JsonValue& Field(const JsonValue& value, const std::string& key) {
  const JsonValue* field = value.Find(key);
  if (field == nullptr) {
    loom_serve_voice_test::Fail(__FILE__, __LINE__,
                                "missing field '" + key + "'");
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

std::string BinaryFrame(uint64_t start_frame, uint64_t frames, int16_t sample) {
  std::string frame(loom_serve_voice::kAudioHeaderBytes, '\0');
  frame[0] = 1;
  frame[1] = 1;
  frame[2] = 1;
  frame[3] = 1;
  const uint32_t sample_rate = 16000;
  for (int i = 0; i < 4; ++i) {
    frame[4 + i] = static_cast<char>((sample_rate >> (8 * i)) & 0xFF);
  }
  for (int i = 0; i < 8; ++i) {
    frame[8 + i] = static_cast<char>((start_frame >> (8 * i)) & 0xFF);
  }
  const uint16_t raw = static_cast<uint16_t>(sample);
  frame.reserve(frame.size() + static_cast<size_t>(frames * 2));
  for (uint64_t i = 0; i < frames; ++i) {
    frame.push_back(static_cast<char>(raw & 0xFF));
    frame.push_back(static_cast<char>((raw >> 8) & 0xFF));
  }
  return frame;
}

JsonValue MakeOpen(const std::string& request_id,
                   const std::vector<std::string>& outputs) {
  JsonValue::Array output_array;
  for (const auto& output : outputs) {
    output_array.push_back(JsonValue::String(output));
  }
  JsonValue::Object input;
  input.emplace_back("sample_rate", JsonValue::Uint(16000));
  input.emplace_back("channels", JsonValue::Uint(1));
  input.emplace_back("format", JsonValue::String("pcm16le"));
  JsonValue::Object fields;
  fields.emplace_back("type", JsonValue::String("stream.open"));
  fields.emplace_back("request_id", JsonValue::String(request_id));
  fields.emplace_back("model", JsonValue::String("fixture"));
  fields.emplace_back("outputs",
                      JsonValue::ArrayValue(std::move(output_array)));
  fields.emplace_back("input", JsonValue::ObjectValue(std::move(input)));
  return JsonValue::ObjectValue(std::move(fields));
}

JsonValue MakeAck(uint64_t up_to_seq) {
  return MakeObject({
      {"type", JsonValue::String("events.ack")},
      {"up_to_seq", JsonValue::Uint(up_to_seq)},
  });
}

class WsClient {
 public:
  ~WsClient() { Close(); }

  bool Connect(uint16_t port) {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) {
      return false;
    }
    timeval timeout{};
    timeout.tv_sec = 5;
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1 ||
        connect(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
            0) {
      Close();
      return false;
    }
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    const std::string request =
        "GET /v1/stream HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: " +
        key +
        "\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    if (!WriteAll(request.data(), request.size())) {
      return false;
    }
    std::string response;
    while (response.find("\r\n\r\n") == std::string::npos) {
      char chunk[1024];
      const ssize_t result = recv(fd_, chunk, sizeof(chunk), 0);
      if (result <= 0) {
        return false;
      }
      response.append(chunk, static_cast<size_t>(result));
      if (response.size() > 8192) {
        return false;
      }
    }
    const size_t header_end = response.find("\r\n\r\n") + 4;
    const std::string headers = response.substr(0, header_end);
    buffer_ = response.substr(header_end);
    if (headers.find("HTTP/1.1 101") == std::string::npos) {
      return false;
    }
    if (headers.find("Sec-WebSocket-Accept: " + ComputeWebSocketAccept(key)) ==
        std::string::npos) {
      return false;
    }
    return true;
  }

  bool SendText(const std::string& text) { return SendFrame(1, text); }
  bool SendBinary(const std::string& data) { return SendFrame(2, data); }
  bool SendRawFrame(uint8_t opcode, const std::string& payload) {
    return SendFrame(opcode, payload);
  }

  bool ReadFrame(uint8_t* opcode, std::string* payload) {
    uint8_t header[2];
    if (!ReadExact(header, sizeof(header))) {
      return false;
    }
    const bool fin = (header[0] & 0x80u) != 0;
    if (!fin || (header[0] & 0x70u) != 0 || (header[1] & 0x80u) != 0) {
      return false;
    }
    *opcode = header[0] & 0x0Fu;
    uint64_t length = header[1] & 0x7Fu;
    if (length == 126) {
      uint8_t extended[2];
      if (!ReadExact(extended, sizeof(extended))) {
        return false;
      }
      length = (static_cast<uint64_t>(extended[0]) << 8) | extended[1];
    } else if (length == 127) {
      uint8_t extended[8];
      if (!ReadExact(extended, sizeof(extended))) {
        return false;
      }
      length = 0;
      for (int i = 0; i < 8; ++i) {
        length = (length << 8) | extended[i];
      }
    }
    if (length > (1u << 20)) {
      return false;
    }
    payload->resize(static_cast<size_t>(length));
    if (length > 0 &&
        !ReadExact(payload->data(), static_cast<size_t>(length))) {
      return false;
    }
    return true;
  }

  // Reads the next text message, skipping server pong frames.
  // Returns: 1 message, 0 close frame, -1 transport error/timeout.
  int ReadText(std::string* text) {
    while (true) {
      uint8_t opcode = 0;
      std::string payload;
      if (!ReadFrame(&opcode, &payload)) {
        return -1;
      }
      if (opcode == 1) {
        *text = payload;
        return 1;
      }
      if (opcode == 8) {
        return 0;
      }
      if (opcode == 10) {
        continue;
      }
      return -1;
    }
  }

  void Abort() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
  }

  void Close() {
    if (fd_ >= 0) {
      std::string empty;
      SendFrame(8, empty);
      close(fd_);
      fd_ = -1;
    }
  }

 private:
  bool WriteAll(const char* data, size_t count) {
    size_t written = 0;
    while (written < count) {
      const ssize_t result =
          send(fd_, data + written, count - written, MSG_NOSIGNAL);
      if (result > 0) {
        written += static_cast<size_t>(result);
        continue;
      }
      if (result < 0 && errno == EINTR) {
        continue;
      }
      return false;
    }
    return true;
  }

  bool SendFrame(uint8_t opcode, const std::string& payload) {
    if (fd_ < 0) {
      return false;
    }
    const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    std::string frame;
    frame.push_back(static_cast<char>(0x80u | opcode));
    const uint64_t length = payload.size();
    if (length <= 125) {
      frame.push_back(static_cast<char>(0x80u | length));
    } else if (length <= 0xFFFF) {
      frame.push_back(static_cast<char>(0x80u | 126));
      frame.push_back(static_cast<char>((length >> 8) & 0xFF));
      frame.push_back(static_cast<char>(length & 0xFF));
    } else {
      frame.push_back(static_cast<char>(0x80u | 127));
      for (int i = 7; i >= 0; --i) {
        frame.push_back(static_cast<char>((length >> (8 * i)) & 0xFF));
      }
    }
    frame.append(reinterpret_cast<const char*>(mask), sizeof(mask));
    for (size_t i = 0; i < payload.size(); ++i) {
      frame.push_back(
          static_cast<char>(static_cast<uint8_t>(payload[i]) ^ mask[i % 4]));
    }
    return WriteAll(frame.data(), frame.size());
  }

  bool ReadMore() {
    if (fd_ < 0) {
      return false;
    }
    while (true) {
      char chunk[4096];
      const ssize_t result = recv(fd_, chunk, sizeof(chunk), 0);
      if (result > 0) {
        buffer_.append(chunk, static_cast<size_t>(result));
        return true;
      }
      if (result < 0 && errno == EINTR) {
        continue;
      }
      return false;
    }
  }

  bool ReadExact(void* dst, size_t count) {
    char* bytes = static_cast<char*>(dst);
    size_t offset = 0;
    while (offset < count) {
      if (buffer_.empty() && !ReadMore()) {
        return false;
      }
      const size_t take = std::min(count - offset, buffer_.size());
      std::memcpy(bytes + offset, buffer_.data(), take);
      buffer_.erase(0, take);
      offset += take;
    }
    return true;
  }

  int fd_ = -1;
  std::string buffer_;
};

JsonValue ReadJson(WsClient* client) {
  std::string text;
  const int result = client->ReadText(&text);
  if (result != 1) {
    loom_serve_voice_test::Fail(
        __FILE__, __LINE__,
        "expected text message, got result " + std::to_string(result));
  }
  return ParseText(text);
}

void ExpectClose(WsClient* client) {
  std::string text;
  const int result = client->ReadText(&text);
  CHECK_EQ_I(result, 0);
}

std::string RawHttpRequest(uint16_t port, const std::string& request) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  timeval timeout{};
  timeout.tv_sec = 5;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  CHECK(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
  CHECK(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ==
        0);
  size_t written = 0;
  while (written < request.size()) {
    const ssize_t result = send(fd, request.data() + written,
                                request.size() - written, MSG_NOSIGNAL);
    CHECK(result > 0);
    written += static_cast<size_t>(result);
  }
  std::string response;
  while (true) {
    char chunk[1024];
    const ssize_t result = recv(fd, chunk, sizeof(chunk), 0);
    if (result <= 0) {
      break;
    }
    response.append(chunk, static_cast<size_t>(result));
  }
  close(fd);
  return response;
}

JsonValue OpenOverWs(WsClient* client, const std::string& request_id) {
  CHECK(client->SendText(SerializeJson(
      MakeOpen(request_id, {"transcript", "activity", "observation"}))));
  JsonValue opened = ReadJson(client);
  CHECK_EQ_STR(TypeOf(opened), "opened");
  JsonValue credit = ReadJson(client);
  CHECK_EQ_STR(TypeOf(credit), "input.credit");
  CHECK_EQ_U(UintField(credit, "frames"), 2000);
  return opened;
}

VoiceServer::Options SmallServerOptions() {
  VoiceServer::Options options;
  options.host = "127.0.0.1";
  options.port = 0;
  options.fixture.quantum_frames = 1000;
  options.fixture.segment_frames = 2000;
  options.fixture.limits.input_credit_frames = 2000;
  options.fixture.limits.max_input_frames = 8000;
  options.fixture.limits.max_unacked_events = 8;
  return options;
}

void TestHappyPathOverWebSocket() {
  VoiceServer server(SmallServerOptions());
  std::string error;
  CHECK(server.Start(&error));
  std::thread server_thread([&]() { server.Run(); });
  {
    WsClient client;
    CHECK(client.Connect(server.port()));
    JsonValue opened = OpenOverWs(&client, "r-ws");
    CHECK_EQ_STR(StringField(opened, "protocol"), "loom.stream.v1");
    CHECK_EQ_STR(StringField(opened, "model"), "fixture");
    CHECK_EQ_U(UintField(Field(opened, "stream_geometry"), "sample_rate"),
               16000);
    CHECK_EQ_U(UintField(Field(opened, "limits"), "input_credit_frames"), 2000);
    const std::string stream_id = StringField(opened, "stream_id");
    CHECK(!stream_id.empty());

    CHECK(client.SendBinary(BinaryFrame(0, 1000, 0)));
    std::vector<JsonValue> messages;
    for (int i = 0; i < 4; ++i) {
      messages.push_back(ReadJson(&client));
    }
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK_EQ_U(UintField(messages[0], "seq"), 1);
    CHECK_EQ_STR(TypeOf(messages[1]), "activity");
    CHECK_EQ_STR(TypeOf(messages[2]), "observation");
    CHECK_EQ_STR(TypeOf(messages[3]), "input.credit");
    CHECK_EQ_U(UintField(messages[3], "frames"), 1000);

    CHECK(client.SendText(SerializeJson(MakeAck(3))));
    CHECK(client.SendBinary(BinaryFrame(1000, 1000, 4096)));
    messages.clear();
    for (int i = 0; i < 5; ++i) {
      messages.push_back(ReadJson(&client));
    }
    CHECK_EQ_STR(TypeOf(messages[0]), "transcript");
    CHECK_EQ_U(UintField(messages[0], "seq"), 4);
    CHECK_EQ_STR(StringField(messages[0], "text"), "alpha bravo");
    CHECK_EQ_STR(TypeOf(messages[1]), "transcript");
    CHECK_EQ_U(UintField(messages[1], "seq"), 5);
    CHECK(BoolField(messages[1], "final"));
    CHECK_EQ_STR(TypeOf(messages[2]), "activity");
    CHECK_EQ_STR(TypeOf(messages[3]), "observation");
    CHECK_EQ_STR(TypeOf(messages[4]), "input.credit");
    CHECK_EQ_U(UintField(messages[4], "frames"), 1000);

    CHECK(client.SendText(SerializeJson(MakeAck(7))));
    CHECK(client.SendText(SerializeJson(MakeObject({
        {"type", JsonValue::String("input.eof")},
    }))));
    JsonValue completed = ReadJson(&client);
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "stream_id"), stream_id);
    CHECK_EQ_STR(StringField(completed, "transcript"), "alpha bravo");
    CHECK_EQ_U(UintField(Field(completed, "statistics"), "event_count"), 7);
    CHECK_EQ_U(UintField(completed, "input_frames"), 2000);
    ExpectClose(&client);
  }
  server.Stop();
  server_thread.join();
}

void TestConcurrentStreamsAndCancel() {
  VoiceServer server(SmallServerOptions());
  std::string error;
  CHECK(server.Start(&error));
  std::thread server_thread([&]() { server.Run(); });
  {
    WsClient a;
    WsClient b;
    CHECK(a.Connect(server.port()));
    CHECK(b.Connect(server.port()));
    JsonValue opened_a = OpenOverWs(&a, "r-a");
    JsonValue opened_b = OpenOverWs(&b, "r-b");
    CHECK(StringField(opened_a, "stream_id") !=
          StringField(opened_b, "stream_id"));

    CHECK(a.SendBinary(BinaryFrame(0, 1000, 0)));
    for (int i = 0; i < 4; ++i) {
      JsonValue message = ReadJson(&a);
      CHECK(TypeOf(message) == "transcript" || TypeOf(message) == "activity" ||
            TypeOf(message) == "observation" ||
            TypeOf(message) == "input.credit");
    }
    CHECK(b.SendBinary(BinaryFrame(0, 1000, 0)));
    for (int i = 0; i < 4; ++i) {
      JsonValue message = ReadJson(&b);
      CHECK(TypeOf(message) == "transcript" || TypeOf(message) == "activity" ||
            TypeOf(message) == "observation" ||
            TypeOf(message) == "input.credit");
    }

    CHECK(a.SendText(SerializeJson(MakeObject({
        {"type", JsonValue::String("cancel")},
        {"reason", JsonValue::String("user stop")},
    }))));
    JsonValue cancelled = ReadJson(&a);
    CHECK_EQ_STR(TypeOf(cancelled), "cancelled");
    CHECK_EQ_STR(StringField(cancelled, "stream_id"),
                 StringField(opened_a, "stream_id"));
    ExpectClose(&a);

    CHECK(b.SendText(SerializeJson(MakeAck(3))));
    CHECK(b.SendText(SerializeJson(MakeObject({
        {"type", JsonValue::String("input.eof")},
    }))));
    JsonValue final_transcript = ReadJson(&b);
    CHECK_EQ_STR(TypeOf(final_transcript), "transcript");
    CHECK_EQ_U(UintField(final_transcript, "seq"), 4);
    CHECK(BoolField(final_transcript, "final"));
    CHECK_EQ_STR(StringField(final_transcript, "text"), "alpha");
    CHECK(b.SendText(SerializeJson(MakeAck(4))));
    JsonValue completed = ReadJson(&b);
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "transcript"), "alpha");
    ExpectClose(&b);
  }
  server.Stop();
  server_thread.join();
}

void TestDisconnectCleanupAndReconnect() {
  VoiceServer server(SmallServerOptions());
  std::string error;
  CHECK(server.Start(&error));
  std::thread server_thread([&]() { server.Run(); });
  {
    {
      WsClient first;
      CHECK(first.Connect(server.port()));
      OpenOverWs(&first, "r-first");
      CHECK(first.SendBinary(BinaryFrame(0, 500, 0)));
      first.Abort();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    WsClient second;
    CHECK(second.Connect(server.port()));
    OpenOverWs(&second, "r-second");
    CHECK(second.SendText(SerializeJson(MakeObject({
        {"type", JsonValue::String("input.eof")},
    }))));
    JsonValue completed = ReadJson(&second);
    CHECK_EQ_STR(TypeOf(completed), "completed");
    CHECK_EQ_STR(StringField(completed, "transcript"), "");
    ExpectClose(&second);
  }
  server.Stop();
  server_thread.join();
}

void TestHandshakeRejectionPingAndMalformedBinary() {
  VoiceServer server(SmallServerOptions());
  std::string error;
  CHECK(server.Start(&error));
  std::thread server_thread([&]() { server.Run(); });
  {
    const std::string bad_path = RawHttpRequest(
        server.port(),
        "GET /bad HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n");
    CHECK(bad_path.find("HTTP/1.1 404 Not Found") == 0);
    const std::string no_upgrade = RawHttpRequest(
        server.port(), "GET /v1/stream HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    CHECK(no_upgrade.find("HTTP/1.1 400 Bad Request") == 0);
    const std::string bad_version = RawHttpRequest(
        server.port(),
        "GET /v1/stream HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 12\r\n\r\n");
    CHECK(bad_version.find("HTTP/1.1 400 Bad Request") == 0);

    WsClient client;
    CHECK(client.Connect(server.port()));
    CHECK(client.SendRawFrame(9, "hi"));
    uint8_t opcode = 0;
    std::string payload;
    CHECK(client.ReadFrame(&opcode, &payload));
    CHECK_EQ_U(opcode, 10);
    CHECK_EQ_STR(payload, "hi");
    CHECK(client.SendText(SerializeJson(MakeObject({
        {"type", JsonValue::String("ping")},
        {"ts", JsonValue::Uint(42)},
    }))));
    JsonValue pong = ReadJson(&client);
    CHECK_EQ_STR(TypeOf(pong), "pong");
    CHECK_EQ_U(UintField(pong, "ts"), 42);

    CHECK(client.SendText(SerializeJson(
        MakeOpen("r-bad", {"transcript", "activity", "observation"}))));
    CHECK_EQ_STR(TypeOf(ReadJson(&client)), "opened");
    CHECK_EQ_STR(TypeOf(ReadJson(&client)), "input.credit");
    CHECK(client.SendBinary("short"));
    JsonValue error_message = ReadJson(&client);
    CHECK_EQ_STR(TypeOf(error_message), "error");
    CHECK_EQ_STR(StringField(error_message, "code"), "invalid_message");
    CHECK(!BoolField(error_message, "retryable"));
    ExpectClose(&client);
  }
  server.Stop();
  server_thread.join();
}

}  // namespace

int main() {
  TestHappyPathOverWebSocket();
  TestConcurrentStreamsAndCancel();
  TestDisconnectCleanupAndReconnect();
  TestHandshakeRejectionPingAndMalformedBinary();
  return 0;
}
