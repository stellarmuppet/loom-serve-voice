# Streaming voice spike — plan and current status

Status: bootstrap/scaffold landed 2026-12-27; protocol shell and backends are
tasked in the workspace tracker (epic `sw-` streaming audio back-plane, see
media-hub `docs/design/streaming-audio.md` for the full task map once added).

## Goal

Bring up a real, testable streaming voice back-plane for media-hub and find
the protocol/host shape that upstream `loom-serve` can adopt, without
prototyping inside `hrx-system`/`loom-serve` first.

## Milestones

1. **Protocol shell + fixture backend.** Implement `docs/protocol.md`
   (`loom.stream.v1`) in this repo with a deterministic fixture source:
   `stream.open`/`opened`, binary PCM frames, input credits/backpressure,
   `events.ack`, explicit EOF, transcript revisions/finals, activity
   intervals, named `observation` scores, cancel/disconnect, terminal stats;
   unit/integration tests for ordering, coverage, flow control, malformed
   input, cancel, EOF. Follow upstream-style BUILD/tests and SPDX headers.
2. **Moonshine Streaming Tiny backend.** Use/adapt the existing Loom package
   in `sources/hrx-library/model/moonshine-ai/moonshine-streaming-tiny`
   (MIT; 16k mono; streaming incremental encoder/decoder; 40.96 s/4 streams
   per request) through a minimal continuing-input host. Emit transcript
   revisions/finals and stats over `loom.stream.v1`; verify against fixture/
   reference transcripts; measure first-token/first-transcript/final latency,
   memory and CPU/GPU placement (GPU 0 media card, NO `gpu-lock`; CPU
   reference allowed; GPU 1 stays Qwen4-only).
3. **media-hub streaming role + Tap-to-Start policy spike.** Add a narrow
   hub client/role binding for the streaming server (config endpoint,
   session open/credits/audio/events/ack/cancel); prototype one-tap session
   using audio/EOU observations and deterministic policy (threshold, action
   delay, fallback timeout, hard cap); Granite remains the final transcript
   of record for this spike; no UI option bloat (Tap to Start / Stop/Cancel;
   listening/thinking/speaking). (EOU score source may come from fixture or
   a simple score backend first; Moonshine has no EOU head.)
4. **Upstream alignment consultation.** Inspect `hrx-system` `#2056`
   `/v1/realtime` reference/branch and native recognition stream contracts;
   compare our protocol/host with upstream; write a concrete alignment/
   upstream proposal and consult the lead before any upstream edits.
5. **Half-streaming model modes (parallel tasks in model repos).**
   - Granite Speech 470M (`granite-speech-loom`): continuing-input
     half-streaming mode (encode packets as they arrive; quick final at
     commit), preserving cold finite decode, tests + TTFT/RTF evidence.
   - Qwen3-ASR-1.7B (`qwen3-asr-loom`): half-streaming with cached encoder
     blocks + decoder KV (feed packets during speech; finalize quickly at
     commit); evaluate time-to-first-token/audio and whether Qwen3-ASR can
     become the default ASR model with Granite as fast fallback; tests on
     gfx11 GPU 0 + x86 CPU reference.
6. **Later model fan-out (P2, after basics).** Streaming ASR/EOU/activity
   models behind the same protocol/backend contract (e.g. Parakeet Realtime
   EOU 120M, Kyutai STT 1B semantic VAD, EOU score models, FireRedVAD/Silero
   activity), with policy evaluation on our own recordings.

## Non-goals for this spike

- Permanent parallel engine or upstream fork; upstream `loom-serve` remains
  the target home.
- Turn policy/LLM/TTS/UI orchestration in this repo.
- Training models/EOU classifiers; cloud transports.
- Touching GPU 1 / `qwen4-loom` (dedicated primary LLM lane).

## Current status (2026-12-27)

- GitHub repo `stellarmuppet/loom-serve-voice` created; `sources/loom-serve-voice`
  cloned.
- Upstream-style scaffold: Apache-2.0 WITH LLVM-exception license/NOTICE,
  `.editorconfig`, `.clang-format`, `.bazelversion`, `.bazelrc`,
  `MODULE.bazel` (with `bazel_dep(name="hrx", version="0.0.0")` +
  `local_path_override` to `../hrx-system`, resolving `@hrx//loom/...`
  targets), `BUILD.bazel`, minimal `include/.../version.h` + test,
  `scripts/ci.sh`.
- Draft protocol (`docs/protocol.md`) and upstream alignment notes
  (`docs/upstream-alignment.md`) written.
- Tracker epic/tasks created in workspace beads (`sw-aw7` + `.1`–`.7`).
- **Milestone 1 complete (`sw-aw7.1`, 2026-12-27):** protocol shell
  `loom.stream.v1` + deterministic fixture backend + reference WebSocket
  server (`/v1/stream`, one stream per connection, concurrent connections) and
  conformance tests implemented:
  - `src/json` minimal strict RFC 8259 parser/serializer (exact uint64);
  - `src/fixture_backend` deterministic energy-driven transcripts/activity/
    `turn_complete` observations, quantum/segment steps, EOF flush/finalize;
  - `src/session` transport-neutral state machine: credits/backpressure,
    bounded unacked events, acks, EOF, cancel/disconnect, limits, stable error
    codes, statistics;
  - `src/websocket` RFC 6455 server framing/handshake + TCP server/CLI
    (`bazel-bin/src/loom-serve-voice`);
  - tests (`//tests:json_test`, `fixture_test`, `session_test`,
    `server_integration_test`, `version_test`) cover happy path with
    revisions/finals/activity/observation, multiple segments, flow-control
    stall/resume, malformed frames/messages, limits, EOF flush/finalization,
    cancel/disconnect, concurrent streams over real WebSocket and stats.
  - `docs/protocol.md` synchronized with the implemented behavior.
  - `./scripts/ci.sh` passes (clang-format dry-run + `bazel test //...`).
