# Candidate protocol: `loom.stream.v1` (draft)

Status: **draft for spike**, implemented by the fixture-backed reference server
(2026-12-27, bead `sw-aw7.1`). This is a candidate wire profile for Loom
streaming recognition/observations, intended to align with Loom's native
continuing `recognition` stream service and upstream realtime work
(`hrx-system` `#2056`). Names, framing and event fields are deliberately kept
close to Loom's native contract and may change after the Moonshine backend,
media-hub adapter and lead consultation.

## Design principles

1. **Mirror Loom's native stream semantics**, not a new model API:
   - continuing normalized audio input with explicit credits/backpressure;
   - explicit EOF/flush (packet/message boundaries never imply padding or
     end-of-utterance);
   - typed, source-ordered events with transcript segment revisions and
     explicit final flags;
   - activity observations over exact input-frame intervals, partitioning the
     acknowledged input prefix;
   - terminal status/statistics and cancellation/disconnect behavior;
   - bounded per-stream states, no implicit unbounded buffering.
2. **Observations, not turn policy.** The server emits typed probabilities
   and transcript revisions; the consumer (media-hub turn controller/decision
   layer) owns thresholds, action delays, timeouts, commit/cancel and UI.
3. **Model-agnostic.** A model package translates its own outputs (e.g. an
   `<EOU>` token, a semantic-VAD head, Smart Turn probability) into normalized
   transcript/activity/observation events. The wire protocol does not contain
   model-specific token names or prompt hacks.
4. **Transport-neutral logical schema.** One WebSocket connection carries one
   streaming request in v0 (server supports many concurrent connections).
   The same message schema can be bound to a Unix-socket/HTTP local profile.

## Transport (v0)

- Endpoint: WebSocket `/v1/stream` (name tentative; align with upstream
  `/v1/realtime` after inspecting `#2056`). The reference binary binds
  loopback (`127.0.0.1:8088` by default; see `--help`). Deployments in
  media-hub are loopback/Tailscale-only.
- RFC 6455 text messages: UTF-8 JSON objects with a `type` field
  (`stream.open`, `opened`, `input.credit`, `input.eof`, `events.ack`,
  `cancel`, `error`, `completed`, `cancelled`, `pong`, typed event messages).
  Client frames must be masked. Servers do not negotiate extensions or
  subprotocols. Protocol ping/pong is the JSON `ping`/`pong` pair; WebSocket
  control ping frames are answered with pong by the transport.
- Binary messages: one audio chunk with a 16-byte little-endian header
  followed by interleaved PCM:

```
offset 0: u8  version = 1
offset 1: u8  kind = 1 (input)
offset 2: u8  format (1 = PCM16LE, 2 = F32LE, 3 = Opus reserved)
offset 3: u8  channels
offset 4: u32 sample_rate
offset 8: u64 start_frame  (cumulative frames in the stream input geometry)
offset 16: payload
```

All audio frames in a stream use the geometry advertised in `opened` as
`stream_geometry`. The hub (or client edge) normalizes to that geometry; in
v0 the server requires exact geometry and rejects mismatches. Byte/frame
accounting and event intervals are in this geometry. A frame payload must be
frame-aligned and contain at least one frame. `start_frame` is cumulative from
stream start and must be contiguous (equal to the accepted prefix).
`end_frame`/window bounds in events are exclusive; activity begins are
inclusive (`[begin_frame, end_frame)`).

- Limits in v0: WebSocket messages up to 1 MiB by default (transport close
  `1009` if exceeded); text control messages up to 1 MiB; `request_id` up to
  256 bytes; `model`/`preset` up to 128 bytes; `language`/`prompt` up to 4096
  bytes each. Model-specific limits are advertised in `opened.limits`.

## Lifecycle

```
client                                  server
  |-- stream.open ---------------------->|
  |<--------------------------- opened --|  (stream_id, geometry, outputs, limits)
  |<------------------------ input.credit|  (initial input frame credit)
  |-- binary audio frame --------------->|  (start_frame contiguous; never exceeds credit)
  |<-- transcript/activity/observation --|  (source-ordered, seq, revisions)
  |-- events.ack {seq} ----------------->|  (consume; enables further model work)
  |-- input.eof ------------------------->|  (explicit EOF; source flushes lookahead)
  |<-- final events ... ------------------|
  |<-------------------------- completed -|  (after all events are acknowledged)
  |-- cancel / disconnect --------------->|  (stops stream; bounded cleanup)
  |<------------------------- error ------|  (terminal failure; retryable hint)
```

