# Upstream alignment notes

Status: 2026-12-27, pre-prototype. This repository is an incubation/reference
server intended to be **subsumed by upstream `loom-serve`** (ROCm/hrx-system).
We should keep the wire semantics and model-host behavior close enough that
upstream can adopt the contract without inheriting a parallel engine.

## What upstream already has

Read before changing protocol or host code (all in `sources/hrx-system`):

- `loom/docs/src/serving/model-programs.md` — "Recognize continuing audio":
  normalized F32 PCM input, explicit EOF, transcript revisions, activity
  observations, output selection.
- `loom/src/loom/serve/service/recognition/README.md` — native continuing
  stream service: bounded admission, input rings/credits, source-ordered
  typed events, revisions, activity intervals that partition acknowledged
  input, EOF/flush, completion/stats, cancellation/disconnect semantics.
- `loom/src/loom/serve/service/recognition/{stream.h,events.h}` — native
  `loom_serve_recognition_stream_*` API and event records
  (`LOOM_SERVE_RECOGNITION_EVENT_TRANSCRIPT`, `..._ACTIVITY`).
- `loom/docs/src/serving/http-profiles.md` — finite `/v1/audio/transcriptions`
  is an HTTP adapter over the recognition stream; chunked upload still
  completes before recognition begins; `/v1/systemone` is finite text
  decisions only.
- `loom/src/loom/serve/transport/websocket/README.md` — upstream WebSocket
  transport primitives (upgrades, bounded message assembly, receipts) useful
  for a future `/v1/realtime` profile.
- `media-hub/docs/analysis/loom-upstream-wip-inventory.md` — refresh WIP
  state before integrating; `#2056` realtime WS coordinator series is the
  upstream transport/coordinator reference to consult.

Key gap: Loom's continuing-input core exists in-process, but the network
profile and typed end-of-turn/observation outputs are not exposed over HTTP.
This repo fills that gap with a candidate wire profile and reference host
while keeping the model contract host-agnostic.

## Alignment decisions for the spike

1. **Semantic base:** serialize the native continuing-stream contract
   (credits/backpressure, explicit EOF, transcript revisions/final segments,
   activity intervals, per-stream stats, cancellation), not an unrelated
   model-specific API.
2. **New event kind:** propose a generic `observation` (named scalar +
   frame/window/horizon) for EOU/turn-complete/semantic-VAD/audio-event
   signals. Loom currently has transcript and activity only. Keep activity
   for tiling speech-probability intervals; do not overload it with
   windowed/contextual scores.
3. **Consumer owns policy:** models/servers emit probabilities and evidence;
   thresholds, patience/action delay, fallback timeouts, commit/cancel and
   turn generation stay in the hub/decision layer (D6).
4. **Model-specific translation stays in the model package/source:** e.g.
   Parakeet `<EOU>` token, Kyutai pause heads, or Smart Turn scores become
   normalized transcript/observation events. Do not leak token spellings into
   the wire protocol.
5. **Reuse upstream runtime:** do not fork or vendor Loom runtime/compiler.
   `MODULE.bazel` takes `bazel_dep(name = "hrx", version = "0.0.0")` with a
   workspace-local `local_path_override` to `../hrx-system` (standalone clones
   can use `--override_module=hrx=...` or a `git_override` pinned to the fork
   commit `ad1e21cf4061edf7d84a22b358b5d015561ba17d`). Targets live under
   `@hrx//loom/...` (e.g. `@hrx//loom/src/loom/serve/service/recognition:stream`
   and `@hrx//loom/src/loom/runtime/host`). The fixture protocol shell does not
   link them yet; the Moonshine real backend should reuse upstream native
   recognition stream/service code via a minimal host/link or a narrow adapter,
   not reimplement execution/scheduling.
6. **Transport alignment:** inspect `#2056` `/v1/realtime` branch/coordinator
   before freezing WebSocket endpoint names/framing. Keep the logical schema
   versioned (`loom.stream.v1`) and transport-neutral so a Unix-socket/local
   binding can exist first if needed.
7. **No upstream writes without lead approval:** upstream (`ROCm/*`) is
   read-only from this workspace; share findings/protocol notes with the lead
   and only prepare upstream changes when explicitly approved.

## Prototype host notes (`sw-aw7.2`, 2026-12-27)

The Moonshine continuing-input host added in `src/moonshine_backend.cc`
validates the wire profile against real upstream code without modifying
`hrx-system` or vendoring runtime sources:

- **Upstream pieces reused directly** (through the workspace-local
  `local_path_override` for the `hrx` module):
  - `@hrx//loom/src/loom/serve/service/recognition:{model,stream,events,request,transcript}`
    (`loom_serve_model_configuration_*` resolves/loads the fetched card;
    `loom_serve_recognition_load_*` prepares/activates the model;
    `loom_serve_recognition_stream_service_*` is the native continuing stream
    service with bounded rows, input credit, source-ordered events,
    cancellation and statistics);
  - `@hrx//loom/src/loom/serve/server:configuration` and
    `:device_configuration`, `@hrx//loom/src/loom/tools/loom-serve:options`
    (model card/deployment loading, device group allocation);
  - `@hrx//loom/src/loom/runtime/{host,device}` and the configured compiler
    providers (`@hrx//loom/binding/c/target/{configured,cpu:iree_hal,amdgpu:iree_hal}`)
    for the task executor, HAL devices, JIT compiler and GPU 0 execution.
