// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "websocket.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "loom/serve/voice/protocol.h"
#include "session.h"

namespace loom_serve_voice {

namespace {

class Sha1 {
 public:
  Sha1() {
    h_[0] = 0x67452301u;
    h_[1] = 0xEFCDAB89u;
    h_[2] = 0x98BADCFEu;
    h_[3] = 0x10325476u;
    h_[4] = 0xC3D2E1F0u;
  }

  void Update(const uint8_t* data, size_t length) {
    total_ += length;
    size_t i = 0;
    if (buffer_length_ > 0) {
      while (i < length && buffer_length_ < 64) {
        buffer_[buffer_length_++] = data[i++];
      }
      if (buffer_length_ == 64) {
        Transform(buffer_);
        buffer_length_ = 0;
      }
    }
    while (i + 64 <= length) {
      Transform(data + i);
      i += 64;
    }
    while (i < length) {
      buffer_[buffer_length_++] = data[i++];
    }
  }

  void Final(uint8_t out[20]) {
    const uint64_t bit_length = total_ * 8u;
    const uint8_t pad = 0x80;
    Update(&pad, 1);
    const uint8_t zero = 0;
    while (buffer_length_ != 56) {
      Update(&zero, 1);
    }
    uint8_t length_bytes[8];
    for (int i = 0; i < 8; ++i) {
      length_bytes[7 - i] =
          static_cast<uint8_t>((bit_length >> (8 * i)) & 0xFFu);
    }
    Update(length_bytes, 8);
    for (int i = 0; i < 5; ++i) {
      out[4 * i] = static_cast<uint8_t>((h_[i] >> 24) & 0xFFu);
      out[4 * i + 1] = static_cast<uint8_t>((h_[i] >> 16) & 0xFFu);
      out[4 * i + 2] = static_cast<uint8_t>((h_[i] >> 8) & 0xFFu);
      out[4 * i + 3] = static_cast<uint8_t>(h_[i] & 0xFFu);
    }
  }

 private:
  static uint32_t Rotl(uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
  }