A connection accepts exactly one `stream.open`. Terminal outcomes (`completed`,
`cancelled`, `error`) end the stream; the server sends the terminal message,
sends a WebSocket close (`1000`), and closes the connection. Disconnect is an
implicit cancel. `ping` may be sent before or after `stream.open`.

### Client → server

- `stream.open`:
```json
{
  "type": "stream.open",
  "request_id": "r-...",
  "model": "<registered deployment>",
  "preset": "optional preset",
  "outputs": ["transcript", "activity", "observation"],
  "input": {"sample_rate": 16000, "channels": 1, "format": "pcm16le"},
  "language": "English",
  "prompt": "optional context",
  "options": {}
}
```
`request_id` (non-empty string) and `model` are required. `outputs` selects a
nonempty subset of the source's capabilities (`transcript`, `activity`,
`observation`); it may be omitted to request every advertised output.
`language`/`prompt`/`options` follow Loom recognition request options (UTF-8;
source-defined). `input` is required and declares the geometry the client
intends to send; it must match the opened `stream_geometry` in v0. For the
fixture model, `outputs` in `opened` is reported in canonical order
(`transcript`, `activity`, `observation`), and `options` accepts only
`options.fixture` (see below).

- Binary audio frame: 16-byte header + interleaved PCM payload. `start_frame`
  is cumulative from stream start and must be contiguous; a frame may not
  exceed the currently granted input credit. A frame boundary does not imply
  padding, utterance end or EOF. Empty (zero-frame) frames and payloads not
  aligned to the geometry's bytes-per-frame are rejected as
  `invalid_message`. Audio after `input.eof` is rejected as `sequence_error`.

- `events.ack {up_to_seq, type:"events.ack"}`: cumulatively consumes all server
  events with `seq <= up_to_seq`. `up_to_seq` must be a non-negative integer no
  greater than the last published event `seq` (otherwise `sequence_error`).
  Re-acking an older or already-acked sequence is a harmless no-op. The server
  bounds unacked events by `limits.max_unacked_events` and makes a stalled
  consumer ineligible for further model work (mirrors Loom native
  `stream_consume`/output-wait behavior): it stops consuming input and stops
  granting input credit until acks free event window. Clients should ack
  promptly after handling events.

- `input.eof {type:"input.eof"}`: explicit end of input after the last
  accepted frame; source flushes lookahead/remainders and emits final events.
  Repeated EOF is harmless. `completed` is sent only after EOF, source
  completion, and acknowledgement of every published event.

- `cancel {type:"cancel", reason?}`: cancel the stream; server stops
  scheduling and retires accepted work, replies `cancelled`, and closes the
  connection. `reason`, if present, must be a string. Disconnect is an implicit
  cancel (no reply).

- `ping {type:"ping", ts?}` → `pong {type:"pong", ts?}`. If `ts` is present it
  is echoed with the same JSON value.

### Server → client

- `opened`:
```json
{
  "type": "opened",
  "protocol": "loom.stream.v1",
  "stream_id": "s-...",
  "request_id": "r-...",
  "model": "<deployment>",
  "outputs": ["transcript", "activity", "observation"],
  "stream_geometry": {"sample_rate": 16000, "channels": 1, "format": "pcm16le"},
  "limits": {
    "max_input_frames": 655360,
    "input_credit_frames": 8000,
    "max_unacked_events": 64
  }
}
```
`capabilities`/model metadata may be added in later revisions.

- `input.credit {type:"input.credit", frames: N}`: grants `N` additional input
  frames of credit (cumulative accounting: client `available += N`; sending a
  binary frame subtracts its frame count). Initial credit is
  `limits.input_credit_frames`, granted after `opened`. The stream input buffer
  holds at most `limits.input_credit_frames` unprocessed frames; as the source
  consumes input, the server sends `input.credit` deltas for the consumed
  frames. Credits are not sent after `input.eof`. Client waits when
  `available < frame_count` (sending beyond available credit is a terminal
  `flow_control_violation`).

- `transcript {type:"transcript", seq, segment_id, revision, final, text,
  begin_frame, end_frame}`: source transcript segment observation.
  `segment_id` is a request-local numeric segment identity, stable across
  replacements. `revision` is positive and increases independently per segment
  starting at 1 for each segment. Each event carries the complete replacement
  text for that hypothesis. `final: true` commits that segment's text and is
  terminal for that segment (no later revisions). Multiple segments are ordered
  by input time; the final transcript document joins finalized segments in
  input order with `\n` (matching Loom finite HTTP). `begin_frame`/`end_frame`
  cover the segment's input extent. Optional word timing/speaker evidence may
  be carried when a source supplies it.

