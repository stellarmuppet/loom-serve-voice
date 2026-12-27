// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <sys/stat.h>

#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "loom/serve/voice/protocol.h"
#include "moonshine_backend.h"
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
      "Usage: %s [--host=HOST] [--port=PORT] [--moonshine-model=PATH]\n"
      "          [--moonshine-preset=PRESET] [--device=URI] [--workers=N]\n"
      "          [--pool-backing=elastic|fixed] [--memory-bytes=SIZE]\n"
      "  Runs the loom-serve-voice reference server (loom.stream.v1,\n"
      "  WebSocket path %s). The deterministic fixture backend (model\n"
      "  \"fixture\") is always available. With --moonshine-model=path to a\n"
      "  fetched Moonshine Streaming Tiny model.json, also serves the\n"
      "  native Loom continuing recognition stream as model \"moonshine\"\n"
      "  / \"moonshine-ai/moonshine-streaming-tiny\".\n"
      "  Media models must run on GPU 0 (default device amdgpu://0; no\n"
      "  GPU 1 / gpu-lock).\n",
      argv0, loom_serve_voice::kWsEndpointPath);
}

}  // namespace

int main(int argc, char** argv) {
  loom_serve_voice::VoiceServer::Options options;
  loom_serve_voice::MoonshineService::Config moonshine_config;
  bool enable_moonshine = false;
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
    if (arg.rfind("--moonshine-model=", 0) == 0) {
      moonshine_config.model_path = arg.substr(18);
      enable_moonshine = true;
      continue;
    }
    if (arg.rfind("--moonshine-preset=", 0) == 0) {
      moonshine_config.preset = arg.substr(19);
      continue;
    }
    if (arg.rfind("--device=", 0) == 0) {
      moonshine_config.device_uri = arg.substr(9);
      continue;
    }
    if (arg.rfind("--pool-backing=", 0) == 0) {
      moonshine_config.pool_backing = arg.substr(15);
      continue;
    }
    if (arg.rfind("--memory-bytes=", 0) == 0) {
      moonshine_config.memory_bytes = arg.substr(15);
      continue;
    }
    if (arg.rfind("--workers=", 0) == 0) {
      const std::string value = arg.substr(10);
      unsigned int workers = 0;
      const auto result =
          std::from_chars(value.data(), value.data() + value.size(), workers);
      if (result.ec != std::errc() ||
          result.ptr != value.data() + value.size() || workers == 0 ||
          workers > 1024) {
        std::fprintf(stderr, "invalid --workers value: %s\n", value.c_str());
        return 2;
      }
      moonshine_config.workers = workers;
      continue;
    }
    std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
    PrintUsage(argv[0]);
    return 2;
  }

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);
  std::signal(SIGPIPE, SIG_IGN);

  std::unique_ptr<loom_serve_voice::MoonshineService> moonshine_service;
  if (enable_moonshine) {
    if (moonshine_config.model_path.empty()) {
      std::fprintf(stderr, "--moonshine-model requires a path\n");
      return 2;
    }
    std::string model_path = moonshine_config.model_path;
    struct stat info{};
    if (stat(model_path.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
      if (!model_path.empty() && model_path.back() != '/') {
        model_path.push_back('/');
      }
      model_path += "model.json";
    }
    moonshine_config.model_path = model_path;
    std::string moonshine_error;
    std::fprintf(stderr,
                 "loom-serve-voice: loading moonshine model from %s "
                 "(device %s)\n",
                 model_path.c_str(), moonshine_config.device_uri.c_str());
    moonshine_service = loom_serve_voice::MoonshineService::Create(
        moonshine_config, &moonshine_error);
    if (!moonshine_service) {
      std::fprintf(stderr, "loom-serve-voice: moonshine model failed: %s\n",
                   moonshine_error.c_str());
      return 1;
    }
    options.moonshine = moonshine_service.get();
  }

  loom_serve_voice::VoiceServer server(options);
  std::string error;
  if (!server.Start(&error)) {
    std::fprintf(stderr, "loom-serve-voice: failed to start: %s\n",
                 error.c_str());
    return 1;
  }
  std::printf(
      "loom-serve-voice: listening on ws://%s:%u%s (protocol %s, models: "
      "fixture%s)\n",
      options.host.c_str(), static_cast<unsigned int>(server.port()),
      loom_serve_voice::kWsEndpointPath, loom_serve_voice::kWireProtocol,
      moonshine_service ? ", moonshine" : "");
  std::fflush(stdout);
  server.Run(&g_stop);
  return 0;
}
