// Copyright 2026 The loom-serve-voice Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "moonshine_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "iree/base/status.h"
#include "iree/tooling/device_util.h"
#include "loom/runtime/device/device.h"
#include "loom/runtime/host/host.h"
#include "loom/serve/server/configuration.h"
#include "loom/serve/server/device_configuration.h"
#include "loom/serve/service/recognition/events.h"
#include "loom/serve/service/recognition/model.h"
#include "loom/serve/service/recognition/request.h"
#include "loom/serve/service/recognition/stream.h"
#include "loom/serve/service/recognition/transcript.h"
#include "loom/service/kind.h"
#include "loom/tools/loom-serve/options.h"
#include "loomc/target/amdgpu/iree_hal.h"
#include "loomc/target/configured.h"
#include "loomc/target/cpu/iree_hal.h"
#include "stream_backend.h"

namespace loom_serve_voice {

namespace {

constexpr uint64_t kMoonshineMaxUnackedEvents = 64;
constexpr uint64_t kMaxFlushFramesPerWrite = 65536;

std::string DescribeStatus(iree_status_t status) {
  std::string result = iree_status_code_string(iree_status_code(status));
  char buffer[512];
  iree_host_size_t length = 0;
  const bool formatted =
      iree_status_format(status, sizeof(buffer), buffer, &length);
  if (length > 0) {
    const size_t count = std::min<size_t>(length, sizeof(buffer));
    if (formatted) {
      return std::string(buffer, count);
    }
    result += ": ";
    result.append(buffer, count);
  }
  return result;
}

double NsToMs(uint64_t ns) { return static_cast<double>(ns) / 1000000.0; }

}  // namespace

struct MoonshineServiceImpl {
  MoonshineService::Config config;
  iree_allocator_t allocator = iree_allocator_system();

  bool has_model_config = false;
  loom_serve_model_configuration_t model_config{};
  bool has_resolved_config = false;
  loom_serve_model_configuration_t resolved_config{};
  bool has_devices = false;
  loom_serve_device_configuration_t devices{};

  loom_runtime_host_t* host = nullptr;
  loom_runtime_device_group_t* group = nullptr;
  iree_hal_profiling_from_flags_t* profiling = nullptr;
  loom_runtime_device_t* device = nullptr;
  loom_runtime_pool_t* pool = nullptr;
  loom_serve_recognition_model_t* model = nullptr;
  loom_serve_recognition_stream_service_t* service = nullptr;
  loom_serve_recognition_generator_t generator{};
  std::string model_id;

  std::mutex mutex;
  std::condition_variable cv;
  std::atomic<uint64_t> wake_epoch{0};

  ~MoonshineServiceImpl() { Shutdown(); }

  static void OnWake(void* user_data) {
    auto* impl = static_cast<MoonshineServiceImpl*>(user_data);
    impl->wake_epoch.fetch_add(1, std::memory_order_release);
    impl->cv.notify_all();
  }

  void WaitForWake(uint64_t epoch) {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
      return wake_epoch.load(std::memory_order_acquire) != epoch;
    });
  }

  bool Initialize(std::string* error);
  void Shutdown();
  // Advances the serialized native service owner turn so closed/cancelled
  // stream rows retire promptly (caller holds |mutex|).
  void PumpServiceLocked() {
    if (service == nullptr) {
      return;
    }
    for (int step = 0; step < 4; ++step) {
      if (group != nullptr) {
        iree_status_t status = loom_runtime_device_group_advance(group);
        if (!iree_status_is_ok(status)) {
          iree_status_free(status);
          return;
        }
      }
      bool progress = false;
      iree_status_t status = loom_serve_recognition_stream_service_advance(
          service, /*stopping=*/false, &progress);
      if (!iree_status_is_ok(status)) {
        iree_status_free(status);
        return;
      }
      if (!progress) {
        break;
      }
    }
  }
};