- `activity {type:"activity", seq, begin_frame, end_frame,
  speech_probability}`: speech-activity observation over actual input
  (`end_frame > begin_frame`; probability finite in `[0, 1]`). When requested,
  observations partition the acknowledged input prefix in order without gaps
  or overlap. This is not a claim of exact onset/offset and selects no
  threshold. Thresholding belongs to the consumer.

- `observation {type:"observation", seq, name, value, frame, window?,
  horizon_ms?}`: named scalar observation from the source (for example
  `turn_complete`, `speech_future_2s`, `audio_event.singing`).
  - `name` is a stable metric identifier; `value` is finite (usually `[0,1]`
    probability for a named event); `frame` anchors the observation to the
    acknowledged input prefix; optional `window` `{begin_frame,end_frame}`
    bounds the audio considered; optional `horizon_ms` supports semantic-VAD /
    time-to-next-speech style heads.
  - Observations are source-ordered with other events; unlike activity they
    are not required to tile all input. Multiple named observations per
    window are allowed.
  - `turn_complete`/EOU values are advisory; the server never commits a turn.
    Consumer policy combines value, silence duration, action delay and
    timeout.

- `completed {type:"completed", stream_id, input_frames, transcript,
  statistics}`: terminal success after EOF, source completion, and all
  published events acknowledged. `transcript` is the final document assembled
  from finalized segments. `statistics` carries the source/host timings and
  counts analogous to Loom's recognition stream statistics (see below).

- `error {type:"error", code, message, retryable, request_id?, stream_id?}`:
  terminal failure or rejected open. `retryable` is a boolean hint. Stable
  string codes:
  - `invalid_message` — malformed JSON, non-object message, missing/unknown
    message `type`, bad/missing fields, invalid options/limits, empty or
    unaligned audio frame, bad binary header version/kind.
  - `stream_already_open` — a second `stream.open` on the connection.
  - `not_opened` — stream message/binary audio before `stream.open`.
  - `model_not_found` — unknown `model`.
  - `unsupported_output` — unknown or empty `outputs`.
  - `unsupported_geometry` — `input` or binary frame geometry/format does not
    match the model's `stream_geometry`.
  - `sequence_error` — non-contiguous `start_frame`, audio after EOF,
    `events.ack.up_to_seq` beyond the last published seq, or message ordering
    violation (for example second stream open is `stream_already_open`).
  - `flow_control_violation` — binary frame exceeds currently available input
    credit.
  - `input_limit` — accepted frames would exceed `max_input_frames`.
  - `source_error` — backend conversion/source failure.
  - `cancelled` — reserved for cancellation surfaced as an error; normal
    cancel uses the `cancelled` message below.
  - `internal_error` — unexpected server invariant failure.

  Rejected `stream.open` errors include `request_id` when it was parsed and
  omit `stream_id`; errors after a stream is open include both. All errors are
  terminal: the server sends `error`, closes the WebSocket (`1000`), and
  closes the connection.

- `cancelled {type:"cancelled", stream_id}`: terminal acknowledgement for
  graceful cancel; server closes the WebSocket and connection afterward.
- `pong {type:"pong", ts?}`.

## Event ordering and invariants

- Events carry strictly increasing `seq` per stream starting at 1, assigned on
  publication.
- Transcript revisions for one `segment_id` carry increasing `revision`
  starting at 1; a `final: true` revision is terminal for that segment (no
  later revisions).
- Activity observations cover acknowledged input in order and partition it
  without gaps or overlap; lookahead remains unconsumed until its observation
  is established. An empty input prefix produces no activity events.
- `observation.frame`/windows refer to input geometry frames; no event claims
  future/unacknowledged audio.
- Credits and unacked-event limits bound memory and make slow consumers stop
  model work rather than dropping observations.
- EOF is explicit; closing/cancelling retires accepted work; no implicit
  model state leak across streams.
- The server never decides turn commit/cancel; it only emits observations and
  transcript events.

## Fixture backend (first backend, deterministic, dependency-free)

The `model: "fixture"` backend is a deterministic protocol fixture with fixed
geometry `16000 Hz, 1 channel, pcm16le`. It has no learned state and uses only
the PCM16 energy of each processed quantum. It is selected with
`model: "fixture"`; `options.fixture` may override its defaults (unknown fields
or invalid values are `invalid_message`):