- **Temporary bridge:** upstream serves most runtime/recognition targets
  under private visibility (`//loom/src/loom/serve:implementation`,
  `//loom/src/loom/runtime:__subpackages__`), and there is no public stable
  embedding target for the native continuing recognition stream service.
  `.bazelrc` therefore enables `build --nocheck_visibility` for this
  reference repo and links those implementation targets directly. This is a
  prototype-only integration detail; after the milestone 4 consult we should
  either propose small upstream public aliases/an embedding header in
  `hrx-system` (with approval) or move this host into upstream `loom-serve`
  itself.
- **Host observations:**
  - Moonshine advertises `outputs = transcript` only; `activity`/
    `observation` remain fixture-first until model fan-out. Its request ABI
    requires empty/`en` language, empty prompt and greedy decoding; the wire
    protocol stays generic and surfaces model rejection as `source_error`.
  - `generator.input_capacity` is 320 frames (20 ms encoder quantum), so v0
    advertises `input_credit_frames = 320` and maps native credit growth to
    wire `input.credit` deltas; `max_input_frames = frame_limit = 655360`.
  - Native events are consumed into the bounded wire event queue; when the
    wire unacked window is full, the host stops calling
    `loom_serve_recognition_stream_service_advance`. Native `output_wait_ns`
    therefore measures host-side scheduling waits rather than client acks;
    the wire session reports its own `output_wait_ms`.
  - Native statistics map onto the standard `statistics` fields plus
    `native_*_ms` phase breakdowns; upstream may want to expose this map more
    directly in a stream profile.
  - `loom_serve_recognition_stream_service_try_open` returns OK with NULL
    when all 4 source rows are occupied (bounded admission); the wire profile
    maps that to `source_error` with `retryable: true` (consider a dedicated
    `busy`/`unavailable` code in upstream profile).
  - Candidate upstream delta: public embedding declarations/targets for
    recognition model load + native stream service, plus the `observation`
    event/stream profile proposal. No upstream changes made.
  - **C++ importer / half-streaming packages:** the host now links
    `@hrx//loom/binding/c/import/cxx` and enables
    `--@hrx//loom/config/import:enable=cxx` (upstream
    `--config=loom-importer-cxx` composition), so committed `.cxx` cards work
    directly: verified Granite Speech 470M (`--moonshine-preset=streaming`,
    model `ibm-granite/granite-speech-5.0-470m-turboctc`) over WebSocket on
    GPU 0 (`short.pcm` exact transcript, single final transcript event,
    ~117 ms open→complete including audio burst). The same generic slot
    accepts Qwen3-ASR half-streaming (`--moonshine-preset=default`). No
    `.loom`-import workaround is needed in this repo.
  - **Closed-row lifecycle:** `MoonshineStream::Cancel` / `OpenStream` now
    pump `loom_runtime_device_group_advance` + the native stream service
    owner turn after `stream_close`, retiring cancelled/errored rows promptly
    (verified with 6 sequential cancel/reopen cycles on the 4-row Moonshine
    deployment).

## Open questions for lead/upstream consultation (after prototype)

- Endpoint naming and framing: `/v1/realtime` (WS JSON+binary) vs a dedicated
  `/v1/stream` profile; message names (`stream.open` vs `realtime.*`); whether
  upstream `#2056` coordinator already establishes session/response events
  that should wrap this lower-level stream profile.
- Event schema for `observation`/score events upstream: add a third native
  event kind, or express as typed `systemone`-like decision events? How do
  horizons/windows map to interval coverage invariants?
- Backpressure at the wire: credit deltas vs absolute credit; event ack
  semantics and default window; how to map wire ack/consume to native
  `stream_consume` output-wait eligibility.
- Normalized geometry vs edge resampling on the wire (v0 requires exact
  geometry; upstream HTTP adapter resamples at the edge; live hub can
  resample before sending).
- Error/close shape and HTTP status for rejected `stream.open`; partial
  output retention on disconnect; keepalive/timeouts.
- Host strategy: minimal host in this repo linking upstream stream service
  vs a thin upstream branch prototype later; how model packages expose
  continuing-source capabilities and stats.
- Half-streaming model contract: Granite/Qwen3-ASR cached-encoder/KV state
  exposed through continuing input (model package owns caching; server
  protocol stays unchanged; finalization latency reported in stats).
- Upstream adoption path and retirement of `loom-serve-voice`; keeping the
  media-hub role adapter stable across the swap.

## What to upstream later (candidate deliverables)

- `loom.stream.v1` wire spec + fixtures/conformance tests (deterministic
  fixture backend).
- `observation` event extension proposal for native recognition streams and
  sources.
- WebSocket/network profile implementation/adaptation on upstream transport
  primitives and `#2056` naming.
- Findings on Moonshine streaming host bring-up, credits/backpressure,
  cancellation, and half-streaming Granite/Qwen3-ASR latency/resource data.
- media-hub streaming role client behavior/requirements.
