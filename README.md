# loom-serve-voice

**Experimental streaming voice-server reference implementation for Loom.**

> This repository is a deliberate incubation/reference project, **not a
> permanent fork of Loom serving**. The streaming recognition/observation
> protocol and host behavior learned here are intended to be **subsumed by
> upstream `loom-serve`** (ROCm/hrx-system) once validated. It is not an
> official ROCm or HRX component. See [docs/upstream-alignment.md](docs/upstream-alignment.md).

## Why this exists

`loom-serve` already has a native continuing recognition stream service
(continuing F32 PCM input with credits/backpressure, explicit EOF, transcript
revisions, activity observations, per-stream statistics), but its HTTP profile
is finite-upload only (`POST /v1/audio/transcriptions`), and live microphone
streaming / typed end-of-turn observations are not exposed over the network.
For media-hub's streaming-audio phase — Tap-to-Start, VAD/endpointing/EOU,
half-streaming Granite/Qwen3-ASR, and future streaming models — that missing
back-plane is the bottleneck.

This server is a small, protocol-first **reference streaming voice server**:

- exposes a candidate wire profile aligned with Loom's native recognition
  stream semantics and upstream realtime work;
- carries typed, source-ordered observations (transcript revisions, activity
  intervals, named scalar scores such as `turn_complete`) rather than a
  transcript-only endpoint;
- lets media-hub talk to it through a narrow model-role adapter;
- gives upstream `loom-serve` concrete wire semantics, fixture conformance
  tests, host behavior and performance evidence to adopt.

## Scope

In scope for the first spike:

- protocol/v0 spec and deterministic fixture backend;
- minimal server shell with credits/backpressure, explicit EOF, cancel,
  revisions, activity/observation events and terminal statistics;
- first real streaming backend using the existing **Moonshine Streaming Tiny**
  Loom model package (`hrx-library`, MIT) just to bring up the server and
  protocol;
- media-hub streaming client/role adapter and Tap-to-Start policy spike;
- upstream alignment notes (Loom native stream contract and `#2056`
  `/v1/realtime` WIP).

Follow-on work (tasked while this spike lands):

- half-streaming mode for **Granite Speech 470M** and **Qwen3-ASR-1.7B**
  (feed packets to encode/cache while the user speaks, finalize quickly at
  commit);
- model fan-out once the back-plane is stable (for example Parakeet Realtime
  EOU 120M, Kyutai STT 1B semantic VAD, EOU score models);
- upstream `loom-serve` adoption and retirement of this reference server.

Out of scope for this repo: chat/LLM orchestration, TTS, UI orchestration,
barge-in policy, cloud transports, or forking Loom runtime/compiler code.

## Protocol and design docs

- [docs/protocol.md](docs/protocol.md) — candidate `loom.stream.v1` wire
  protocol (WebSocket JSON control/events + binary PCM frames, credits,
  typed transcript/activity/observation events, cancellation, stats).
- [docs/upstream-alignment.md](docs/upstream-alignment.md) — mapping to Loom's
  native `recognition` continuing stream API/events and upstream conventions;
  questions to settle with the lead/upstream after the prototype.
- [docs/spike.md](docs/spike.md) — spike milestones, backends, acceptance and
  current status.

## Upstream conventions and build setup

This repo follows `ROCm/hrx-system` conventions to the extent practical for a
small incubation repo:

- **License:** Apache-2.0 WITH LLVM-exception (`LICENSE`); new source files
  carry the upstream SPDX header. Third-party code/weights retain their own
  notices; `NOTICE` records this project's status.
- **Formatting/editor conventions:** `.clang-format` (Google-based, insert
  braces), `.editorconfig`, `.gitignore` and `.bazelversion` mirror upstream.
- **Build:** source-tree **Bazel** (`MODULE.bazel`, `BUILD.bazel`) following
  upstream HRX/Loom conventions. `MODULE.bazel` takes the upstream Loom/HRX
  module as `bazel_dep(name = "hrx", version = "0.0.0")`; during workspace
  development a `local_path_override` points at the sibling checkout
  `../hrx-system` (`sources/hrx-system`), which resolves targets such as
  `@hrx//loom/src/loom/serve/service/recognition:stream`,
  `@hrx//loom/src/loom/runtime/host` and the WebSocket transport. Standalone
  builds can override with `--override_module=hrx=/path/to/hrx-system` or a
  `git_override` pinned to the fork commit used by this workspace
  (`ad1e21cf4061edf7d84a22b358b5d015561ba17d`). Do not vendor Loom runtime
  code. The fixture backend remains dependency-free; the optional Moonshine
  backend links the upstream recognition model/stream service targets from
  `@hrx//loom/...` directly during the spike (`.bazelrc` currently enables
  `--nocheck_visibility` because upstream implementation targets are not yet
  public; see `docs/upstream-alignment.md`).
