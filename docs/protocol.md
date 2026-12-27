# Candidate protocol: `loom.stream.v1` (draft)

Status: **draft for spike**, 2026-12-27. This is a candidate wire profile for
Loom streaming recognition/observations, intended to align with Loom's native
continuing `recognition` stream service and upstream realtime work
(`hrx-system` `#2056`). Names, framing and event fields are deliberately kept
close to Loom's native contract and may change after the prototype and lead
consultation.

## Design principles

1. **Mirror Loom's native stream semantics**, not a new model API:
   - continuing normalized audio input with explicit credits/backpressure;
   - explicit EOF/flush (packet/message boundaries never imply padding or
     end-of-utterance);
   - typed, source-ordered events with transcript segment revisions and
     explicit final flags;
   - activity observations over exact input-frame intervals, partitioning the
     acknowledged prefix;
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

## Transport (v0 candidate)

- Endpoint: WebSocket `/v1/stream` (name tentative; align with upstream
  `/v1/realtime` after inspecting `#2056`). Loopback/Tailscale-only in
  media-hub deployments.
- Text messages: UTF-8 JSON objects with a `type` field (`*.open`,
  `*.opened`, `input.credit`, `input.eof`, `events.ack`, `cancel`, `error`,
  `completed`, typed event messages).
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
accounting and event intervals are in this geometry.

## Lifecycle

```
client                                  server
  |-- stream.open ---------------------->|
  |<--------------------------- opened --|  (stream_id, geometry, outputs, limits)
  |<------------------------ input.credit|  (initial input frame credit; repeated on advance)
  |-- binary audio frame --------------->|  (start_frame contiguous; never exceeds credit)
  |<-- transcript/activity/observation --|  (source-ordered, seq, revisions)
  |-- events.ack {seq} ----------------->|  (consume; enables further model work)
  |-- input.eof ------------------------->|  (explicit EOF; source flushes lookahead)
  |<-- final events ... ------------------|
  |<-------------------------- completed -|  (final transcript, status, statistics)
  |-- cancel / disconnect --------------->|  (stops stream; bounded cleanup)
  |<------------------------- error ------|  (terminal failure; retryable hint)
```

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
`outputs` selects a nonempty subset of the source's capabilities. It may be
omitted to request every advertised output. `language`/`prompt`/`options`
follow Loom recognition request options (UTF-8; source-defined). `input`
declares the geometry the client intends to send and must match the opened
`stream_geometry` in v0.

- Binary audio frame: 16-byte header + interleaved PCM payload. `start_frame`
  is cumulative from stream start and must be contiguous; a frame may not
  exceed the currently granted input credit. A frame boundary does not imply
  padding, utterance end or EOF.
- `events.ack {up_to_seq, type:"events.ack"}`: consumes all server events with
  `seq <= up_to_seq`. The server bounds unread/unacked events and makes a
  stalled consumer ineligible for further model work (mirrors Loom native
  `stream_consume`/output-wait behavior). Clients may batch ack; default ack
  immediately after handling an event in the spike client.
- `input.eof {type:"input.eof"}`: explicit end of input after the last
  accepted frame; source flushes lookahead/remainders and emits final events.
  Repeated EOF is harmless.
- `cancel {type:"cancel", reason?}`: cancel the stream; server stops
  scheduling and retires accepted work. Disconnect is an implicit cancel.
- `ping {type:"ping", ts?}` → `pong`.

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
  binary frame subtracts its frame count). Initial credit is granted after
  `opened`. Server sends more credit as native stream credit advances; client
  waits when `available < frame_count`.
- `transcript {type:"transcript", seq, segment_id, revision, final, text,
  begin_frame?, end_frame?, ...}`: source transcript segment observation.
  `segment_id` identifies the segment; `revision` increases for replacements
  of the same segment; `final: true` commits that segment's text. Multiple
  segments are ordered by input time; the final transcript document joins
  finalized segments in input order with `\n` (matching Loom finite HTTP).
  Optional word timing/speaker evidence may be carried when the source
  supplies it.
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
    bounds the audio considered; optional `horizon_ms` supports semantic-VAD
    / time-to-next-speech style heads.
  - Observations are source-ordered with other events; unlike activity they
    are not required to tile all input. Multiple named observations per
    window are allowed.
  - `turn_complete`/EOU values are advisory; the server never commits a turn.
    Consumer policy combines value, silence duration, action delay and
    timeout.
- `completed {type:"completed", stream_id, input_frames, transcript,
  statistics}`: terminal success after EOF and source completion. `transcript`
  is the final document assembled from finalized segments. `statistics`
  carries the source/model-reported host timings and counts analogous to
  Loom's recognition stream statistics (`first_transcript_ms`,
  `recognition_complete_ms`, `service_ms`, event counts, input/output waits,
  batch shape, etc.).
- `error {type:"error", code, message, retryable?, request_id?, stream_id?}`:
  terminal failure or rejected open (stable string codes, e.g.
  `model_not_found`, `unsupported_output`, `unsupported_geometry`,
  `sequence_error`, `flow_control_violation`, `input_limit`,
  `source_error`, `cancelled`). HTTP-like status vs WS close behavior to be
  settled in the spike.
- `cancelled {type:"cancelled", stream_id}`: optional terminal acknowledgement
  for graceful cancel before close.
- `pong {type:"pong", ts?}`.

## Event ordering and invariants

- Events carry strictly increasing `seq` per stream, assigned on publication.
- Transcript revisions for one `segment_id` carry increasing `revision`; a
  `final: true` revision is terminal for that segment (no later revisions).
- Activity observations cover acknowledged input in order and partition it;
  lookahead remains unconsumed until its observation is established.
- `observation.frame`/windows refer to input geometry frames; no event claims
  future/unacknowledged audio.
- Credits and unacked-event limits bound memory and make slow consumers stop
  model work rather than dropping observations.
- EOF is explicit; closing/cancelling retires accepted work; no implicit
  model state leak across streams.
- The server never decides turn commit/cancel; it only emits observations and
  transcript events.

## First backend and observations

The first real backend for the spike is the existing **Moonshine Streaming
Tiny** Loom model package (`hrx-library`, MIT, 16 kHz mono, streaming
incremental encoder/decoder, 40.96 s / 4 streams per request) hosted through a
minimal continuing-input host. Moonshine emits transcript revisions (and
whatever activity/observation support the package exposes); it has no EOU
head, so `observation` events will be exercised by the fixture backend first
and by later model fan-out (e.g. Parakeet Realtime EOU 120M `<EOU>` token,
Kyutai semantic-VAD horizons, Smart Turn/turn-1 score sources).

Half-streaming Granite and Qwen3-ASR packages will use the same continuing
input contract: feed packets during speech to update encoder/decoder state,
then finish with a short finalization phase. Their model packages own the
cached-state details; the wire protocol stays generic.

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