namespace {

class MoonshineStream : public StreamBackend {
 public:
  MoonshineStream(MoonshineServiceImpl* impl,
                  loom_serve_recognition_stream_t* stream,
                  const StreamGeometry& geometry, const StreamLimits& limits,
                  uint32_t output_mask)
      : impl_(impl),
        stream_(stream),
        geometry_(geometry),
        limits_(limits),
        output_mask_(output_mask) {}

  ~MoonshineStream() override { Cancel(); }

  const StreamGeometry& geometry() const override { return geometry_; }
  const StreamLimits& limits() const override { return limits_; }
  uint32_t supported_outputs() const override { return kOutputTranscript; }

  void InitializeLocked() {
    if (stream_ != nullptr) {
      last_credit_ =
          static_cast<uint64_t>(loom_serve_recognition_stream_credit(stream_));
    }
  }

  void Write(const std::vector<int16_t>& samples,
             uint64_t frame_count) override {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (fatal_ || cancelled_ || stream_ == nullptr) {
      return;
    }
    pending_samples_.reserve(pending_samples_.size() +
                             static_cast<size_t>(frame_count));
    for (uint64_t i = 0; i < frame_count; ++i) {
      pending_samples_.push_back(
          static_cast<float>(samples[static_cast<size_t>(i)]) / 32768.0f);
    }
    wire_accepted_frames_ += frame_count;
    FlushPendingLocked();
  }

  void Finish() override {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (fatal_ || cancelled_ || stream_ == nullptr) {
      return;
    }
    finished_ = true;
    FlushPendingLocked();
    if (fatal_) {
      return;
    }
    if (!pending_samples_.empty()) {
      SetFatalMessageLocked(
          "native recognition stream credit did not accept all frames "
          "before EOF",
          nullptr);
      return;
    }
    loom_serve_recognition_stream_finish(stream_);
  }

  bool Advance(uint64_t max_events, BackendOutput* output) override {
    if (cancelled_) {
      return false;
    }
    int stalled_after_eof = 0;
    while (true) {
      if (fatal_) {
        output->fatal = true;
        output->error = fatal_error_;
        return false;
      }
      const uint64_t epoch = impl_->wake_epoch.load(std::memory_order_acquire);
      bool has_output = false;
      bool advance_progress = false;
      bool waiting_for_input = false;
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (cancelled_) {
          return false;
        }
        if (fatal_) {
          output->fatal = true;
          output->error = fatal_error_;
          return false;
        }
        if (stream_ == nullptr) {
          complete_ = true;
          return false;
        }
        FlushPendingLocked();
        if (fatal_) {
          output->fatal = true;
          output->error = fatal_error_;
          return false;
        }
        const size_t before_events = output->events.size();
        const uint64_t before_consumed = output->consumed_frames;
        PullEventsLocked(max_events - output->events.size(), output);
        UpdateConsumedLocked(output);
        if (output->events.size() > before_events ||
            output->consumed_frames > before_consumed) {
          has_output = true;
        }
        if (!has_output) {
          iree_status_t status =
              loom_runtime_device_group_advance(impl_->group);
          if (!iree_status_is_ok(status)) {
            SetFatalLocked(status, output);
            return false;
          }
          status = loom_serve_recognition_stream_service_advance(
              impl_->service, /*stopping=*/false, &advance_progress);
          if (!iree_status_is_ok(status)) {
            SetFatalLocked(status, output);
            return false;
          }
          PullEventsLocked(max_events - output->events.size(), output);
          UpdateConsumedLocked(output);
          if (output->events.size() > before_events ||
              output->consumed_frames > before_consumed) {
            has_output = true;
          }
        }
        if (stream_ != nullptr &&
            loom_serve_recognition_stream_is_complete(stream_)) {
          if (!terminal_checked_) {
            terminal_checked_ = true;
            iree_status_t terminal =
                loom_serve_recognition_stream_status(stream_);
            if (!iree_status_is_ok(terminal)) {
              SetFatalLocked(terminal, output);
              return false;
            }
            const loom_serve_recognition_stream_statistics_t* statistics =
                loom_serve_recognition_stream_statistics(stream_);
            if (statistics != nullptr) {
              native_stats_ = *statistics;
              has_native_stats_ = true;
            }
            complete_ = true;
          }
        }
        if (has_output) {
          return true;
        }
        if (complete_) {
          return false;
        }
        if (!advance_progress) {
          const bool pending =
              loom_serve_recognition_stream_service_is_pending(
                  impl_->service) ||
              loom_runtime_device_group_is_pending(impl_->group);
          if (!pending && !finished_) {
            waiting_for_input = true;
          }
          if (!pending && finished_) {
            ++stalled_after_eof;
            if (stalled_after_eof > 50) {
              SetFatalMessageLocked(
                  "native recognition stream stalled after EOF", output);
              return false;
            }
          }
        }
      }
      if (waiting_for_input) {
        return false;
      }
      if (advance_progress) {
        continue;
      }
      std::unique_lock<std::mutex> wait_lock(impl_->mutex);
      impl_->cv.wait_for(wait_lock, std::chrono::milliseconds(100), [&]() {
        return impl_->wake_epoch.load(std::memory_order_acquire) != epoch;
      });
    }
  }

