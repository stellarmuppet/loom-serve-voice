// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LOOM_SERVE_VOICE_SRC_MOONSHINE_BACKEND_H_
#define LOOM_SERVE_VOICE_SRC_MOONSHINE_BACKEND_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "stream_backend.h"

namespace loom_serve_voice {

struct MoonshineServiceImpl;

// Minimal continuing-input host for the upstream Loom native recognition
// stream service, backed by a Moonshine Streaming Tiny model package.
class MoonshineService : public MoonshineHost {
 public:
  struct Config {
    std::string model_path;  // Fetched model.json / card path.
    std::string preset = "streaming";
    std::string device_uri = "amdgpu://0";
    std::string pool_backing = "elastic";
    std::string memory_bytes;
    uint32_t workers = 8;
  };

  // Loads the model and prepares the native recognition stream service.
  // Returns nullptr with *error set on failure.
  static std::unique_ptr<MoonshineService> Create(const Config& config,
                                                  std::string* error);
  ~MoonshineService() override;

  MoonshineService(const MoonshineService&) = delete;
  MoonshineService& operator=(const MoonshineService&) = delete;

  bool AcceptsModel(std::string_view model) const override;
  uint32_t SupportedOutputs(const std::string& model) const override;
  std::unique_ptr<StreamBackend> OpenStream(
      const std::string& model, const MoonshineStreamRequest& request,
      bool* retryable, std::string* error) override;

 private:
  explicit MoonshineService(Config config);
  std::unique_ptr<MoonshineServiceImpl> impl_;
};

}  // namespace loom_serve_voice

#endif  // LOOM_SERVE_VOICE_SRC_MOONSHINE_BACKEND_H_