  void Transform(const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(block[4 * i]) << 24) |
             (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
             (static_cast<uint32_t>(block[4 * i + 2]) << 8) |
             static_cast<uint32_t>(block[4 * i + 3]);
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = Rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h_[0];
    uint32_t b = h_[1];
    uint32_t c = h_[2];
    uint32_t d = h_[3];
    uint32_t e = h_[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0;
      uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const uint32_t temp = Rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = Rotl(b, 30);
      b = a;
      a = temp;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
  }

  uint32_t h_[5]{};
  uint64_t total_ = 0;
  uint8_t buffer_[64]{};
  size_t buffer_length_ = 0;
};

std::string Base64Encode(const uint8_t* data, size_t length) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((length + 2) / 3) * 4);
  for (size_t i = 0; i < length; i += 3) {
    const uint32_t a = data[i];
    const uint32_t b = i + 1 < length ? data[i + 1] : 0;
    const uint32_t c = i + 2 < length ? data[i + 2] : 0;
    const uint32_t triple = (a << 16) | (b << 8) | c;
    out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
    out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
    out.push_back(i + 1 < length ? kAlphabet[(triple >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < length ? kAlphabet[triple & 0x3F] : '=');
  }
  return out;
}

std::string ToLower(std::string value) {
  std::transform(
      value.begin(), value.end(), value.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::string Trim(std::string value) {
  size_t begin = 0;
  while (begin < value.size() &&
         (value[begin] == ' ' || value[begin] == '\t')) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

bool HeaderContainsToken(const std::string& value, std::string_view token) {
  const std::string lower = ToLower(value);
  size_t start = 0;
  while (start <= lower.size()) {
    size_t comma = lower.find(',', start);
    if (comma == std::string::npos) {
      comma = lower.size();
    }
    const std::string item = Trim(lower.substr(start, comma - start));
    if (item == token) {
      return true;
    }
    if (comma == lower.size()) {
      break;
    }
    start = comma + 1;
  }
  return false;
}

std::string HttpErrorResponse(int status, const char* reason) {
  return "HTTP/1.1 " + std::to_string(status) + " " + reason +
         "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
}

}  // namespace

struct VoiceServerState {
  VoiceServer::Options options;
  std::atomic<uint64_t> next_stream_id{1};
  std::mutex clients_mutex;
  std::condition_variable clients_cv;
  std::set<int> client_fds;
  int active_handlers = 0;
};

std::string ComputeWebSocketAccept(std::string_view key) {
  static constexpr std::string_view kGuid =
      "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  Sha1 sha1;
  sha1.Update(reinterpret_cast<const uint8_t*>(key.data()), key.size());
  sha1.Update(reinterpret_cast<const uint8_t*>(kGuid.data()), kGuid.size());
  uint8_t digest[20];
  sha1.Final(digest);
  return Base64Encode(digest, sizeof(digest));
}

WebSocketConnection::WebSocketConnection(int fd, size_t max_message_bytes)
    : fd_(fd), max_message_bytes_(max_message_bytes) {}

WebSocketConnection::~WebSocketConnection() {
  if (fd_ >= 0) {
    close(fd_);
    fd_ = -1;
  }
}

bool WebSocketConnection::ReadMore() {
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
    if (result == 0) {
      return false;
    }
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
}

bool WebSocketConnection::ReadExact(char* dst, size_t count) {
  size_t offset = 0;
  while (offset < count) {
    if (buffer_.empty() && !ReadMore()) {
      return false;
    }
    const size_t take = std::min(count - offset, buffer_.size());
    std::memcpy(dst + offset, buffer_.data(), take);
    buffer_.erase(0, take);
    offset += take;
  }
  return true;
}

bool WebSocketConnection::WriteAll(const char* data, size_t count) {
  if (fd_ < 0) {
    return false;
  }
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
    failed_ = true;
    return false;
  }
  return true;
}

bool WebSocketConnection::SendFrame(uint8_t opcode,
                                    const std::string& payload) {
  if (failed_ || fd_ < 0) {
    return false;
  }
  std::string frame;
  frame.reserve(payload.size() + 10);
  frame.push_back(static_cast<char>(0x80u | opcode));
  const uint64_t length = payload.size();
  if (length <= 125) {
    frame.push_back(static_cast<char>(length));
  } else if (length <= 0xFFFF) {
    frame.push_back(static_cast<char>(126));
    frame.push_back(static_cast<char>((length >> 8) & 0xFF));
    frame.push_back(static_cast<char>(length & 0xFF));
  } else {
    frame.push_back(static_cast<char>(127));
    for (int i = 7; i >= 0; --i) {
      frame.push_back(static_cast<char>((length >> (8 * i)) & 0xFF));
    }
  }
  frame.append(payload);
  return WriteAll(frame.data(), frame.size());
}

bool WebSocketConnection::SendText(const std::string& text) {
  return SendFrame(1, text);
}

bool WebSocketConnection::SendBinary(const std::string& data) {
  return SendFrame(2, data);
}

bool WebSocketConnection::SendClose(uint16_t code, const std::string& reason) {
  if (close_sent_ || fd_ < 0) {
    return true;
  }
  std::string payload;
  payload.push_back(static_cast<char>((code >> 8) & 0xFF));
  payload.push_back(static_cast<char>(code & 0xFF));
  const size_t reason_size = std::min<size_t>(reason.size(), 123);
  payload.append(reason.data(), reason_size);
  close_sent_ = true;
  return SendFrame(8, payload);
}

void WebSocketConnection::ShutdownWrite() {
  if (fd_ >= 0) {
    shutdown(fd_, SHUT_WR);
  }
}

bool WebSocketConnection::ProtocolError(const char* message) {
  SendClose(1002, message);
  failed_ = true;
  return false;
}

bool WebSocketConnection::AcceptHandshake() {
  std::string headers;
  while (true) {
    const size_t end = buffer_.find("\r\n\r\n");
    if (end != std::string::npos) {
      const size_t header_end = end + 4;
      headers = buffer_.substr(0, header_end);
      buffer_.erase(0, header_end);
      break;
    }
    if (buffer_.size() > 16384) {
      const std::string response =
          HttpErrorResponse(431, "Request Header Fields Too Large");
      WriteAll(response.data(), response.size());
      return false;
    }
    if (!ReadMore()) {
      return false;
    }
  }

  std::vector<std::string> lines;
  size_t start = 0;
  while (start < headers.size()) {
    size_t line_end = headers.find("\r\n", start);
    if (line_end == std::string::npos) {
      line_end = headers.size();
    }
    if (line_end > start) {
      lines.push_back(headers.substr(start, line_end - start));
    }
    if (line_end == headers.size()) {
      break;
    }
    start = line_end + 2;
  }
  if (lines.empty()) {
    const std::string response = HttpErrorResponse(400, "Bad Request");
    WriteAll(response.data(), response.size());
    return false;
  }
  const std::string& request_line = lines[0];
  const size_t first_space = request_line.find(' ');
  const size_t second_space = first_space == std::string::npos
                                  ? std::string::npos
                                  : request_line.find(' ', first_space + 1);
  if (first_space == std::string::npos || second_space == std::string::npos) {
    const std::string response = HttpErrorResponse(400, "Bad Request");
    WriteAll(response.data(), response.size());
    return false;
  }
  const std::string method = request_line.substr(0, first_space);
  const std::string target =
      request_line.substr(first_space + 1, second_space - first_space - 1);

  std::vector<std::pair<std::string, std::string>> header_fields;
  for (size_t i = 1; i < lines.size(); ++i) {
    const size_t colon = lines[i].find(':');
    if (colon == std::string::npos) {
      continue;
    }
    header_fields.emplace_back(ToLower(Trim(lines[i].substr(0, colon))),
                               Trim(lines[i].substr(colon + 1)));
  }
  auto header_value = [&](std::string_view name) -> const std::string* {
    for (const auto& field : header_fields) {
      if (field.first == name) {
        return &field.second;
      }
    }
    return nullptr;
  };

  const std::string path = target.substr(0, target.find('?', 0));
  if (method != "GET" || path != kWsEndpointPath) {
    const std::string response = HttpErrorResponse(404, "Not Found");
    WriteAll(response.data(), response.size());
    return false;
  }
  const std::string* upgrade = header_value("upgrade");
  const std::string* connection = header_value("connection");
  const std::string* version = header_value("sec-websocket-version");
  const std::string* key = header_value("sec-websocket-key");
  if (upgrade == nullptr || !HeaderContainsToken(*upgrade, "websocket") ||
      connection == nullptr || !HeaderContainsToken(*connection, "upgrade") ||
      version == nullptr || *version != "13" || key == nullptr ||
      key->empty() || key->size() > 256) {
    const std::string response = HttpErrorResponse(400, "Bad Request");
    WriteAll(response.data(), response.size());
    return false;
  }
  const std::string accept = ComputeWebSocketAccept(*key);
  const std::string response =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: " +
      accept + "\r\n\r\n";
  return WriteAll(response.data(), response.size());
}

bool WebSocketConnection::ReadMessage(WsMessage* out) {
  if (failed_) {
    return false;
  }
  bool fragmenting = false;
  uint8_t data_opcode = 0;
  out->data.clear();
  while (true) {
    uint8_t header[2];
    if (!ReadExact(reinterpret_cast<char*>(header), sizeof(header))) {
      failed_ = true;
      return false;
    }
    const bool fin = (header[0] & 0x80u) != 0;
    const uint8_t rsv = header[0] & 0x70u;
    const uint8_t opcode = header[0] & 0x0Fu;
    const bool masked = (header[1] & 0x80u) != 0;
    uint64_t length = header[1] & 0x7Fu;
    if (rsv != 0) {
      return ProtocolError("reserved bits set");
    }
    if (!masked) {
      return ProtocolError("client frame is not masked");
    }
    if (length == 126) {
      uint8_t extended[2];
      if (!ReadExact(reinterpret_cast<char*>(extended), sizeof(extended))) {
        failed_ = true;
        return false;
      }
      length = (static_cast<uint64_t>(extended[0]) << 8) | extended[1];
      if (length < 126) {
        return ProtocolError("non-canonical extended length");
      }
    } else if (length == 127) {
      uint8_t extended[8];
      if (!ReadExact(reinterpret_cast<char*>(extended), sizeof(extended))) {
        failed_ = true;
        return false;
      }
      if ((extended[0] & 0x80u) != 0) {
        return ProtocolError("invalid 64-bit length");
      }
      length = 0;
      for (int i = 0; i < 8; ++i) {
        length = (length << 8) | extended[i];
      }
      if (length <= 0xFFFF) {
        return ProtocolError("non-canonical extended length");
      }
    }
    const bool is_control = (opcode & 0x08u) != 0;
    if (is_control) {
      if (!fin || length > 125) {
        return ProtocolError("invalid control frame");
      }
    } else {
      const bool continuation = opcode == 0;
      if ((opcode != 0 && opcode != 1 && opcode != 2)) {
        return ProtocolError("unknown data opcode");
      }
      if (continuation && !fragmenting) {
        return ProtocolError("unexpected continuation frame");
      }
      if (!continuation && fragmenting) {
        return ProtocolError("new data frame during fragmented message");
      }
      if (!continuation && !fin && opcode == 0) {
        return ProtocolError("invalid continuation state");
      }
      const size_t existing = continuation ? out->data.size() : 0;
      if (length > max_message_bytes_ ||
          existing > max_message_bytes_ - static_cast<size_t>(length)) {
        SendClose(1009, "message too big");
        failed_ = true;
        return false;
      }
    }
    uint8_t mask[4];
    if (!ReadExact(reinterpret_cast<char*>(mask), sizeof(mask))) {
      failed_ = true;
      return false;
    }
    std::string payload;
    payload.resize(static_cast<size_t>(length));
    if (length > 0 && !ReadExact(payload.data(), static_cast<size_t>(length))) {
      failed_ = true;
      return false;
    }
    for (size_t i = 0; i < payload.size(); ++i) {
      payload[i] =
          static_cast<char>(static_cast<uint8_t>(payload[i]) ^ mask[i % 4]);
    }
    if (is_control) {
      if (opcode == 9) {
        if (!SendFrame(10, payload)) {
          failed_ = true;
          return false;
        }
        continue;
      }
      if (opcode == 10) {
        continue;
      }
      if (opcode == 8) {
        if (!close_sent_) {
          SendFrame(8, payload);
          close_sent_ = true;
        }
        failed_ = true;
        return false;
      }
      return ProtocolError("unknown control opcode");
    }
    if (opcode == 0) {
      out->data.append(payload);
      if (fin) {
        out->kind = data_opcode == 1 ? WsMessage::Kind::kText
                                     : WsMessage::Kind::kBinary;
        return true;
      }
      continue;
    }
    if (!fin) {
      fragmenting = true;
      data_opcode = opcode;
      out->data = std::move(payload);
      continue;
    }
    out->kind = opcode == 1 ? WsMessage::Kind::kText : WsMessage::Kind::kBinary;
    out->data = std::move(payload);
    return true;
  }
}

VoiceServer::VoiceServer(Options options)
    : state_(std::make_shared<VoiceServerState>()) {
  state_->options = std::move(options);
}

VoiceServer::~VoiceServer() { Stop(); }

bool VoiceServer::Start(std::string* error) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    if (error != nullptr) {
      *error = std::string("socket failed: ") + std::strerror(errno);
    }
    return false;
  }
  int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(state_->options.port);
  if (inet_pton(AF_INET, state_->options.host.c_str(), &address.sin_addr) !=
      1) {
    if (error != nullptr) {
      *error = "invalid IPv4 host '" + state_->options.host + "'";
    }
    close(fd);
    return false;
  }
  if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    if (error != nullptr) {
      *error = std::string("bind failed: ") + std::strerror(errno);
    }
    close(fd);
    return false;
  }
  if (listen(fd, 64) != 0) {
    if (error != nullptr) {
      *error = std::string("listen failed: ") + std::strerror(errno);
    }
    close(fd);
    return false;
  }
  sockaddr_in bound{};
  socklen_t bound_length = sizeof(bound);
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &bound_length) !=
      0) {
    if (error != nullptr) {
      *error = std::string("getsockname failed: ") + std::strerror(errno);
    }
    close(fd);
    return false;
  }
  bound_port_ = ntohs(bound.sin_port);
  stopping_.store(false);
  listen_fd_.store(fd);
  return true;
}