  bool done() const override { return complete_ && !fatal_ && !cancelled_; }

  void Cancel() override {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (cancelled_) {
      return;
    }
    cancelled_ = true;
    pending_samples_.clear();
    if (stream_ != nullptr) {
      loom_serve_recognition_stream_close(stream_);
      stream_ = nullptr;
      impl_->PumpServiceLocked();
    }
  }

  void AugmentStatistics(
      std::vector<std::pair<std::string, JsonValue>>* stats) override {
    if (!has_native_stats_ && !cancelled_ && !fatal_ && stream_ != nullptr) {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (stream_ != nullptr &&
          loom_serve_recognition_stream_is_complete(stream_)) {
        const loom_serve_recognition_stream_statistics_t* native =
            loom_serve_recognition_stream_statistics(stream_);
        if (native != nullptr) {
          native_stats_ = *native;
          has_native_stats_ = true;
        }
      }
    }
    if (!has_native_stats_) {
      return;
    }
    const loom_serve_recognition_stream_statistics_t& s = native_stats_;
    SetStatField(stats, "event_count", JsonValue::Uint(s.event_count));
    SetStatField(stats, "transcript_event_count",
                 JsonValue::Uint(s.transcript_event_count));
    SetStatField(stats, "transcript_segment_count",
                 JsonValue::Uint(s.transcript_segment_count));
    SetStatField(stats, "transcript_bytes",
                 JsonValue::Uint(s.transcript_bytes));
    SetStatField(stats, "has_first_transcript",
                 JsonValue::Bool(s.has_first_transcript));
    SetStatField(stats, "first_transcript_ms",
                 JsonValue::Double(NsToMs(s.first_transcript_ns)));
    SetStatField(stats, "has_recognition_complete",
                 JsonValue::Bool(s.has_recognition_complete));
    SetStatField(stats, "recognition_complete_ms",
                 JsonValue::Double(NsToMs(s.recognition_complete_ns)));
    SetStatField(stats, "service_ms", JsonValue::Double(NsToMs(s.service_ns)));
    SetStatField(stats, "stream_complete_ms",
                 JsonValue::Double(NsToMs(s.stream_complete_ns)));
    SetStatField(stats, "output_wait_ms",
                 JsonValue::Double(NsToMs(s.output_wait_ns)));
    SetStatField(stats, "input_wait_ms",
                 JsonValue::Double(NsToMs(s.input_wait_ns)));
    SetStatField(stats, "batch_count", JsonValue::Uint(s.batch_count));
    SetStatField(stats, "batch_size_sum", JsonValue::Uint(s.batch_size_sum));
    SetStatField(stats, "batch_size_min", JsonValue::Uint(s.batch_size_min));
    SetStatField(stats, "batch_size_max", JsonValue::Uint(s.batch_size_max));
    SetStatField(stats, "native_queue_ms",
                 JsonValue::Double(NsToMs(s.queue_ns)));
    SetStatField(stats, "native_prepare_ms",
                 JsonValue::Double(NsToMs(s.prepare_ns)));
    SetStatField(stats, "native_admission_ms",
                 JsonValue::Double(NsToMs(s.admission_ns)));
    SetStatField(stats, "native_input_wait_ms",
                 JsonValue::Double(NsToMs(s.input_wait_ns)));
    SetStatField(stats, "native_batch_prepare_ms",
                 JsonValue::Double(NsToMs(s.batch_prepare_ns)));
    SetStatField(stats, "native_submit_ms",
                 JsonValue::Double(NsToMs(s.submit_ns)));
    SetStatField(stats, "native_completion_wait_ms",
                 JsonValue::Double(NsToMs(s.completion_wait_ns)));
    SetStatField(stats, "native_collect_ms",
                 JsonValue::Double(NsToMs(s.collect_ns)));
    SetStatField(stats, "native_output_wait_ms",
                 JsonValue::Double(NsToMs(s.output_wait_ns)));
    SetStatField(stats, "native_release_ms",
                 JsonValue::Double(NsToMs(s.release_ns)));
  }

