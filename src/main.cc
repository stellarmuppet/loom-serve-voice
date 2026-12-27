// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "loom/serve/voice/protocol.h"
#include "websocket.h"

namespace {

volatile sig_atomic_t g_stop = 0;

void HandleSignal(int) { g_stop = 1; }

bool ParsePort(const char* text, uint16_t* out) {
  const size_t length = std::strlen(text);
  unsigned int value = 0;
  const auto result = std::from_chars(text, text + length, value);
  if (result.ec != std::errc() || result.ptr != text + length ||
      value > 65535u) {
    return false;
  }
  *out = static_cast<uint16_t>(value);
  return true;
}

void PrintUsage(const char* argv0) {
  std::fprintf(
      stderr,
      "Usage: %s [--host=HOST] [--port=PORT]\n"
      "  Runs the loom-serve-voice reference server (loom.stream.v1,\n"
      "  WebSocket path %s, fixture backend) on loopback by default.\n",
      argv0, loom_serve_voice::kWsEndpointPath);
}

}  // namespace

int main(int argc, char** argv) {
  loom_serve_voice::VoiceServer::Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      PrintUsage(argv[0]);
      return 0;
    }
    if (arg.rfind("--host=", 0) == 0) {
      options.host = arg.substr(7);
      continue;
    }
    if (arg.rfind("--port=", 0) == 0) {
      if (!ParsePort(arg.c_str() + 7, &options.port)) {
        std::fprintf(stderr, "invalid --port value: %s\n", arg.c_str() + 7);
        return 2;
      }
      continue;
    }
    std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
    PrintUsage(argv[0]);
    return 2;
  }

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);
  std::signal(SIGPIPE, SIG_IGN);

  loom_serve_voice::VoiceServer server(options);
  std::string error;
  if (!server.Start(&error)) {
    std::fprintf(stderr, "loom-serve-voice: failed to start: %s\n",
                 error.c_str());
    return 1;
  }
  std::printf(
      "loom-serve-voice: listening on ws://%s:%u%s (protocol %s, model "
      "fixture)\n",
      options.host.c_str(), static_cast<unsigned int>(server.port()),
      loom_serve_voice::kWsEndpointPath, loom_serve_voice::kWireProtocol);
  std::fflush(stdout);
  server.Run(&g_stop);
  return 0;
}
