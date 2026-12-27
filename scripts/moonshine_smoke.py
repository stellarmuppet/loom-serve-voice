#!/usr/bin/env python3
"""Stdlib-only loom.stream.v1 smoke client for the Moonshine streaming backend.

Sends a 16 kHz mono PCM16 recording through the WebSocket `/v1/stream`
endpoint with flow control (`input.credit` / `events.ack`), then prints the
final transcript and stream statistics. Intended for manual/GPU 0 validation.
"""

import argparse
import base64
import hashlib
import json
import os
import select
import socket
import struct
import sys
import time


WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class WsClient:
    def __init__(self, host: str, port: int, timeout: float = 60.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.settimeout(timeout)
        self.timeout = timeout
        self.buffer = bytearray()
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        request = (
            "GET /v1/stream HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        ).encode("ascii")
        self.sock.sendall(request)
        while b"\r\n\r\n" not in self.buffer:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("connection closed during handshake")
            self.buffer.extend(chunk)
        head, _, rest = bytes(self.buffer).partition(b"\r\n\r\n")
        self.buffer = bytearray(rest)
        if not head.startswith(b"HTTP/1.1 101"):
            raise RuntimeError(f"handshake failed: {head!r}")
        expected = base64.b64encode(
            hashlib.sha1((key + WS_GUID).encode("ascii")).digest()
        ).decode("ascii")
        if f"Sec-WebSocket-Accept: {expected}".encode("ascii") not in head:
            raise RuntimeError("bad Sec-WebSocket-Accept")

    def close(self):
        if self.sock is not None:
            try:
                self._send_frame(0x8, b"")
            except OSError:
                pass
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def _send_frame(self, opcode: int, payload: bytes):
        header = bytearray([0x80 | opcode])
        length = len(payload)
        if length <= 125:
            header.append(0x80 | length)
        elif length <= 0xFFFF:
            header.append(0x80 | 126)
            header.extend(struct.pack(">H", length))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack(">Q", length))
        mask = os.urandom(4)
        header.extend(mask)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def send_text(self, obj):
        self._send_frame(0x1, json.dumps(obj, separators=(",", ":")).encode())

    def send_binary(self, data: bytes):
        self._send_frame(0x2, data)

    def _read_exact(self, count: int) -> bytes:
        while len(self.buffer) < count:
            chunk = self.sock.recv(max(4096, count - len(self.buffer)))
            if not chunk:
                raise RuntimeError("connection closed")
            self.buffer.extend(chunk)
        out = bytes(self.buffer[:count])
        del self.buffer[:count]
        return out

    def read_message(self):
        """Returns (kind, payload): kind 'text', 'binary', 'close' or None."""
        while True:
            b0, b1 = self._read_exact(2)
            fin = b0 & 0x80
            opcode = b0 & 0x0F
            masked = b1 & 0x80
            length = b1 & 0x7F
            if length == 126:
                length = struct.unpack(">H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack(">Q", self._read_exact(8))[0]
            if masked:
                raise RuntimeError("server frame unexpectedly masked")
            payload = self._read_exact(length) if length else b""
            if opcode == 0x8:
                return "close", payload
            if opcode == 0x9:
                self._send_frame(0xA, payload)
                continue
            if opcode == 0xA:
                continue
            if opcode == 0x1:
                return "text", payload.decode("utf-8")
            if opcode == 0x2:
                return "binary", payload
            if not fin:
                raise RuntimeError("unexpected fragmented server frame")
            return None, payload


def make_audio_frame(start_frame: int, pcm: bytes) -> bytes:
    frames = len(pcm) // 2
    header = struct.pack(
        "<BBBB IQ",
        1,  # version
        1,  # kind input
        1,  # pcm16le
        1,  # channels
        16000,
        start_frame,
    )
    return header + pcm


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--model", default="moonshine")
    parser.add_argument(
        "--pcm",
        default="/home/stella/media-hub-ws/sources/hrx-library/model/"
        "moonshine-ai/moonshine-streaming-tiny/test/short.pcm",
    )
    parser.add_argument("--chunk-frames", type=int, default=320)
    parser.add_argument("--timeout", type=float, default=180.0)
    parser.add_argument("--expect", default="")
    args = parser.parse_args()

    pcm = open(args.pcm, "rb").read()
    if len(pcm) % 2:
        raise SystemExit("PCM16 file has odd byte length")
    total_frames = len(pcm) // 2

    client = WsClient(args.host, args.port, timeout=args.timeout)
    started = time.monotonic()
    request_id = f"smoke-{int(started * 1000)}"
    client.send_text(
        {
            "type": "stream.open",
            "request_id": request_id,
            "model": args.model,
            "outputs": ["transcript"],
            "input": {"sample_rate": 16000, "channels": 1, "format": "pcm16le"},
        }
    )

    opened = None
    stream_id = None
    credit = 0
    sent_frames = 0
    completed = None
    transcript_events = []
    first_transcript_at = None
    opened_at = None
    eof_sent = False
    last_seq = 0
    pending_events = 0

    debug = os.environ.get("SMOKE_DEBUG") == "1"
    last_debug = 0.0
    try:
        while completed is None:
            if debug:
                now = time.monotonic()
                if now - last_debug > 0.5:
                    last_debug = now
                    print(
                        f"[debug] sent={sent_frames}/{total_frames} credit={credit} "
                        f"eof={eof_sent} events={len(transcript_events)}",
                        file=sys.stderr,
                        flush=True,
                    )
            if opened is None:
                timeout = args.timeout
            else:
                timeout = 0.05
            readable = bool(client.buffer)
            if not readable:
                ready, _, _ = select.select([client.sock], [], [], timeout)
                readable = bool(ready)
            if readable:
                kind, payload = client.read_message()
                if kind == "close":
                    raise RuntimeError(
                        "server closed stream before completed "
                        f"(opened={opened is not None}, sent_frames={sent_frames}, "
                        f"events={len(transcript_events)})"
                    )
                if kind != "text":
                    continue
                message = json.loads(payload)
                msg_type = message.get("type")
                if msg_type == "opened":
                    opened = message
                    opened_at = time.monotonic()
                    stream_id = message.get("stream_id")
                elif msg_type == "input.credit":
                    credit += int(message["frames"])
                elif msg_type == "transcript":
                    seq = int(message["seq"])
                    last_seq = max(last_seq, seq)
                    pending_events += 1
                    if first_transcript_at is None:
                        first_transcript_at = time.monotonic()
                    transcript_events.append(message)
                    client.send_text({"type": "events.ack", "up_to_seq": last_seq})
                    pending_events = 0
                elif msg_type in ("activity", "observation"):
                    seq = int(message["seq"])
                    last_seq = max(last_seq, seq)
                    pending_events += 1
                    client.send_text({"type": "events.ack", "up_to_seq": last_seq})
                    pending_events = 0
                elif msg_type == "completed":
                    completed = message
                elif msg_type == "error":
                    raise RuntimeError(f"server error: {message}")
                elif msg_type == "cancelled":
                    raise RuntimeError(f"server cancelled: {message}")
            if opened is not None and not eof_sent:
                while sent_frames < total_frames and credit >= 1:
                    chunk = min(
                        args.chunk_frames, total_frames - sent_frames, credit
                    )
                    raw = pcm[sent_frames * 2 : (sent_frames + chunk) * 2]
                    client.send_binary(make_audio_frame(sent_frames, raw))
                    sent_frames += chunk
                    credit -= chunk
                    if credit < 1:
                        break
                if sent_frames >= total_frames and credit >= 0:
                    client.send_text({"type": "input.eof"})
                    eof_sent = True
                    credit = 0
    finally:
        client.close()

    finished = time.monotonic()
    transcript = completed.get("transcript", "")
    statistics = completed.get("statistics", {})
    result = {
        "stream_id": stream_id,
        "model": args.model,
        "input_frames": total_frames,
        "transcript": transcript,
        "transcript_events": len(transcript_events),
        "server_first_transcript_ms": statistics.get("first_transcript_ms"),
        "server_service_ms": statistics.get("service_ms"),
        "server_stream_complete_ms": statistics.get("stream_complete_ms"),
        "opened_to_first_transcript_ms": (
            round((first_transcript_at - opened_at) * 1000.0, 3)
            if opened_at is not None and first_transcript_at is not None
            else None
        ),
        "wall_open_to_complete_ms": round((finished - started) * 1000.0, 3),
        "statistics": statistics,
    }
    print(json.dumps(result, indent=2, sort_keys=True))
    if args.expect and transcript != args.expect:
        print(
            f"transcript mismatch:\n  got:      {transcript!r}\n"
            f"  expected: {args.expect!r}",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