 private:
  void SetFatalMessageLocked(const std::string& message, BackendOutput* out) {
    fatal_ = true;
    fatal_error_ = message;
    if (out != nullptr) {
      out->fatal = true;
      out->error = fatal_error_;
    }
  }

  void SetFatalLocked(iree_status_t status, BackendOutput* out) {
    std::string message = DescribeStatus(status);
    iree_status_free(status);
    SetFatalMessageLocked(message, out);
  }

  void PullEventsLocked(size_t max_events, BackendOutput* output) {
    while (output->events.size() < max_events && stream_ != nullptr) {
      const loom_serve_recognition_event_t* event =
          loom_serve_recognition_stream_peek(stream_);
      if (event == nullptr) {
        break;
      }
      StreamEvent translated;
      if (event->kind == LOOM_SERVE_RECOGNITION_EVENT_TRANSCRIPT) {
        translated.kind = StreamEventKind::kTranscript;
        translated.segment_id = event->transcript.segment;
        translated.revision = event->transcript.revision;
        translated.final = (event->transcript.flags &
                            LOOM_SERVE_RECOGNITION_TRANSCRIPT_FINAL) != 0;
        translated.text.assign(event->transcript.text.data,
                               event->transcript.text.size);
        translated.has_frames = true;
        translated.begin_frame = event->transcript.begin;
        translated.end_frame = event->transcript.end;
      } else if (event->kind == LOOM_SERVE_RECOGNITION_EVENT_ACTIVITY) {
        translated.kind = StreamEventKind::kActivity;
        translated.begin_frame = event->activity.begin;
        translated.end_frame = event->activity.end;
        translated.speech_probability = event->activity.speech_probability;
      } else {
        SetFatalMessageLocked("unknown native recognition event kind", nullptr);
        break;
      }
      output->events.push_back(std::move(translated));
      loom_serve_recognition_stream_consume(stream_);
    }
  }

