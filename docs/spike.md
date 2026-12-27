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
- Next: milestone 2 (`sw-aw7.2`) Moonshine Streaming Tiny continuing-input
  backend; milestone 5/6 (`sw-aw7.5`/`.6`) half-streaming Granite/Qwen3-ASR
  can proceed in parallel now that the wire contract is concrete; milestone 3
  (`sw-aw7.3`) media-hub streaming role + Tap-to-Start policy spike after
  `.2`; milestone 4 upstream alignment consult after `.3`.