void VoiceServer::Stop() {
  stopping_.store(true);
  const int fd = listen_fd_.exchange(-1);
  if (fd >= 0) {
    shutdown(fd, SHUT_RDWR);
    close(fd);
  }
  if (state_) {
    std::unique_lock<std::mutex> lock(state_->clients_mutex);
    for (const int client_fd : state_->client_fds) {
      shutdown(client_fd, SHUT_RDWR);
    }
    state_->clients_cv.wait_for(lock, std::chrono::seconds(5),
                                [&]() { return state_->active_handlers == 0; });
  }
}

void VoiceServer::Run(volatile sig_atomic_t* stop_flag) {
  while (!stopping_.load() && (stop_flag == nullptr || *stop_flag == 0)) {
    const int fd = listen_fd_.load();
    if (fd < 0) {
      break;
    }
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int poll_result = poll(&pfd, 1, 100);
    if (poll_result < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (poll_result == 0) {
      continue;
    }
    if ((pfd.revents & POLLIN) != 0) {
      const int client = accept(fd, nullptr, nullptr);
      if (client < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (stopping_.load()) {
          break;
        }
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(state_->clients_mutex);
        state_->client_fds.insert(client);
        ++state_->active_handlers;
      }
      std::thread([state = state_, client]() {
        struct ActiveGuard {
          std::shared_ptr<VoiceServerState> state;
          int fd;
          ~ActiveGuard() {
            {
              std::lock_guard<std::mutex> lock(state->clients_mutex);
              state->client_fds.erase(fd);
              --state->active_handlers;
            }
            state->clients_cv.notify_all();
          }
        } guard{state, client};
        int no_delay = 1;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &no_delay,
                   sizeof(no_delay));
        WebSocketConnection ws(client, state->options.max_message_bytes);
        if (!ws.AcceptHandshake()) {
          return;
        }
        class Callbacks : public SessionCallbacks {
         public:
          explicit Callbacks(WebSocketConnection* connection)
              : ws(connection) {}
          bool SendText(const std::string& message) override {
            return ws->SendText(message);
          }
          void RequestClose() override {}
          WebSocketConnection* ws;
        };
        Callbacks callbacks(&ws);
        const std::string stream_id =
            "s-" + std::to_string(state->next_stream_id.fetch_add(1));
        StreamSession session(&callbacks, stream_id, state->options.fixture,
                              state->options.moonshine);
        bool peer_closed = false;
        while (!session.terminal()) {
          WsMessage message;
          if (!ws.ReadMessage(&message)) {
            peer_closed = true;
            session.OnDisconnect();
            break;
          }
          if (message.kind == WsMessage::Kind::kText) {
            session.HandleText(message.data);
          } else {
            session.HandleBinary(message.data);
          }
        }
        if (session.terminal() && !peer_closed) {
          ws.SendClose(1000, "stream ended");
          ws.ShutdownWrite();
        }
      }).detach();
    } else if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      if (stopping_.load() || (pfd.revents & POLLNVAL) != 0) {
        break;
      }
    }
  }
  if (stop_flag != nullptr && *stop_flag != 0) {
    stopping_.store(true);
  }
  const int fd = listen_fd_.exchange(-1);
  if (fd >= 0) {
    shutdown(fd, SHUT_RDWR);
    close(fd);
  }
}

}  // namespace loom_serve_voice