  void FlushPendingLocked() {
    if (stream_ == nullptr || pending_samples_.empty() || fatal_ ||
        cancelled_) {
      return;
    }
    while (!pending_samples_.empty() && !fatal_) {
      const uint64_t credit_before =
          static_cast<uint64_t>(loom_serve_recognition_stream_credit(stream_));
      if (credit_before > last_credit_) {
        unreported_consumed_ += credit_before - last_credit_;
      }
      last_credit_ = credit_before;
      if (credit_before == 0) {
        break;
      }
      uint64_t frames = static_cast<uint64_t>(pending_samples_.size());
      frames = std::min<uint64_t>(frames, credit_before);
      frames = std::min<uint64_t>(frames, kMaxFlushFramesPerWrite);
      if (frames == 0) {
        break;
      }
      std::string bytes(static_cast<size_t>(frames) * 4, '\0');
      for (uint64_t i = 0; i < frames; ++i) {
        const float sample = pending_samples_[static_cast<size_t>(i)];
        uint32_t bits = 0;
        std::memcpy(&bits, &sample, sizeof(bits));
        bytes[4 * i] = static_cast<char>(bits & 0xFF);
        bytes[4 * i + 1] = static_cast<char>((bits >> 8) & 0xFF);
        bytes[4 * i + 2] = static_cast<char>((bits >> 16) & 0xFF);
        bytes[4 * i + 3] = static_cast<char>((bits >> 24) & 0xFF);
      }
      iree_host_size_t accepted = 0;
      iree_status_t status = loom_serve_recognition_stream_write(
          stream_, iree_make_const_byte_span(bytes.data(), bytes.size()),
          &accepted);
      if (!iree_status_is_ok(status)) {
        SetFatalLocked(status, nullptr);
        break;
      }
      if (accepted > frames) {
        accepted = frames;
      }
      if (accepted == 0) {
        break;
      }
      pending_samples_.erase(
          pending_samples_.begin(),
          pending_samples_.begin() + static_cast<ptrdiff_t>(accepted));
      written_to_native_frames_ += accepted;
      const uint64_t credit_after =
          static_cast<uint64_t>(loom_serve_recognition_stream_credit(stream_));
      const int64_t delta = static_cast<int64_t>(credit_after) -
                            static_cast<int64_t>(credit_before) +
                            static_cast<int64_t>(accepted);
      if (delta > 0) {
        unreported_consumed_ += static_cast<uint64_t>(delta);
      }
      last_credit_ = credit_after;
    }
  }

  void UpdateConsumedLocked(BackendOutput* output) {
    if (stream_ == nullptr) {
      return;
    }
    if (finished_) {
      const uint64_t target = wire_accepted_frames_;
      if (target > reported_consumed_frames_) {
        output->consumed_frames += target - reported_consumed_frames_;
        reported_consumed_frames_ = target;
      }
      unreported_consumed_ = 0;
      return;
    }
    const uint64_t credit =
        static_cast<uint64_t>(loom_serve_recognition_stream_credit(stream_));
    if (credit > last_credit_) {
      unreported_consumed_ += credit - last_credit_;
    }
    last_credit_ = credit;
    if (unreported_consumed_ > 0) {
      output->consumed_frames += unreported_consumed_;
      reported_consumed_frames_ += unreported_consumed_;
      unreported_consumed_ = 0;
    }
  }

  MoonshineServiceImpl* impl_ = nullptr;
  loom_serve_recognition_stream_t* stream_ = nullptr;
  StreamGeometry geometry_;
  StreamLimits limits_;
  uint32_t output_mask_ = 0;
  std::vector<float> pending_samples_;
  uint64_t wire_accepted_frames_ = 0;
  uint64_t written_to_native_frames_ = 0;
  uint64_t reported_consumed_frames_ = 0;
  uint64_t unreported_consumed_ = 0;
  uint64_t last_credit_ = 0;
  bool finished_ = false;
  bool complete_ = false;
  bool terminal_checked_ = false;
  bool cancelled_ = false;
  bool fatal_ = false;
  std::string fatal_error_;
  bool has_native_stats_ = false;
  loom_serve_recognition_stream_statistics_t native_stats_{};
};

}  // namespace

