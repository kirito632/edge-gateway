#!/usr/bin/env python3
"""
ESP32-S3 Edge Gateway — Wokwi & 真机通用 MQTT 自动化压测与基准采集工具

特点：
- 纯 Python 3 标准库实现（内置轻量 MQTT 3.1.1 客户端，支持 mqtt:// 与 mqtts://），零第三方依赖。
- 适配 Wokwi 默认配置（broker.emqx.io:1883），后续切换真机仅需调整 --env hw / --broker / --hmac-key。
- 覆盖四大压测场景：
  1. steady    : 稳态采样实时性（P50/P95/P99/Max Jitter）、(boot, seq) 连续性、堆/栈水位基线
  2. cmd_burst : 下行控制面抗冲击压测（合法/非法/畸形/重放指令混合注入、RTT 分位数、背压与双核隔离）
  3. backfill  : 断网积压与 QoS1 补传吞吐（交互引导 Wokwi [N] 键断网/复网，测条/秒、清空耗时、零丢核对）
  4. soak      : 长时间拷机（周期性采集 free_heap / min_free_heap / stack_hwm，检测意外重启与内存衰减）

用法示例：
  # 1. Wokwi 快速全链路压测（不含手动断网，自动跑 steady + cmd_burst）
  python tools/wokwi_stress_bench.py --mode quick

  # 2. Wokwi 完整压测（含交互式按 [N] 键断网补传测试）
  python tools/wokwi_stress_bench.py --mode all

  # 3. 单独测断网补传吞吐
  python tools/wokwi_stress_bench.py --mode backfill --offline-sec 30

  # 4. 后续真机 1 小时拷机（带 HMAC 签名密钥与自定义 Broker）
  python tools/wokwi_stress_bench.py --env hw --mode soak --duration 3600 --broker mqtts://your-broker:8883 --hmac-key <hex_or_utf8_key>
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import hashlib
import hmac
import json
import math
import os
import queue
import random
import socket
import ssl
import struct
import sys
import threading
import time
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, List, Optional, Tuple
from urllib.parse import urlparse


# ---------------------------------------------------------------------------
# 轻量 MQTT 3.1.1 客户端（纯标准库，支持 QoS0/QoS1 与 mqtt/mqtts）
# ---------------------------------------------------------------------------

def encode_remaining_length(length: int) -> bytes:
    if length < 0 or length > 268435455:
        raise ValueError(f"MQTT remaining length out of range: {length}")
    out = bytearray()
    while True:
        encoded = length % 128
        length //= 128
        if length > 0:
            encoded |= 0x80
        out.append(encoded)
        if length == 0:
            break
    return bytes(out)


def decode_remaining_length(read_byte: Callable[[], int]) -> int:
    multiplier = 1
    value = 0
    for _ in range(4):
        b = read_byte()
        value += (b & 0x7F) * multiplier
        if (b & 0x80) == 0:
            return value
        multiplier *= 128
    raise ValueError("Malformed MQTT remaining length")


def encode_utf8_str(s: str) -> bytes:
    raw = s.encode("utf-8")
    return struct.pack("!H", len(raw)) + raw


def build_connect_packet(
    client_id: str,
    keepalive: int = 30,
    username: Optional[str] = None,
    password: Optional[str] = None,
) -> bytes:
    flags = 0x02  # Clean Session
    payload = bytearray(encode_utf8_str(client_id))
    if username is not None:
        flags |= 0x80
        payload.extend(encode_utf8_str(username))
    if password is not None:
        flags |= 0x40
        payload.extend(encode_utf8_str(password))
    var_header = encode_utf8_str("MQTT") + struct.pack("!BBH", 4, flags, keepalive)
    body = var_header + bytes(payload)
    return bytes([0x10]) + encode_remaining_length(len(body)) + body


def build_subscribe_packet(packet_id: int, topics: List[Tuple[str, int]]) -> bytes:
    body = bytearray(struct.pack("!H", packet_id))
    for topic, qos in topics:
        body.extend(encode_utf8_str(topic))
        body.append(qos & 0x03)
    return bytes([0x82]) + encode_remaining_length(len(body)) + bytes(body)


def build_publish_packet(topic: str, payload: bytes, qos: int = 0, packet_id: Optional[int] = None) -> bytes:
    flags = (qos & 0x03) << 1
    header_byte = 0x30 | flags
    body = bytearray(encode_utf8_str(topic))
    if qos > 0:
        if packet_id is None:
            raise ValueError("packet_id required for QoS > 0")
        body.extend(struct.pack("!H", packet_id))
    body.extend(payload)
    return bytes([header_byte]) + encode_remaining_length(len(body)) + bytes(body)


def build_puback_packet(packet_id: int) -> bytes:
    return struct.pack("!BBH", 0x40, 2, packet_id)


def parse_publish_body(header_byte: int, body: bytes) -> Tuple[str, bytes, int, Optional[int]]:
    qos = (header_byte >> 1) & 0x03
    if len(body) < 2:
        raise ValueError("Truncated PUBLISH topic length")
    tlen = struct.unpack("!H", body[:2])[0]
    pos = 2 + tlen
    if pos > len(body):
        raise ValueError("Truncated PUBLISH topic")
    topic = body[2:pos].decode("utf-8", errors="replace")
    pkt_id: Optional[int] = None
    if qos > 0:
        if pos + 2 > len(body):
            raise ValueError("Truncated PUBLISH packet_id")
        pkt_id = struct.unpack("!H", body[pos:pos + 2])[0]
        pos += 2
    return topic, body[pos:], qos, pkt_id


class MiniMqttClient:
    """线程安全的轻量级 MQTT 3.1.1 客户端。"""

    def __init__(
        self,
        broker_uri: str,
        client_id: str,
        username: Optional[str] = None,
        password: Optional[str] = None,
        keepalive: int = 30,
        timeout: float = 10.0,
    ) -> None:
        parsed = urlparse(broker_uri)
        self.scheme = parsed.scheme.lower() or "mqtt"
        self.host = parsed.hostname or "broker.emqx.io"
        self.port = parsed.port or (8883 if self.scheme == "mqtts" else 1883)
        self.client_id = client_id
        self.username = username
        self.password = password
        self.keepalive = keepalive
        self.timeout = timeout

        self._sock: Optional[socket.socket] = None
        self._send_lock = threading.Lock()
        self._running = False
        self._reader_thread: Optional[threading.Thread] = None
        self._ping_thread: Optional[threading.Thread] = None
        self._next_pkt_id = 1
        self._pkt_lock = threading.Lock()
        self._puback_events: Dict[int, threading.Event] = {}
        self._suback_events: Dict[int, threading.Event] = {}
        self._on_message: Optional[Callable[[str, bytes, float], None]] = None
        self._last_tx = time.monotonic()

    def set_message_callback(self, cb: Callable[[str, bytes, float], None]) -> None:
        self._on_message = cb

    def _alloc_pkt_id(self) -> int:
        with self._pkt_lock:
            pid = self._next_pkt_id
            self._next_pkt_id = 1 if pid >= 65535 else pid + 1
            return pid

    def _recv_exact(self, n: int) -> bytes:
        assert self._sock is not None
        buf = bytearray()
        while len(buf) < n:
            chunk = self._sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("MQTT socket closed by peer")
            buf.extend(chunk)
        return bytes(buf)

    def _send_all(self, data: bytes) -> None:
        with self._send_lock:
            if not self._sock:
                raise ConnectionError("MQTT not connected")
            self._sock.sendall(data)
            self._last_tx = time.monotonic()

    def connect(self) -> None:
        raw_sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        if self.scheme == "mqtts":
            ctx = ssl.create_default_context()
            raw_sock = ctx.wrap_socket(raw_sock, server_hostname=self.host)
        raw_sock.settimeout(self.timeout)
        self._sock = raw_sock

        pkt = build_connect_packet(self.client_id, self.keepalive, self.username, self.password)
        self._send_all(pkt)

        hdr = self._recv_exact(2)
        if hdr[0] != 0x20 or hdr[1] != 2:
            raise ConnectionError(f"Unexpected CONNACK header: {hdr.hex()}")
        body = self._recv_exact(2)
        rc = body[1]
        if rc != 0:
            raise ConnectionError(f"MQTT CONNACK rejected, rc={rc}")

        self._sock.settimeout(1.0)
        self._running = True
        self._reader_thread = threading.Thread(target=self._reader_loop, name="mqtt-rx", daemon=True)
        self._ping_thread = threading.Thread(target=self._ping_loop, name="mqtt-ping", daemon=True)
        self._reader_thread.start()
        self._ping_thread.start()

    def subscribe(self, topics: List[Tuple[str, int]], timeout: float = 5.0) -> None:
        pid = self._alloc_pkt_id()
        ev = threading.Event()
        self._suback_events[pid] = ev
        self._send_all(build_subscribe_packet(pid, topics))
        if not ev.wait(timeout):
            self._suback_events.pop(pid, None)
            raise TimeoutError(f"SUBACK timeout for topics: {topics}")

    def publish(self, topic: str, payload: str | bytes, qos: int = 0, timeout: float = 5.0) -> None:
        raw = payload.encode("utf-8") if isinstance(payload, str) else payload
        if qos == 0:
            self._send_all(build_publish_packet(topic, raw, qos=0))
            return
        pid = self._alloc_pkt_id()
        ev = threading.Event()
        self._puback_events[pid] = ev
        self._send_all(build_publish_packet(topic, raw, qos=1, packet_id=pid))
        if not ev.wait(timeout):
            self._puback_events.pop(pid, None)
            raise TimeoutError(f"PUBACK timeout for topic={topic}")

    def close(self) -> None:
        self._running = False
        try:
            self._send_all(b"\xe0\x00")  # DISCONNECT
        except Exception:
            pass
        if self._sock:
            try:
                self._sock.close()
            except Exception:
                pass
            self._sock = None

    def _ping_loop(self) -> None:
        interval = max(5.0, self.keepalive * 0.6)
        while self._running:
            time.sleep(1.0)
            if not self._running:
                break
            if time.monotonic() - self._last_tx >= interval:
                try:
                    self._send_all(b"\xc0\x00")  # PINGREQ
                except Exception:
                    break

    def _reader_loop(self) -> None:
        while self._running and self._sock:
            try:
                first = self._recv_exact(1)[0]
            except socket.timeout:
                continue
            except Exception:
                break

            try:
                rem_len = decode_remaining_length(lambda: self._recv_exact(1)[0])
                body = self._recv_exact(rem_len) if rem_len > 0 else b""
            except Exception:
                break

            pkt_type = (first >> 4) & 0x0F
            rx_mono = time.monotonic()

            if pkt_type == 3:  # PUBLISH
                try:
                    topic, payload, qos, pkt_id = parse_publish_body(first, body)
                    if qos == 1 and pkt_id is not None:
                        self._send_all(build_puback_packet(pkt_id))
                    if self._on_message:
                        self._on_message(topic, payload, rx_mono)
                except Exception:
                    pass
            elif pkt_type == 4 and len(body) >= 2:  # PUBACK
                pid = struct.unpack("!H", body[:2])[0]
                ev = self._puback_events.pop(pid, None)
                if ev:
                    ev.set()
            elif pkt_type == 9 and len(body) >= 2:  # SUBACK
                pid = struct.unpack("!H", body[:2])[0]
                ev = self._suback_events.pop(pid, None)
                if ev:
                    ev.set()
            elif pkt_type == 13:  # PINGRESP
                pass


# ---------------------------------------------------------------------------
# 指令签名工具（与 main/cmd_auth.c 完全对齐）
# ---------------------------------------------------------------------------

def canonicalize_cmd_json(obj: Dict[str, Any]) -> str:
    """按 ASCII 排序键紧凑序列化（剔除 sig 字段），与固件 cmd_auth.c 一致。"""
    filtered = {k: obj[k] for k in sorted(obj.keys()) if k != "sig"}
    return json.dumps(filtered, separators=(",", ":"), ensure_ascii=False)


def sign_command(cmd_obj: Dict[str, Any], hmac_key: Optional[str], nonce: Optional[str] = None, ts: Optional[int] = None) -> Dict[str, Any]:
    out = dict(cmd_obj)
    if not hmac_key:
        return out
    out["ts"] = int(time.time()) if ts is None else ts
    out["nonce"] = nonce or f"b{int(time.time() * 1000)}_{random.randint(1000, 9999)}"
    canonical = canonicalize_cmd_json(out)
    sig = hmac.new(hmac_key.encode("utf-8"), canonical.encode("utf-8"), hashlib.sha256).hexdigest()
    out["sig"] = sig
    return out


# ---------------------------------------------------------------------------
# 统计与序列号分析
# ---------------------------------------------------------------------------

def percentile(values: List[float], p: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    k = (len(s) - 1) * (p / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return float(s[int(k)])
    return float(s[f] * (c - k) + s[c] * (k - f))


def parse_telemetry_payload(raw: bytes) -> List[Dict[str, Any]]:
    """兼容单条遥测 JSON 对象与批量补传 JSON 数组。"""
    data = json.loads(raw.decode("utf-8"))
    if isinstance(data, dict):
        return [data]
    if isinstance(data, list):
        return [x for x in data if isinstance(x, dict)]
    return []


@dataclass
class SeqAuditResult:
    total_records: int = 0
    unique_records: int = 0
    missing_gaps: int = 0
    out_of_order: int = 0
    duplicates: int = 0
    boot_changes: int = 0
    first_pair: Optional[Tuple[int, int]] = None
    last_pair: Optional[Tuple[int, int]] = None


def audit_sequence_pairs(pairs: List[Tuple[int, int]]) -> SeqAuditResult:
    res = SeqAuditResult(total_records=len(pairs))
    if not pairs:
        return res
    res.first_pair = pairs[0]
    res.last_pair = pairs[-1]

    seen = set()
    prev_boot, prev_seq = pairs[0]
    seen.add((prev_boot, prev_seq))

    for boot, seq in pairs[1:]:
        if (boot, seq) in seen:
            res.duplicates += 1
        else:
            seen.add((boot, seq))

        if boot != prev_boot:
            res.boot_changes += 1
        else:
            delta = seq - prev_seq
            if delta > 1:
                res.missing_gaps += (delta - 1)
            elif delta < 0:
                res.out_of_order += 1
        prev_boot, prev_seq = boot, seq

    res.unique_records = len(seen)
    return res


def evaluate_cmd_burst_acks(
    acks: List[Tuple[Dict[str, Any], float]],
    sent_meta: Dict[str, Tuple[str, float, bool]],
    malformed_sent: int,
    replay_sent: int,
) -> Dict[str, Any]:
    """统一统计 cmd_burst 回执，避免重放帧与原 req_id 去重冲突。"""
    rtts: List[float] = []
    valid_ok = 0
    invalid_rejected = 0
    malformed_acks = 0
    replay_rejected = 0
    matched_ids = set()

    for ack_obj, rx_mono in acks:
        rid = str(ack_obj.get("req_id", ""))
        if rid == "none" and ack_obj.get("err") == "invalid_json":
            malformed_acks += 1
            continue
        if ack_obj.get("ok") is False and ack_obj.get("err") == "auth_replay":
            replay_rejected += 1
            invalid_rejected += 1
            continue
        if rid in sent_meta and rid not in matched_ids:
            matched_ids.add(rid)
            _, tx_mono, expect_ok = sent_meta[rid]
            rtts.append(max(0.0, (rx_mono - tx_mono) * 1000.0))
            if expect_ok and ack_obj.get("ok") is True:
                valid_ok += 1
            elif (not expect_ok) and ack_obj.get("ok") is False:
                invalid_rejected += 1

    total_tracked = len(sent_meta) + malformed_sent + replay_sent
    total_acked = len(matched_ids) + malformed_acks + replay_rejected
    dropped_or_backpressured = max(0, total_tracked - total_acked)
    return {
        "total_tracked": total_tracked,
        "total_acked": total_acked,
        "dropped_or_backpressured": dropped_or_backpressured,
        "valid_ok": valid_ok,
        "invalid_rejected": invalid_rejected,
        "malformed_acks": malformed_acks,
        "replay_rejected": replay_rejected,
        "rtts": rtts,
    }


def compute_interval_stats(timestamps_ms: List[float], expected_ms: Optional[float] = None) -> Dict[str, float]:
    if len(timestamps_ms) < 2:
        return {"count": 0, "mean_ms": 0.0, "p50_ms": 0.0, "p95_ms": 0.0, "p99_ms": 0.0, "max_ms": 0.0, "max_abs_jitter_ms": 0.0}
    deltas = [timestamps_ms[i] - timestamps_ms[i - 1] for i in range(1, len(timestamps_ms)) if timestamps_ms[i] >= timestamps_ms[i - 1]]
    if not deltas:
        return {"count": 0, "mean_ms": 0.0, "p50_ms": 0.0, "p95_ms": 0.0, "p99_ms": 0.0, "max_ms": 0.0, "max_abs_jitter_ms": 0.0}
    ref = expected_ms if (expected_ms and expected_ms > 0) else percentile(deltas, 50)
    jitters = [abs(d - ref) for d in deltas]
    return {
        "count": len(deltas),
        "mean_ms": sum(deltas) / len(deltas),
        "p50_ms": percentile(deltas, 50),
        "p95_ms": percentile(deltas, 95),
        "p99_ms": percentile(deltas, 99),
        "max_ms": max(deltas),
        "p95_jitter_ms": percentile(jitters, 95),
        "max_abs_jitter_ms": max(jitters),
    }


# ---------------------------------------------------------------------------
# 压测调度器
# ---------------------------------------------------------------------------

@dataclass
class BenchEvent:
    topic: str
    payload: bytes
    rx_mono: float


class GatewayBenchRunner:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        cid = f"gw_bench_{random.randint(10000, 99999)}"
        self.client = MiniMqttClient(
            broker_uri=args.broker,
            client_id=cid,
            username=args.username,
            password=args.password,
        )
        self.events: "queue.Queue[BenchEvent]" = queue.Queue()
        self.ack_waiters: Dict[str, "queue.Queue[Tuple[Dict[str, Any], float]]"] = {}
        self.ack_lock = threading.Lock()
        self.all_acks: List[Tuple[Dict[str, Any], float]] = []
        self.live_records: List[Tuple[Dict[str, Any], float]] = []
        self.history_records: List[Tuple[Dict[str, Any], float, int]] = []  # (rec, rx_mono, batch_size)
        self.recording = False
        self.rec_lock = threading.Lock()
        self.report_sections: Dict[str, Any] = {}
        self.soak_samples: List[Dict[str, Any]] = []

    def start(self) -> None:
        self.client.set_message_callback(self._on_mqtt_message)
        print(f"[INFO] Connecting to {self.args.broker} ...")
        self.client.connect()
        self.client.subscribe([
            (self.args.live_topic, 0),
            (self.args.history_topic, 1),
            (self.args.ack_topic, 1),
        ])
        print(f"[INFO] Subscribed: live={self.args.live_topic}, history={self.args.history_topic}, ack={self.args.ack_topic}")

    def stop(self) -> None:
        self.client.close()

    def _on_mqtt_message(self, topic: str, payload: bytes, rx_mono: float) -> None:
        if topic == self.args.ack_topic:
            try:
                obj = json.loads(payload.decode("utf-8"))
            except Exception:
                return
            req_id = str(obj.get("req_id", ""))
            with self.ack_lock:
                if self.recording:
                    self.all_acks.append((obj, rx_mono))
                waiter = self.ack_waiters.get(req_id)
                if waiter is not None:
                    waiter.put((obj, rx_mono))
            return

        if topic == self.args.live_topic:
            try:
                recs = parse_telemetry_payload(payload)
            except Exception:
                return
            with self.rec_lock:
                if self.recording:
                    for r in recs:
                        self.live_records.append((r, rx_mono))
            return

        if topic == self.args.history_topic:
            try:
                recs = parse_telemetry_payload(payload)
            except Exception:
                return
            bsz = len(recs)
            with self.rec_lock:
                if self.recording:
                    for r in recs:
                        self.history_records.append((r, rx_mono, bsz))

    def _reset_buffers(self) -> None:
        with self.rec_lock:
            self.live_records.clear()
            self.history_records.clear()
        with self.ack_lock:
            self.all_acks.clear()

    def send_cmd_and_wait_ack(self, cmd_obj: Dict[str, Any], timeout: float = 8.0) -> Tuple[Optional[Dict[str, Any]], float]:
        req_id = str(cmd_obj["req_id"])
        q: "queue.Queue[Tuple[Dict[str, Any], float]]" = queue.Queue()
        with self.ack_lock:
            self.ack_waiters[req_id] = q
        signed = sign_command(cmd_obj, self.args.hmac_key)
        tx_mono = time.monotonic()
        try:
            self.client.publish(self.args.cmd_topic, json.dumps(signed, separators=(",", ":")), qos=1)
            ack_obj, rx_mono = q.get(timeout=timeout)
            return ack_obj, (rx_mono - tx_mono) * 1000.0
        except queue.Empty:
            return None, -1.0
        finally:
            with self.ack_lock:
                self.ack_waiters.pop(req_id, None)

    def fetch_status(self, tag: str, retries: int = 3) -> Tuple[Optional[Dict[str, Any]], float]:
        for attempt in range(1, retries + 1):
            req_id = f"st_{tag}_{attempt}_{random.randint(100, 999)}"
            ack, rtt = self.send_cmd_and_wait_ack({"req_id": req_id, "cmd": "get_status"}, timeout=8.0)
            if ack and ack.get("ok") is True:
                return ack, rtt
            time.sleep(0.5)
        return None, -1.0

    # --- 阶段 1: 稳态采样与双核基线 ---
    def run_steady(self, duration_s: int) -> Dict[str, Any]:
        print(f"\n=== [1/4] Steady Telemetry & Resource Baseline ({duration_s}s) ===")
        st_before, rtt_before = self.fetch_status("steady_start")
        if not st_before:
            print("[WARN] 未收到设备 get_status 回执，请确认 Wokwi/真机已连上同一个 Broker！")
        else:
            print(
                f"[INFO] Device online: fw={st_before.get('fw_ver')} part={st_before.get('partition')} "
                f"boot_id={st_before.get('boot_id')} interval={st_before.get('interval_ms')}ms "
                f"heap={st_before.get('free_heap')}B (min={st_before.get('min_free_heap')}B) rtt={rtt_before:.1f}ms"
            )

        expected_interval = float(st_before.get("interval_ms", 1000)) if st_before else 1000.0
        self._reset_buffers()
        self.recording = True
        t0 = time.monotonic()
        while time.monotonic() - t0 < duration_s:
            time.sleep(0.2)
        self.recording = False
        elapsed = time.monotonic() - t0

        st_after, _ = self.fetch_status("steady_end")

        with self.rec_lock:
            live_copy = list(self.live_records)
            hist_copy = list(self.history_records)

        live_pairs = [(int(r.get("boot", 0)), int(r.get("seq", 0))) for r, _ in live_copy]
        hist_pairs = [(int(r.get("boot", 0)), int(r.get("seq", 0))) for r, _, _ in hist_copy]
        live_rx_ms = [t * 1000.0 for _, t in live_copy]
        live_dev_ts = [float(r.get("ts", 0)) for r, _ in live_copy if "ts" in r]

        live_audit = audit_sequence_pairs(live_pairs)
        hist_audit = audit_sequence_pairs(hist_pairs)
        rx_stats = compute_interval_stats(live_rx_ms, expected_ms=expected_interval)
        dev_ts_stats = compute_interval_stats(live_dev_ts, expected_ms=expected_interval)

        result = {
            "duration_s": round(elapsed, 2),
            "expected_interval_ms": expected_interval,
            "live_count": len(live_copy),
            "live_rate_hz": round(len(live_copy) / elapsed, 3) if elapsed > 0 else 0.0,
            "history_count": len(hist_copy),
            "live_seq_audit": live_audit.__dict__,
            "history_seq_audit": hist_audit.__dict__,
            "live_rx_interval": rx_stats,
            "device_ts_interval": dev_ts_stats,
            "status_before": st_before,
            "status_after": st_after,
            "status_rtt_ms": round(rtt_before, 1),
        }
        print(
            f"[DONE] live={len(live_copy)} ({result['live_rate_hz']} msg/s, missing={live_audit.missing_gaps}), "
            f"history={len(hist_copy)} (missing={hist_audit.missing_gaps}, dup={hist_audit.duplicates}), "
            f"dev_ts P50={dev_ts_stats['p50_ms']:.1f}ms P99={dev_ts_stats['p99_ms']:.1f}ms "
            f"MaxJitter={dev_ts_stats['max_abs_jitter_ms']:.1f}ms"
        )
        self.report_sections["steady"] = result
        return result

    # --- 阶段 2: 下行控制面抗冲击压测 ---
    def run_cmd_burst(self, total_cmds: int, rate_hz: float) -> Dict[str, Any]:
        print(f"\n=== [2/4] Downlink Control-Plane Burst Stress ({total_cmds} cmds @ {rate_hz} msg/s) ===")
        st_before, _ = self.fetch_status("burst_start")
        boot_before = st_before.get("boot_id") if st_before else None
        heap_before = st_before.get("free_heap") if st_before else None

        self._reset_buffers()
        self.recording = True

        sent_meta: Dict[str, Tuple[str, float, bool]] = {}  # req_id -> (kind, tx_mono, expect_ok)
        interval_s = 1.0 / max(rate_hz, 0.5)
        replay_cached_payload: Optional[str] = None
        malformed_sent = 0
        replay_sent = 0

        t_start = time.monotonic()
        for i in range(total_cmds):
            req_id = f"b{i:03d}"
            mod = i % 6
            tx_mono = time.monotonic()

            if mod == 0:
                payload = json.dumps(sign_command({"req_id": req_id, "cmd": "get_status"}, self.args.hmac_key), separators=(",", ":"))
                sent_meta[req_id] = ("get_status", tx_mono, True)
            elif mod == 1:
                state = (i // 6) % 2
                payload = json.dumps(sign_command({"req_id": req_id, "cmd": "set_relay", "state": state}, self.args.hmac_key), separators=(",", ":"))
                sent_meta[req_id] = ("set_relay", tx_mono, True)
                if replay_cached_payload is None and self.args.hmac_key:
                    replay_cached_payload = payload
            elif mod == 2:
                payload = json.dumps(sign_command({"req_id": req_id, "cmd": "unknown_stress_cmd"}, self.args.hmac_key), separators=(",", ":"))
                sent_meta[req_id] = ("unknown_cmd", tx_mono, False)
            elif mod == 3:
                payload = json.dumps(sign_command({"req_id": req_id, "cmd": "set_interval", "value": 50}, self.args.hmac_key), separators=(",", ":"))
                sent_meta[req_id] = ("bad_range", tx_mono, False)
            elif mod == 4:
                payload = "{invalid_json_stress_frame"
                malformed_sent += 1
            else:
                if replay_cached_payload is not None:
                    payload = replay_cached_payload
                    replay_sent += 1
                else:
                    payload = json.dumps(sign_command({"req_id": req_id, "cmd": "set_relay", "state": 99}, self.args.hmac_key), separators=(",", ":"))
                    sent_meta[req_id] = ("bad_relay", tx_mono, False)

            self.client.publish(self.args.cmd_topic, payload, qos=1)
            next_due = t_start + (i + 1) * interval_s
            sleep_s = next_due - time.monotonic()
            if sleep_s > 0:
                time.sleep(sleep_s)

        # 等待设备消化队列中的剩余指令
        time.sleep(4.0)
        self.recording = False
        burst_wall_s = time.monotonic() - t_start

        st_after, _ = self.fetch_status("burst_end")
        boot_after = st_after.get("boot_id") if st_after else None
        heap_after = st_after.get("free_heap") if st_after else None

        with self.ack_lock:
            acks_copy = list(self.all_acks)
        with self.rec_lock:
            live_copy = list(self.live_records)

        ack_stats = evaluate_cmd_burst_acks(acks_copy, sent_meta, malformed_sent, replay_sent)
        rtts = ack_stats["rtts"]
        valid_ok = ack_stats["valid_ok"]
        invalid_rejected = ack_stats["invalid_rejected"]
        malformed_acks = ack_stats["malformed_acks"]
        total_tracked = ack_stats["total_tracked"]
        total_acked = ack_stats["total_acked"]
        dropped_or_backpressured = ack_stats["dropped_or_backpressured"]

        live_dev_ts = [float(r.get("ts", 0)) for r, _ in live_copy if "ts" in r]
        expected_interval = float(st_after.get("interval_ms", 1000)) if st_after else 1000.0
        live_during_burst = compute_interval_stats(live_dev_ts, expected_ms=expected_interval)

        result = {
            "total_sent": total_tracked,
            "target_rate_hz": rate_hz,
            "wall_s": round(burst_wall_s, 2),
            "acked_total": total_acked,
            "ack_ratio_pct": round(total_acked * 100.0 / total_tracked, 1) if total_tracked else 0.0,
            "backpressure_dropped": dropped_or_backpressured,
            "valid_ok": valid_ok,
            "invalid_rejected": invalid_rejected,
            "malformed_rejected": malformed_acks,
            "rtt_p50_ms": round(percentile(rtts, 50), 1),
            "rtt_p95_ms": round(percentile(rtts, 95), 1),
            "rtt_p99_ms": round(percentile(rtts, 99), 1),
            "rtt_max_ms": round(max(rtts), 1) if rtts else 0.0,
            "reboot_detected": (boot_before is not None and boot_after is not None and boot_before != boot_after),
            "heap_delta_bytes": (heap_after - heap_before) if (heap_before is not None and heap_after is not None) else None,
            "core1_live_during_burst": live_during_burst,
            "status_after": st_after,
        }
        print(
            f"[DONE] acked={total_acked}/{total_tracked} ({result['ack_ratio_pct']}%, "
            f"queue_backpressure_drop={dropped_or_backpressured}), "
            f"RTT P50={result['rtt_p50_ms']}ms P95={result['rtt_p95_ms']}ms Max={result['rtt_max_ms']}ms, "
            f"reboot={result['reboot_detected']}, heap_delta={result['heap_delta_bytes']}B"
        )
        self.report_sections["cmd_burst"] = result
        return result

    # --- 阶段 3: 断网积压与 QoS1 补传吞吐 ---
    def run_backfill(self, offline_sec: int, drain_timeout_sec: int) -> Dict[str, Any]:
        print(f"\n=== [3/4] Offline Backlog & QoS1 Backfill Throughput ===")
        st_before, _ = self.fetch_status("backfill_start")
        drained_before = int(st_before.get("cache_drained", 0)) if st_before else 0

        print("\n>>> 操作步骤 1：请在 Wokwi 界面按下红色 [N] 键（模拟断网，屏幕显示 SIM OFF）")
        if not self.args.non_interactive:
            input("    按下 [N] 键后，按 Enter 开始积压倒计时...")
        print(f"[INFO] 正在模拟断网积压 {offline_sec} 秒，请勿恢复联网...")
        for rem in range(offline_sec, 0, -5):
            print(f"    剩余 {rem}s ...", end="\r", flush=True)
            time.sleep(min(5, rem))
        print("    断网积压阶段结束。         ")

        self._reset_buffers()
        self.recording = True
        print("\n>>> 操作步骤 2：请再次按下红色 [N] 键恢复联网（屏幕显示 ONLINE）")
        if not self.args.non_interactive:
            input("    按下 [N] 键后，立即按 Enter 开始计量补传吞吐...")

        t_wait_start = time.monotonic()
        expected_interval = float(st_before.get("interval_ms", 1000)) if st_before else 1000.0
        first_rx: Optional[float] = None
        last_rx: Optional[float] = None
        drain_done_rx: Optional[float] = None
        last_count = 0
        last_probe_mono = t_wait_start
        probe_interval_s = 2.0
        cmd_sent_during_backfill = 0
        cmd_ok_during_backfill = 0
        cmd_rtts_during_backfill: List[float] = []
        st_drained_probe: Optional[Dict[str, Any]] = None

        while time.monotonic() - t_wait_start < drain_timeout_sec:
            time.sleep(0.5)
            with self.rec_lock:
                cur_count = len(self.history_records)
                if cur_count > 0:
                    first_rx = self.history_records[0][1]
                    last_rx = self.history_records[-1][1]
            if cur_count > last_count:
                last_count = cur_count
                print(f"    已接收 history 记录: {cur_count} 条 ...", end="\r", flush=True)

            # 周期性探测 cache_pending，同时作为补传期间的并发控制面 RTT 探针，
            # 避免复网后持续到达的稳态 history 包导致一直等满 drain_timeout。
            now_mono = time.monotonic()
            if cur_count > 0 and (now_mono - last_probe_mono) >= probe_interval_s:
                last_probe_mono = now_mono
                cmd_sent_during_backfill += 1
                st_probe, probe_rtt = self.fetch_status(f"bf_probe_{cmd_sent_during_backfill}", retries=1)
                if st_probe:
                    cmd_ok_during_backfill += 1
                    cmd_rtts_during_backfill.append(probe_rtt)
                    if int(st_probe.get("cache_pending", 1)) == 0:
                        st_drained_probe = st_probe
                        drain_done_rx = last_rx if last_rx is not None else time.monotonic()
                        break

        self.recording = False
        print("")
        st_after = st_drained_probe
        if not st_after:
            st_after, _ = self.fetch_status("backfill_end")
        drained_after = int(st_after.get("cache_drained", 0)) if st_after else drained_before

        with self.rec_lock:
            hist_copy = list(self.history_records)
            live_copy = list(self.live_records)

        pairs = [(int(r.get("boot", 0)), int(r.get("seq", 0))) for r, _, _ in hist_copy]
        audit = audit_sequence_pairs(pairs)
        batch_sizes = [bsz for _, _, bsz in hist_copy]

        # 精确补传窗口：首条到确认清空时的末条时间差（若仅 1 条则至少 0.001s）
        end_rx = drain_done_rx if drain_done_rx is not None else last_rx
        drain_window_s = max(0.001, (end_rx - first_rx)) if (first_rx is not None and end_rx is not None) else 0.0
        drained_delta = max(0, drained_after - drained_before)
        effective_count = drained_delta if drained_delta > 0 else len(hist_copy)
        throughput_rps = (effective_count / drain_window_s) if drain_window_s > 0 else 0.0

        live_dev_ts = [float(r.get("ts", 0)) for r, _ in live_copy if "ts" in r]
        live_during_backfill = compute_interval_stats(live_dev_ts, expected_ms=expected_interval)
        cmd_during_backfill = {
            "sent": cmd_sent_during_backfill,
            "ok": cmd_ok_during_backfill,
            "rtt_p50_ms": round(percentile(cmd_rtts_during_backfill, 50), 1),
            "rtt_p95_ms": round(percentile(cmd_rtts_during_backfill, 95), 1),
            "rtt_max_ms": round(max(cmd_rtts_during_backfill), 1) if cmd_rtts_during_backfill else 0.0,
        }

        result = {
            "offline_sec": offline_sec,
            "received_history_records": len(hist_copy),
            "device_cache_drained_delta": drained_delta,
            "device_cache_pending_after": int(st_after.get("cache_pending", -1)) if st_after else -1,
            "drain_window_s": round(drain_window_s, 2),
            "throughput_rec_per_sec": round(throughput_rps, 2),
            "avg_batch_size": round(sum(batch_sizes) / len(batch_sizes), 2) if batch_sizes else 0.0,
            "max_batch_size": max(batch_sizes) if batch_sizes else 0,
            "seq_audit": audit.__dict__,
            "live_count_during_backfill": len(live_copy),
            "live_during_backfill": live_during_backfill,
            "cmd_during_backfill": cmd_during_backfill,
            "status_after": st_after,
        }
        print(
            f"[DONE] history_rx={len(hist_copy)} (device_drained=+{result['device_cache_drained_delta']}, "
            f"pending={result['device_cache_pending_after']}), window={result['drain_window_s']}s, "
            f"throughput={result['throughput_rec_per_sec']} rec/s, avg_batch={result['avg_batch_size']}, "
            f"missing={audit.missing_gaps}, out_of_order={audit.out_of_order}, "
            f"live_rx={len(live_copy)} (MaxJitter={live_during_backfill['max_abs_jitter_ms']:.1f}ms), "
            f"cmd_probe={cmd_ok_during_backfill}/{cmd_sent_during_backfill} (MaxRTT={cmd_during_backfill['rtt_max_ms']}ms)"
        )
        self.report_sections["backfill"] = result
        return result

    # --- 阶段 4: 长时间稳定性拷机 ---
    def run_soak(self, duration_s: int, sample_interval_s: int) -> Dict[str, Any]:
        print(f"\n=== [4/4] Long-Running Soak Test ({duration_s}s, sample every {sample_interval_s}s) ===")
        self._reset_buffers()
        self.recording = True
        t0 = time.monotonic()
        next_sample = t0
        boot_ids = set()
        min_heap_observed: Optional[int] = None
        first_heap: Optional[int] = None
        last_heap: Optional[int] = None

        while True:
            now = time.monotonic()
            elapsed = now - t0
            if elapsed >= duration_s:
                break
            if now >= next_sample:
                st, rtt = self.fetch_status(f"soak_{int(elapsed)}", retries=2)
                if st:
                    b_id = st.get("boot_id")
                    if b_id is not None:
                        boot_ids.add(b_id)
                    fh = int(st.get("free_heap", 0))
                    mfh = int(st.get("min_free_heap", 0))
                    if first_heap is None:
                        first_heap = fh
                    last_heap = fh
                    min_heap_observed = mfh if min_heap_observed is None else min(min_heap_observed, mfh)
                    hwm = st.get("stack_hwm", {})
                    row = {
                        "elapsed_s": round(elapsed, 1),
                        "uptime_s": st.get("uptime_s", 0),
                        "boot_id": b_id,
                        "free_heap": fh,
                        "min_free_heap": mfh,
                        "cache_pending": st.get("cache_pending", 0),
                        "cache_drained": st.get("cache_drained", 0),
                        "rtt_ms": round(rtt, 1),
                        "hwm_sensor_poll": hwm.get("sensor_poll", 0),
                        "hwm_mqtt_live": hwm.get("mqtt_live", 0),
                        "hwm_mqtt_upload": hwm.get("mqtt_upload", 0),
                        "hwm_syslog_wr": hwm.get("syslog_wr", 0),
                        "hwm_ui_ctrl": hwm.get("ui_ctrl", 0),
                    }
                    self.soak_samples.append(row)
                    print(
                        f"    [t={row['elapsed_s']}s] heap={fh}B min={mfh}B "
                        f"pending={row['cache_pending']} rtt={row['rtt_ms']}ms"
                    )
                next_sample += sample_interval_s
            time.sleep(0.5)

        self.recording = False
        with self.rec_lock:
            live_copy = list(self.live_records)
            hist_copy = list(self.history_records)

        hist_audit = audit_sequence_pairs([(int(r.get("boot", 0)), int(r.get("seq", 0))) for r, _, _ in hist_copy])
        result = {
            "duration_s": duration_s,
            "status_samples": len(self.soak_samples),
            "unexpected_reboots": max(0, len(boot_ids) - 1),
            "first_free_heap": first_heap,
            "last_free_heap": last_heap,
            "heap_drift_bytes": (last_heap - first_heap) if (first_heap is not None and last_heap is not None) else None,
            "min_free_heap_observed": min_heap_observed,
            "live_received": len(live_copy),
            "history_received": len(hist_copy),
            "history_seq_audit": hist_audit.__dict__,
        }
        print(
            f"[DONE] soak samples={len(self.soak_samples)}, reboots={result['unexpected_reboots']}, "
            f"heap_drift={result['heap_drift_bytes']}B, min_heap={min_heap_observed}B, "
            f"history_missing={hist_audit.missing_gaps}"
        )
        self.report_sections["soak"] = result
        return result


# ---------------------------------------------------------------------------
# 报告渲染
# ---------------------------------------------------------------------------

def render_markdown_report(args: argparse.Namespace, sections: Dict[str, Any]) -> str:
    env_label = "Wokwi 仿真（虚拟时钟，吞吐/耗时仅供参考，以真机实测为准）" if args.env == "wokwi" else "ESP32-S3 真机实测"
    now_str = dt.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    lines = [
        f"# ESP32-S3 Edge Gateway 压测与基准报告",
        "",
        f"- **测试时间**：{now_str}",
        f"- **运行环境**：`{args.env}` — {env_label}",
        f"- **MQTT Broker**：`{args.broker}`",
        f"- **测试模式**：`{args.mode}`",
        f"- **HMAC 指令鉴权**：`{'Enabled' if args.hmac_key else 'Dev Bypass (unsigned)'}`",
        "",
    ]

    if "steady" in sections:
        s = sections["steady"]
        st = s.get("status_after") or s.get("status_before") or {}
        hwm = st.get("stack_hwm", {})
        dts = s["device_ts_interval"]
        la = s["live_seq_audit"]
        ha = s["history_seq_audit"]
        lines += [
            "## 1. 稳态采样实时性与资源水位基线 (`steady`)",
            "",
            "| 指标 | 实测值 | 说明 |",
            "|---|---|---|",
            f"| 观测时长 | `{s['duration_s']} s` | 目标采样周期 `{s['expected_interval_ms']:.0f} ms` |",
            f"| 实时通道 (`live` QoS0) | `{s['live_count']}` 条 (`{s['live_rate_hz']} msg/s`) | 缺口 `{la['missing_gaps']}` / 乱序 `{la['out_of_order']}` |",
            f"| 历史通道 (`history` QoS1) | `{s['history_count']}` 条 | 缺口 `{ha['missing_gaps']}` / 重复 `{ha['duplicates']}` |",
            f"| 设备采样周期 (P50 / P95 / P99 / Max) | `{dts['p50_ms']:.1f}` / `{dts['p95_ms']:.1f}` / `{dts['p99_ms']:.1f}` / `{dts['max_ms']:.1f} ms` | 最大绝对抖动 `{dts['max_abs_jitter_ms']:.1f} ms` |",
            f"| 固件版本 / 分区 / 复位原因 | `{st.get('fw_ver', '-')}` / `{st.get('partition', '-')}` / `{st.get('reset_reason', '-')}` | `coredump_part={st.get('coredump_part', '-')}` |",
            f"| 堆内存 (`free_heap` / `min_free_heap`) | `{st.get('free_heap', '-')}` B / `{st.get('min_free_heap', '-')}` B | `get_status` RTT `{s['status_rtt_ms']} ms` |",
            f"| 任务栈高水位余量 (`stack_hwm`) | `sensor_poll={hwm.get('sensor_poll', '-')}`B, `mqtt_live={hwm.get('mqtt_live', '-')}`B, `mqtt_upload={hwm.get('mqtt_upload', '-')}`B, `syslog_wr={hwm.get('syslog_wr', '-')}`B, `ui_ctrl={hwm.get('ui_ctrl', '-')}`B | 字节余量越高越安全 |",
            "",
        ]

    if "cmd_burst" in sections:
        c = sections["cmd_burst"]
        c1 = c["core1_live_during_burst"]
        lines += [
            "## 2. 下行控制面抗冲击压测 (`cmd_burst`)",
            "",
            "| 指标 | 实测值 | 说明 |",
            "|---|---|---|",
            f"| 注入规模与速率 | `{c['total_sent']}` 条 @ `{c['target_rate_hz']} msg/s` | 总耗时 `{c['wall_s']} s` |",
            f"| 回执送达率 / 队列背压丢弃 | `{c['acked_total']}/{c['total_sent']}` (`{c['ack_ratio_pct']}%`) / 丢弃 `{c['backpressure_dropped']}` | `s_cmd_queue` 深度 4，背压预期不崩溃 |",
            f"| 合法成功 / 业务拒绝 / 畸形拒绝 | `{c['valid_ok']}` / `{c['invalid_rejected']}` / `{c['malformed_rejected']}` | 混合异常输入防御验证 |",
            f"| 指令回执 RTT (P50 / P95 / P99 / Max) | `{c['rtt_p50_ms']}` / `{c['rtt_p95_ms']}` / `{c['rtt_p99_ms']}` / `{c['rtt_max_ms']} ms` | 含 Broker 往返与 QoS1 PUBACK |",
            f"| 冲击期间 Core 1 采样抖动 | P99 `{c1['p99_ms']:.1f} ms` / MaxJitter `{c1['max_abs_jitter_ms']:.1f} ms` | 验证双核隔离无拖慢 |",
            f"| 稳定性（意外重启 / 堆内存变化） | 重启=`{c['reboot_detected']}` / `heap_delta={c['heap_delta_bytes']} B` | 零 TWDT 复位、无明显泄漏 |",
            "",
        ]

    if "backfill" in sections:
        b = sections["backfill"]
        ba = b["seq_audit"]
        lb = b.get("live_during_backfill") or {}
        cb = b.get("cmd_during_backfill") or {}
        lines += [
            "## 3. 断网积压与 QoS1 补传吞吐 (`backfill`)",
            "",
            "| 指标 | 实测值 | 说明 |",
            "|---|---|---|",
            f"| 断网积压时长 | `{b['offline_sec']} s` | 手动 `[N]` 键切换 `SIM OFF -> ONLINE` |",
            f"| 补传接收条数 / 设备已排空增量 | `{b['received_history_records']}` 条 / `+{b['device_cache_drained_delta']}` 条 | 结束后 `cache_pending={b['device_cache_pending_after']}` |",
            f"| 补传清空窗口与吞吐 | `{b['drain_window_s']} s` / **`{b['throughput_rec_per_sec']} rec/s`** | 平均批量 `{b['avg_batch_size']}`（最大 `{b['max_batch_size']}`） |",
            f"| 序号完整性 (`(boot, seq)`) | 缺口 `{ba['missing_gaps']}` / 乱序 `{ba['out_of_order']}` / 重复 `{ba['duplicates']}` | 严格 FIFO 与 At-Least-Once 校验 |",
            f"| 补传期间实时通道 (`live` QoS0) | `{b.get('live_count_during_backfill', 0)}` 条 / P99 `{lb.get('p99_ms', 0.0):.1f} ms` / MaxJitter `{lb.get('max_abs_jitter_ms', 0.0):.1f} ms` | 验证补传不饿死实时遥测 |",
            f"| 补传期间并发控制面 (`cmd_probe`) | `{cb.get('ok', 0)}/{cb.get('sent', 0)}` / P50 `{cb.get('rtt_p50_ms', 0.0)}` / P95 `{cb.get('rtt_p95_ms', 0.0)}` / Max `{cb.get('rtt_max_ms', 0.0)} ms` | 观测历史补传对下行控制的队头阻塞 |",
            "",
        ]

    if "soak" in sections:
        k = sections["soak"]
        ka = k["history_seq_audit"]
        lines += [
            "## 4. 长时间稳定性拷机 (`soak`)",
            "",
            "| 指标 | 实测值 | 说明 |",
            "|---|---|---|",
            f"| 拷机时长与状态采样点数 | `{k['duration_s']} s` / `{k['status_samples']}` 次 | 周期性采集堆/栈水位 |",
            f"| 意外重启次数 (`boot_id` 跳变) | `{k['unexpected_reboots']}` 次 | 0 次为通过 |",
            f"| 堆内存趋势 (`first -> last / drift / min`) | `{k['first_free_heap']}` -> `{k['last_free_heap']}` B (`{k['heap_drift_bytes']} B`) / 最低 `{k['min_free_heap_observed']} B` | 确认无持续泄漏 |",
            f"| 遥测累计接收 (`live` / `history`) | `{k['live_received']}` / `{k['history_received']}` 条 | 历史缺口 `{ka['missing_gaps']}` / 重复 `{ka['duplicates']}` |",
            "",
        ]

    return "\n".join(lines)


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="ESP32-S3 Edge Gateway MQTT 压测与基准采集工具（Wokwi / 真机通用）")
    p.add_argument("--env", choices=["wokwi", "hw"], default="wokwi", help="运行环境标签（默认 wokwi，真机请传 hw）")
    p.add_argument("--mode", choices=["quick", "all", "steady", "cmd_burst", "backfill", "soak"], default="quick",
                   help="quick=steady+cmd_burst（全自动）；all=steady+cmd_burst+backfill；或指定单项模式")
    p.add_argument("--broker", default="mqtt://broker.emqx.io:1883", help="MQTT Broker URI (mqtt:// 或 mqtts://)")
    p.add_argument("--username", default=None, help="MQTT 用户名（可选）")
    p.add_argument("--password", default=None, help="MQTT 密码（可选）")
    p.add_argument("--live-topic", default="esp32s3/edge_gateway/telemetry/live")
    p.add_argument("--history-topic", default="esp32s3/edge_gateway/telemetry/history")
    p.add_argument("--cmd-topic", default="esp32s3/edge_gateway/cmd")
    p.add_argument("--ack-topic", default="esp32s3/edge_gateway/cmd_ack")
    p.add_argument("--hmac-key", default=None, help="下行指令 HMAC-SHA256 签名密钥（生产模式必填）")
    p.add_argument("--steady-sec", type=int, default=20, help="steady 阶段观测秒数（默认 20s）")
    p.add_argument("--burst-count", type=int, default=24, help="cmd_burst 注入指令总数（默认 24）")
    p.add_argument("--burst-rate", type=float, default=6.0, help="cmd_burst 注入速率 msg/s（默认 6.0，Wokwi 建议 4~10）")
    p.add_argument("--offline-sec", type=int, default=25, help="backfill 阶段断网积压秒数（默认 25s）")
    p.add_argument("--drain-timeout", type=int, default=60, help="backfill 阶段等待补传清空超时秒数（默认 60s）")
    p.add_argument("--duration", type=int, default=300, help="soak 阶段总秒数（默认 300s，真机建议 3600+）")
    p.add_argument("--soak-interval", type=int, default=30, help="soak 阶段 get_status 采样间隔秒数（默认 30s）")
    p.add_argument("--interval-ms", type=int, default=None, help="可选：压测前通过 set_interval 临时调整采样周期（如 200），结束后恢复原周期")
    p.add_argument("--non-interactive", action="store_true", help="跳过 backfill 手动按键暂停提示")
    p.add_argument("--report-out", default=None, help="Markdown 报告输出路径（默认写入 tools/reports/）")
    return p


def main(argv: Optional[List[str]] = None) -> int:
    args = build_arg_parser().parse_args(argv)
    runner = GatewayBenchRunner(args)
    orig_interval_ms: Optional[int] = None
    try:
        runner.start()
        if args.interval_ms is not None:
            st_init, _ = runner.fetch_status("init_interval")
            if st_init and st_init.get("interval_ms") is not None:
                orig_interval_ms = int(st_init["interval_ms"])
            ack, rtt = runner.send_cmd_and_wait_ack(
                {"req_id": f"set_iv_{random.randint(100, 999)}", "cmd": "set_interval", "value": args.interval_ms},
                timeout=8.0,
            )
            if ack and ack.get("ok") is True:
                print(f"[INFO] 临时切换采样周期为 {args.interval_ms}ms (orig={orig_interval_ms}ms, rtt={rtt:.1f}ms)")
            else:
                print(f"[WARN] 切换采样周期 {args.interval_ms}ms 失败: {ack}")
        if args.mode in ("quick", "all", "steady"):
            runner.run_steady(args.steady_sec)
        if args.mode in ("quick", "all", "cmd_burst"):
            runner.run_cmd_burst(args.burst_count, args.burst_rate)
        if args.mode in ("all", "backfill"):
            runner.run_backfill(args.offline_sec, args.drain_timeout)
        if args.mode == "soak":
            runner.run_soak(args.duration, args.soak_interval)
    except KeyboardInterrupt:
        print("\n[WARN] 用户中断压测，正在导出已采集数据...")
    finally:
        if orig_interval_ms is not None and args.interval_ms != orig_interval_ms:
            try:
                runner.send_cmd_and_wait_ack(
                    {"req_id": f"rst_iv_{random.randint(100, 999)}", "cmd": "set_interval", "value": orig_interval_ms},
                    timeout=5.0,
                )
                print(f"[INFO] 已恢复原始采样周期: {orig_interval_ms}ms")
            except Exception:
                pass
        runner.stop()

    report_md = render_markdown_report(args, runner.report_sections)
    ts_tag = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out_path = args.report_out or os.path.join("tools", "reports", f"bench-{args.env}-{args.mode}-{ts_tag}.md")
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(report_md)
    print(f"\n[REPORT] Markdown 报告已保存至: {out_path}")

    if runner.soak_samples:
        csv_path = os.path.splitext(out_path)[0] + "_soak.csv"
        with open(csv_path, "w", encoding="utf-8", newline="") as cf:
            writer = csv.DictWriter(cf, fieldnames=list(runner.soak_samples[0].keys()))
            writer.writeheader()
            writer.writerows(runner.soak_samples)
        print(f"[REPORT] Soak 时间序列 CSV 已保存至: {csv_path}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