- **Developer checks:** `scripts/ci.sh` runs `clang-format --dry-run --Werror`
  when available and `bazel test //...` (uses the workspace-local HRX Bazel
  tool root when present). Upstream `dev.py`/CMake install and embedding
  workflows can be layered in when the repo needs SDK packaging.
- **Tests:** unit/fixture tests live beside the code (`tests/`), with
  deterministic fixtures rather than learned checkpoints; model backends are
  brought in after the protocol shell passes.

```sh
cd /home/stella/media-hub-ws/sources/loom-serve-voice
./scripts/ci.sh
# or:
bazel test //...
```

Run the fixture-backed reference server locally:

```sh
bazel build //src:loom-serve-voice
./bazel-bin/src/loom-serve-voice --host=127.0.0.1 --port=8088
# WebSocket endpoint: ws://127.0.0.1:8088/v1/stream (model "fixture")
```

`model: "fixture"` is deterministic and dependency-free; `options.fixture`
overrides its `quantum_frames`, `segment_frames`, `processing_delay_ms`,
`input_credit_frames`, `max_input_frames`, and `max_unacked_events` for
tests/backpressure experiments (see `docs/protocol.md`).

### Moonshine Streaming Tiny backend (GPU 0 media card)

To serve the existing Moonshine Streaming Tiny Loom package (MIT, 16 kHz mono)
through the native continuing recognition stream service, point the server at
a fetched model card/directory on the **media card** (`amdgpu://0`; do not use
GPU 1 or `tools/gpu-lock` for media models):

```sh
./bazel-bin/src/loom-serve-voice \
  --host=127.0.0.1 --port=8088 \
  --device=amdgpu://0 --workers=8 --pool-backing=elastic \
  --moonshine-model=/home/stella/media-hub-ws/cache/loom/moonshine-streaming-tiny
# add "--moonshine-preset=streaming" (default) or --memory-bytes=12gib as needed
```

This serves model names `moonshine`, `moonshine-ai/moonshine-streaming-tiny`
and `moonshine-streaming-tiny` (transcript output only; omit `language`/
`prompt` or use `"en"` and no prompt) alongside the fixture model. Validate
with the stdlib-only smoke client:

```sh
python3 scripts/moonshine_smoke.py --port 8088 \
  --expect "Good day, streaming speech should remain clear when the listener interrupts."
```

The prototype host links the upstream Loom recognition model/stream service
through the local `../hrx-system` Bazel module override and therefore enables
`build --nocheck_visibility` in `.bazelrc` (upstream's implementation targets
are not yet public; see `docs/upstream-alignment.md`). `.bazelrc` also enables
`--@hrx//loom/config/import:enable=cxx` and the host links
`@hrx//loom/binding/c/import/cxx`, so C++-authored model cards (`.cxx`
providers) work directly without the `.loom`-import workaround. The generic
`--moonshine-model` / `--moonshine-preset` slot can therefore host the
half-streaming model packages too, for example:

```sh
./bazel-bin/src/loom-serve-voice --host=127.0.0.1 --port=8088 \
  --device=amdgpu://0 --workers=8 --pool-backing=elastic \
  --moonshine-model=/home/stella/media-hub-ws/sources/granite-speech-loom \
  --moonshine-preset=streaming
# model: ibm-granite/granite-speech-5.0-470m-turboctc (transcript-only)
```

Cancelled/errored native streams now pump the serialized native service owner
turn so closed rows retire promptly (verified by 6 sequential cancel/reopen
cycles against the 4-row Moonshine deployment). The upstream runtime is not
vendored or forked.

## Status

- Bootstrap scaffold + protocol draft (2026-12-27).
- **Milestone 1 landed (`sw-aw7.1`, 2026-12-27):** fixture-backed protocol
  shell + WebSocket server (`src/`: JSON, fixture backend, transport-neutral
  session state machine, RFC 6455 transport/server, CLI) with conformance
  tests covering ordering, revisions/finals, activity tiling, observations,
  credits/backpressure stall/resume, malformed frames/messages, limits, EOF,
  cancel/disconnect, concurrent streams and statistics (`./scripts/ci.sh`
  passes).
- **Milestone 2 landed (`sw-aw7.2`, 2026-12-27):** Moonshine Streaming Tiny
  continuing-input backend over the upstream native recognition stream
  service (`src/moonshine_backend.*`, GPU 0 `amdgpu://0`, no `gpu-lock`),
  transcript-only wire profile, native credit back-pressure, cancel/EOF,
  native statistics breakdown; validated end-to-end over WebSocket with
  exact reference transcript on the 3.84 s `short.pcm` fixture and concurrent
  streams, partial/silence EOF, and fixture coexistence (see
  [docs/spike.md](docs/spike.md)).
- Next: media-hub streaming role + Tap-to-Start policy spike (`sw-aw7.3`),
  half-streaming Granite/Qwen3-ASR (`sw-aw7.5`/`.6`). `loom.stream.v1` remains
  **candidate/draft** and expected to change after those and after consulting
  on upstream `#2056` alignment. See [docs/spike.md](docs/spike.md) for
  bead/task tracking.