bool MoonshineServiceImpl::Initialize(std::string* error) {
  auto set_error = [&](const std::string& message) {
    if (error != nullptr) {
      *error = message;
    }
  };
  if (config.workers == 0) {
    set_error("workers must be positive");
    return false;
  }
  if (config.model_path.empty()) {
    set_error("moonshine model path is empty");
    return false;
  }
  const iree_string_view_t model_path =
      iree_make_cstring_view(config.model_path.c_str());
  const iree_string_view_t preset =
      iree_make_cstring_view(config.preset.c_str());
  iree_status_t status = loom_serve_model_configuration_load(
      model_path, preset, allocator, &model_config);
  if (!iree_status_is_ok(status)) {
    set_error("failed to load model configuration: " + DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  has_model_config = true;
  status = loom_serve_model_configuration_resolve(&model_config, allocator,
                                                  &resolved_config);
  if (!iree_status_is_ok(status)) {
    set_error("failed to resolve model configuration: " +
              DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  has_resolved_config = true;
  if (resolved_config.kind != LOOM_SERVICE_KIND_RECOGNITION) {
    set_error("model configuration is not a recognition deployment");
    return false;
  }

  static const loomc_iree_hal_target_provider_t* const kProviders[] = {
      loomc_cpu_iree_hal_target_provider(),
      loomc_amdgpu_iree_hal_target_provider(),
  };
  loom_runtime_compiler_options_t compiler_options{};
  compiler_options.target_environment_create =
      loomc_target_environment_create_configured;
  compiler_options.target_providers = kProviders;
  compiler_options.target_provider_count = 2;
  status = loom_runtime_host_create(config.workers, nullptr, &compiler_options,
                                    allocator, &host);
  if (!iree_status_is_ok(status)) {
    set_error("failed to create runtime host: " + DescribeStatus(status));
    iree_status_free(status);
    return false;
  }

  loom_serve_device_configuration_options_t device_options{};
  iree_string_view_t device_uri =
      iree_make_cstring_view(config.device_uri.c_str());
  device_options.device_uris.count = 1;
  device_options.device_uris.values = &device_uri;
  iree_string_view_t pool_backing =
      iree_make_cstring_view(config.pool_backing.c_str());
  device_options.pool_backing = pool_backing;
  iree_string_view_t memory_bytes = iree_string_view_empty();
  if (!config.memory_bytes.empty()) {
    memory_bytes = iree_make_cstring_view(config.memory_bytes.c_str());
  }
  device_options.memory_bytes = memory_bytes;
  status = loom_serve_device_configuration_initialize_from_options(
      &device_options, allocator, &devices);
  if (!iree_status_is_ok(status)) {
    set_error("failed to initialize device configuration: " +
              DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  has_devices = true;
  status = loom_serve_device_group_allocate(
      host, iree_hal_available_driver_registry(), &devices, allocator, &group,
      &profiling);
  if (!iree_status_is_ok(status)) {
    set_error("failed to allocate device group: " + DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  if (group == nullptr) {
    set_error("device group allocation produced no group");
    return false;
  }
  device = loom_runtime_device_group_at(group, 0);
  pool = loom_runtime_device_group_pool_at(group, 0);
  if (device == nullptr || pool == nullptr) {
    set_error("device configuration has no device/pool at index 0");
    return false;
  }

  loom_runtime_wake_callback_t wake{};
  wake.wake = &MoonshineServiceImpl::OnWake;
  wake.user_data = this;
  loom_runtime_device_group_set_observer(group, wake);

  loom_serve_recognition_model_options_t model_options{};
  model_options.sources = resolved_config.sources;
  model_options.asset_directory = resolved_config.assets;
  model_options.options = resolved_config.options;
  loom_serve_recognition_load_t* load = nullptr;
  status = loom_serve_recognition_load_allocate(device, pool, &model_options,
                                                &MoonshineServiceImpl::OnWake,
                                                this, allocator, &load);
  if (!iree_status_is_ok(status)) {
    set_error("failed to allocate model load: " + DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  bool complete = false;
  while (iree_status_is_ok(status) && !complete) {
    const uint64_t epoch = wake_epoch.load(std::memory_order_acquire);
    {
      std::lock_guard<std::mutex> lock(mutex);
      status = loom_serve_recognition_load_advance(load, 0, &complete);
    }
    if (!iree_status_is_ok(status) || complete) {
      break;
    }
    WaitForWake(epoch);
  }
  if (iree_status_is_ok(status) && complete) {
    model = loom_serve_recognition_load_take_model(load);
    if (model == nullptr) {
      status = iree_make_status(IREE_STATUS_INTERNAL,
                                "model load completed without a model");
    }
  }
  if (load != nullptr) {
    iree_status_t free_status = loom_serve_recognition_load_free(load);
    if (iree_status_is_ok(status)) {
      status = free_status;
    } else if (!iree_status_is_ok(free_status)) {
      iree_status_free(free_status);
    }
    load = nullptr;
  }
  if (!iree_status_is_ok(status)) {
    set_error("failed to prepare model: " + DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  generator = loom_serve_recognition_model_generator(model);
  model_id.assign(resolved_config.name.data, resolved_config.name.size);
  if (model_id.empty()) {
    model_id = "moonshine-ai/moonshine-streaming-tiny";
  }

  loom_serve_recognition_stream_service_options_t service_options{};
  service_options.name = resolved_config.name;
  service_options.request_limit = 64u * 1024u;
  service_options.document_limit = 1024u * 1024u;
  status = loom_serve_recognition_stream_service_allocate(
      host, generator, &service_options, allocator, &service);
  if (!iree_status_is_ok(status)) {
    set_error("failed to allocate native recognition stream service: " +
              DescribeStatus(status));
    iree_status_free(status);
    return false;
  }
  loom_serve_recognition_stream_service_set_observer(service, wake);
  return true;
}

void MoonshineServiceImpl::Shutdown() {
  if (service != nullptr) {
    loom_runtime_wake_callback_t none{};
    loom_serve_recognition_stream_service_set_observer(service, none);
    for (int attempt = 0; attempt < 1000; ++attempt) {
      const uint64_t epoch = wake_epoch.load(std::memory_order_acquire);
      bool progress = false;
      bool pending = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        iree_status_t status = group != nullptr
                                   ? loom_runtime_device_group_advance(group)
                                   : iree_ok_status();
        if (iree_status_is_ok(status)) {
          status = loom_serve_recognition_stream_service_advance(
              service, /*stopping=*/true, &progress);
        }
        pending =
            loom_serve_recognition_stream_service_is_pending(service) ||
            (group != nullptr && loom_runtime_device_group_is_pending(group));
        if (!iree_status_is_ok(status)) {
          iree_status_free(status);
        }
      }
      if (!progress && !pending) {
        break;
      }
      if (!progress) {
        WaitForWake(epoch);
      }
    }
    loom_serve_recognition_stream_service_free(service);
    service = nullptr;
  }
  if (group != nullptr) {
    loom_runtime_wake_callback_t none{};
    loom_runtime_device_group_set_observer(group, none);
  }
  if (model != nullptr) {
    iree_status_t status = loom_serve_recognition_model_free(model);
    if (!iree_status_is_ok(status)) {
      iree_status_free(status);
    }
    model = nullptr;
  }
  if (group != nullptr) {
    if (profiling != nullptr) {
      iree_status_t status = iree_hal_end_profiling_from_flags(profiling);
      if (!iree_status_is_ok(status)) {
        iree_status_free(status);
      }
      profiling = nullptr;
    }
    iree_status_t status = loom_runtime_device_group_free(group);
    if (!iree_status_is_ok(status)) {
      iree_status_free(status);
    }
    group = nullptr;
  }
  if (has_devices) {
    loom_serve_device_configuration_deinitialize(&devices);
    devices = {};
    has_devices = false;
  }
  if (host != nullptr) {
    loom_runtime_host_release(host);
    host = nullptr;
  }
  if (has_resolved_config) {
    loom_serve_model_configuration_deinitialize(&resolved_config);
    resolved_config = {};
    has_resolved_config = false;
  }
  if (has_model_config) {
    loom_serve_model_configuration_deinitialize(&model_config);
    model_config = {};
    has_model_config = false;
  }
}

MoonshineService::MoonshineService(Config config)
    : impl_(std::make_unique<MoonshineServiceImpl>()) {
  impl_->config = std::move(config);
}

MoonshineService::~MoonshineService() = default;

std::unique_ptr<MoonshineService> MoonshineService::Create(const Config& config,
                                                           std::string* error) {
  auto service =
      std::unique_ptr<MoonshineService>(new MoonshineService(config));
  if (!service->impl_->Initialize(error)) {
    return nullptr;
  }
  return service;
}

bool MoonshineService::AcceptsModel(std::string_view model) const {
  return model == "moonshine" || model == impl_->model_id ||
         model == "moonshine-ai/moonshine-streaming-tiny" ||
         model == "moonshine-streaming-tiny";
}

uint32_t MoonshineService::SupportedOutputs(const std::string&) const {
  uint32_t mask = 0;
  if ((impl_->generator.outputs & LOOM_SERVE_RECOGNITION_OUTPUT_TRANSCRIPT) !=
      0) {
    mask |= kOutputTranscript;
  }
  if ((impl_->generator.outputs & LOOM_SERVE_RECOGNITION_OUTPUT_ACTIVITY) !=
      0) {
    mask |= kOutputActivity;
  }
  return mask;
}

std::unique_ptr<StreamBackend> MoonshineService::OpenStream(
    const std::string& model, const MoonshineStreamRequest& request,
    bool* retryable, std::string* error) {
  if (retryable != nullptr) {
    *retryable = false;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!AcceptsModel(model)) {
    if (error != nullptr) {
      *error = "unknown moonshine model '" + model + "'";
    }
    return nullptr;
  }
  if (impl_->service == nullptr || impl_->model == nullptr) {
    if (error != nullptr) {
      *error = "moonshine service is not prepared";
    }
    return nullptr;
  }
  if ((request.output_mask & ~kOutputTranscript) != 0) {
    if (error != nullptr) {
      *error = "moonshine supports only the transcript output";
    }
    return nullptr;
  }
  loom_serve_recognition_request_t native_request{};
  native_request.language =
      request.language.empty() ? iree_string_view_empty()
                               : iree_make_string_view(request.language.data(),
                                                       request.language.size());
  native_request.prompt =
      request.prompt.empty()
          ? iree_string_view_empty()
          : iree_make_string_view(request.prompt.data(), request.prompt.size());
  native_request.temperature = 0.0f;
  native_request.outputs = LOOM_SERVE_RECOGNITION_OUTPUT_TRANSCRIPT;
  loom_serve_recognition_completion_t completion{};
  loom_serve_recognition_stream_t* stream = nullptr;
  iree_status_t status = iree_ok_status();
  for (int attempt = 0; attempt < 4 && stream == nullptr; ++attempt) {
    // Retire any closed/cancelled rows before testing bounded admission.
    impl_->PumpServiceLocked();
    status = loom_serve_recognition_stream_service_try_open(
        impl_->service, &native_request, completion, &stream);
    if (!iree_status_is_ok(status)) {
      if (error != nullptr) {
        *error = "failed to open native recognition stream: " +
                 DescribeStatus(status);
      }
      iree_status_free(status);
      return nullptr;
    }
  }
  if (stream == nullptr) {
    if (retryable != nullptr) {
      *retryable = true;
    }
    if (error != nullptr) {
      *error = "all native recognition stream slots are busy";
    }
    return nullptr;
  }
  StreamGeometry geometry;
  geometry.sample_rate = impl_->generator.format.sample_rate;
  geometry.channels = impl_->generator.format.channels;
  geometry.format = "pcm16le";
  StreamLimits limits;
  limits.max_input_frames = impl_->generator.frame_limit;
  limits.input_credit_frames = impl_->generator.input_capacity;
  limits.max_unacked_events = kMoonshineMaxUnackedEvents;
  if (limits.input_credit_frames == 0) {
    limits.input_credit_frames = static_cast<uint64_t>(
        loom_serve_recognition_stream_input_capacity(stream));
  }
  auto backend = std::make_unique<MoonshineStream>(
      impl_.get(), stream, geometry, limits, request.output_mask);
  backend->InitializeLocked();
  return backend;
}

}  // namespace loom_serve_voice