| Option | Default | Meaning / constraints |
| --- | --- | --- |
| `quantum_frames` | `4000` | Input frames consumed per processing step; `1..1000000`. |
| `segment_frames` | `8000` | Minimum frames per transcript segment; `>= quantum_frames`, `<= 10000000`. Segments span `ceil(segment_frames / quantum_frames)` steps. |
| `processing_delay_ms` | `0` | Artificial delay before each processing step (spike latency testing); `0..1000`. |
| `input_credit_frames` | `8000` | Input buffer/credit capacity; `>= quantum_frames`, `<= 100000000`. |
| `max_input_frames` | `655360` | Stream input frame limit; `>= input_credit_frames`, `<= 100000000`. |
| `max_unacked_events` | `64` | Published-unacked event bound; `>= 4` (a final segment step can emit two transcript + activity + observation events), `<= 100000`. |

A processing step consumes `quantum_frames` frames when buffered, or the
remaining `< quantum_frames` frames when EOF flushes input. At EOF, if an open
transcript segment has not yet been finalized, a zero-frame finalization step
emits only that segment's `final: true` revision (no duplicate activity or
observation events). This ensures a segment is finalized even when the last
input frame happens to align with a quantum boundary.

For each processed step covering input `[begin_frame, end_frame)`:

- Energy: `mean_abs = sum(|sample|) / (frames * 32768)` in `[0, 1]`.
- If `transcript` is selected: appends deterministic words
  (`alpha`, `bravo`, `charlie`, `delta`, `echo`, `foxtrot`, `golf`, `hotel`,
  `india`, `juliet`, `kilo`, `lima`, `mike`, `november`, `oscar`, `papa`,
  cycling by global step index) to the current segment. Emits a non-final
  transcript revision with the cumulative segment text and, when the segment
  completes (`steps_in_segment == segments` or EOF final flush), a second
  `final: true` revision with the same text. Revisions start at 1 per segment.
  Segment `segment_id` starts at 0 and increments.
- If `activity` is selected: emits `activity` over `[begin_frame, end_frame)`
  with `speech_probability = min(1, mean_abs * 4)`.
- If `observation` is selected: emits `observation` named `turn_complete` with
  `value = mean_abs`, `frame = end_frame`, and `window = {begin_frame,
  end_frame}`.
- Event order within a step: transcript revision(s), activity, observation.
- After a step, if not EOF, the server emits `input.credit {frames: consumed}`
  for the frames freed from the input buffer.
- When `max_unacked_events` has no room for the next step's event batch, the
  step is not processed: no events are emitted and no credit is granted until
  `events.ack` frees window.

The final `completed.transcript` joins finalized segment texts in order with
`\n`. Statistics fields are: `sample_rate`, `channels`, `input_frames`,
`event_count`, `transcript_event_count`, `activity_event_count`,
`observation_event_count`, `transcript_segment_count`, `transcript_bytes`,
`has_first_transcript`, `first_transcript_ms`, `has_recognition_complete`,
`recognition_complete_ms`, `service_ms`, `stream_complete_ms`,
`output_wait_ms`, `input_wait_ms`, `batch_count`, `batch_size_sum`,
`batch_size_min`, `batch_size_max`. Timings are milliseconds since stream
acceptance; the fixture reports `input_wait_ms` as 0 and batch shape as 1 per
processed step (including a zero-frame EOF finalization step). Real backends
may add source-specific breakdown fields (for example the Moonshine
`native_*_ms` fields above) and replace the standard timing fields with
source-reported values.

## Moonshine Streaming Tiny backend (`sw-aw7.2`)

The reference server can host the upstream **Moonshine Streaming Tiny** Loom
recognition package through a minimal continuing-input host over the upstream
native `recognition` stream service (`loom_serve_recognition_stream_service_*`).
Enable it at startup with `--moonshine-model=<path to fetched model.json or its
directory>`; the fixture model remains available alongside it.

- **Model names:** `moonshine`, `moonshine-ai/moonshine-streaming-tiny` (card
  model id), and `moonshine-streaming-tiny` all select the loaded deployment.
  `opened.model` echoes the requested name.