- **Milestone 2 complete (`sw-aw7.2`, 2026-12-27):** Moonshine Streaming
  Tiny continuing-input backend hosted through the upstream native
  recognition stream service (`loom_serve_recognition_stream_service_*`),
  new `src/moonshine_backend.{h,cc}` + `src/stream_backend.h` abstraction +
  `scripts/moonshine_smoke.py` stdlib WebSocket client:
  - Loads fetched card `/home/stella/media-hub-ws/cache/loom/moonshine-streaming-tiny`
    (MIT, `streaming` preset) via upstream `loom_serve_model_configuration_*`
    and `loom_serve_recognition_load_*` on **GPU 0** (`amdgpu://0`, media
    card; no `gpu-lock`; GPU 1/qwen4-loom untouched).
  - Wire profile: model names `moonshine`,
    `moonshine-ai/moonshine-streaming-tiny`, `moonshine-streaming-tiny`;
    transcript-only output (activity/observation -> `unsupported_output`);
    fixed 16 kHz mono PCM16 wire geometry (host converts to native F32LE);
    limits `max_input_frames=655360`, `input_credit_frames=320` (native input
    window / 20 ms quantum), `max_unacked_events=64`; native consumption
    drives `input.credit` deltas; EOF -> `stream_finish`; cancel/disconnect
    closes stream; 4 resident slots (busy -> `source_error`,
    `retryable:true`); native timing breakdown in `statistics.native_*_ms`.
  - Adds fixture-model session tests for Moonshine dispatch/outputs/options/
    geometry/busy/statistics through a fake backend (no GPU in `ci.sh`).
  - **GPU 0 evidence (recorded 2026-12-27, server `--device=amdgpu://0
    --workers=8 --pool-backing=elastic`):** single stream `short.pcm`
    (61,440 frames = 3.84 s) over WebSocket produced exact reference
    transcript `"Good day, streaming speech should remain clear when the
    listener interrupts."`; open->complete ~1.29–1.35 s (RTF ≈0.34–0.35),
    first transcript ~0.09–0.17 s, 10 transcript events, 296 batches,
    transcript_bytes 76; `chunk_frames=160` and `320` both exact; three
    concurrent streams all exact (~2.6–3.4 s wall under GPU contention);
    100-frame partial and 1 s silence complete cleanly with empty transcript
    (~13 ms / ~173 ms); fixture model still works alongside Moonshine;
    graceful SIGTERM exits 0 with no core. Earlier 160-frame stalls were
    traced to the Python test client's select+buffer bug and Nagle/delayed-ACK
    on loopback (fixed with TCP_NODELAY + buffered-read handling); server
    protocol flow control itself passed. CPU Moonshine reference is not
    available upstream (AMDGPU-only kernels); fixture tests cover CPU.
  - Host bridge note: prototype links upstream Loom recognition/runtime
    implementation targets (`@hrx//loom/...`) via the local `../hrx-system`
    override and `--nocheck_visibility` (documented in README and
    `docs/upstream-alignment.md`); no edits to `hrx-system`/ROCm remotes. The
    upstream visibility/public embedding boundary is an input to the
    milestone 4 alignment consult.
  - `./scripts/ci.sh` passes (5 tests; clang-format across include/src/tests).
- Next: milestone 3 (`sw-aw7.3`) media-hub streaming role + Tap-to-Start
  policy spike; milestone 5/6 (`sw-aw7.5`/`.6`) half-streaming
  Granite/Qwen3-ASR can proceed in parallel now that the wire contract and
  Moonshine host are concrete; milestone 4 upstream alignment consult after
  `.3`.

## Post-milestone follow-ups (2026-12-27)

- Added C++ importer linkage (`@hrx//loom/binding/c/import/cxx` +
  `--@hrx//loom/config/import:enable=cxx` in `.bazelrc`) so committed `.cxx`
  half-streaming cards work directly through the generic model slot (Granite
  Speech 470M `streaming` preset verified on GPU 0 over WebSocket; ~117 ms
  open→complete for `short.pcm`, single final event, exact transcript).
- Fixed cancelled/errored stream row lifetime: cancel and pre-open pump the
  native owner turn (`PumpServiceLocked`) after `stream_close` / before
  `try_open`; 6 sequential cancel/reopen cycles pass on Moonshine's 4-row
  deployment.
- Half-streaming model results live in `granite-speech-loom@51f683a` and
  `qwen3-asr-loom@508c5b7`; hub integration and live Tap-to-Start smoke are in
  `media-hub@4732e73`. CPU reference/benchmark sweeps for Qwen3-ASR were
  descoped by user direction; Granite CPU evidence was already recorded.