- **Outputs:** Moonshine advertises only `transcript` (matching the model
  package's `outputs`). If `outputs` is omitted, `opened.outputs` is
  `["transcript"]`; requesting `activity` or `observation` (or any unsupported
  subset) is `unsupported_output`.
- **Options:** Moonshine has fixed geometry and rejects model options; a
  non-empty `options` object is `invalid_message` (`options: {}` is accepted).
- **Request context:** Moonshine requires empty/none or two-letter `en`
  language, an empty prompt, and greedy decoding. Omit `language`/`prompt`
  (or use `"en"` and no prompt); other values surface as a terminal
  `source_error` from the model package's request preparation.
- **Geometry and limits:** wire geometry is fixed `16000 Hz, 1 channel,
  pcm16le` (the host converts accepted PCM16 frames to normalized F32LE for
  the native stream). `opened.limits` reports `max_input_frames = 655360`
  (40.96 s at 16 kHz), `input_credit_frames = 320` (the native source input
  window / 20 ms encoder quantum), and `max_unacked_events = 64`.
- **Flow control and events:** host input credit mirrors native source
  consumption (`stream_credit` increases -> `input.credit` deltas); transcript
  revisions/finals are copied from native source events with segment identity,
  revision, final flag, text, and frame extent. Native events are consumed into
  the bounded wire event window; when `max_unacked_events` is full the server
  stops calling the native owner advance until `events.ack` frees room. EOF
  maps to native `stream_finish`; cancel/disconnect closes the native stream
  handle immediately. Admission is bounded by the model's resident request
  capacity (4); when all slots are busy the open fails with `source_error` and
  `retryable: true`.
- **Statistics:** `statistics` carries the standard fields plus the native
  timing breakdown as `native_queue_ms`, `native_prepare_ms`,
  `native_admission_ms`, `native_input_wait_ms`, `native_batch_prepare_ms`,
  `native_submit_ms`, `native_completion_wait_ms`, `native_collect_ms`,
  `native_output_wait_ms`, and `native_release_ms` (derived from Loom's
  `loom_serve_recognition_stream_statistics_t`).
- **Placement:** media/streaming models run on GPU 0 (`--device=amdgpu://0`,
  display/media card) without `tools/gpu-lock`. Moonshine numerical kernels
  are AMDGPU-only upstream (no x86 CPU kernel port in this package), so the
  CPU reference for this backend is the fixture/test mocks, not a CPU
  Moonshine run.
- **Validation script:** `scripts/moonshine_smoke.py --port <port> [--pcm
  file] [--expect text]` is a stdlib-only `loom.stream.v1` WebSocket client
  that streams PCM16 with credits/acks and prints transcript + statistics.
  See `docs/spike.md` for recorded GPU 0 evidence.

## First real backend and observations

The first real backend for the spike is the existing **Moonshine Streaming
Tiny** Loom model package (`hrx-library`, MIT, 16 kHz mono, streaming
incremental encoder/decoder, 40.96 s / 4 streams per request) hosted through a
minimal continuing-input host. Moonshine emits transcript revisions (and
whatever activity/observation support the package exposes); it has no EOU
head, so `observation` events are exercised by the fixture backend first and
by later model fan-out (e.g. Parakeet Realtime EOU 120M `<EOU>` token, Kyutai
semantic-VAD horizons, Smart Turn/turn-1 score sources).

Half-streaming Granite and Qwen3-ASR packages use the same continuing input
contract: feed packets during speech to update encoder/decoder state, then
finish with a short finalization phase. Their model packages own the cached
state details; the wire protocol stays generic.

## Mapping to Loom native stream semantics (candidate)

| Wire item | Loom native recognition stream |
| --- | --- |
| `stream.open` outputs/model/options | `try_open` request, output flags (`TRANSCRIPT`/`ACTIVITY`), language/prompt |
| `opened.stream_geometry` | `loom_serve_recognition_stream_format` |
| `input.credit` / frame cap | `stream_credit`, `stream_write` accepted frames, input window capacity |
| binary audio frames | normalized F32LE frames accepted by `stream_write` (wire PCM16 converted to F32 by host) |
| `input.eof` | `stream_finish` |
| `transcript` | `LOOM_SERVE_RECOGNITION_EVENT_TRANSCRIPT` (segment id/revision/final, optional evidence) |
| `activity` | `LOOM_SERVE_RECOGNITION_EVENT_ACTIVITY` (`begin`,`end`,`speech_probability`) |
| `observation` | **proposed extension** to typed events (currently no native score/observation kind) |
| `events.ack` | `stream_peek`/`stream_consume` ownership/read credit |
| `completed.statistics` | `loom_serve_recognition_stream_statistics_t` |
| `cancel`/disconnect | caller close / cancellation lifecycle |

See [upstream-alignment.md](upstream-alignment.md) for open questions and the
upstream `#2056` realtime alignment plan.
