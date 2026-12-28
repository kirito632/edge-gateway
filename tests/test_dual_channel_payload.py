"""
Host-side unit tests for dual-channel telemetry payload bounds and FIFO routing semantics
(mirrors main/app_main.c format_telemetry_json & live/history channel behavior).

Run:
    python -m unittest discover -s tests -v
"""

import json
import unittest
from collections import deque

# cache_entry_t is 128 bytes with a 20-byte header -> payload is 108 bytes including NUL terminator
CACHE_ENTRY_SIZE = 128
CACHE_PAYLOAD_CAPACITY = CACHE_ENTRY_SIZE - 20
MAX_JSON_LEN = CACHE_PAYLOAD_CAPACITY - 1


class _FifoCacheStub:
    """Lightweight FIFO stub for dual-channel routing tests (real Flash cache is tested in C)."""

    def __init__(self) -> None:
        self._items: deque[str] = deque()
        self.flash_writes = 0

    @property
    def pending_cnt(self) -> int:
        return len(self._items)

    def push(self, payload: str) -> None:
        if len(payload.encode("utf-8")) > MAX_JSON_LEN:
            raise ValueError("Payload exceeds cache_entry_t capacity")
        self._items.append(payload)
        self.flash_writes += 1

    def peek(self) -> tuple[str, str | None]:
        if not self._items:
            return ("NOT_FOUND", None)
        return ("OK", self._items[0])

    def ack(self) -> None:
        self._items.popleft()


def format_telemetry_json(
    boot_id: int,
    seq: int,
    temp: float,
    humi: float,
    light: float,
    relay: int,
    ts_ms: int,
    quality_mask: int | None = None,
    epoch_s: int | None = None,
) -> str:
    q_part = f',"q":{quality_mask}' if quality_mask is not None else ""
    epoch_part = f',"epoch":{epoch_s}' if epoch_s is not None else ""
    return (
        f'{{"boot":{boot_id},"seq":{seq},"temp":{temp:.1f},'
        f'"humi":{humi:.1f},"light":{light:.0f},"relay":{1 if relay else 0},'
        f'"ts":{ts_ms}{q_part}{epoch_part}}}'
    )


class DualChannelRouterModel:
    """Models main/app_main.c dual-channel live (QoS0) + history (QoS1 + Flash FIFO)."""

    def __init__(self, cache: _FifoCacheStub):
        self.cache = cache
        self.live_published: list[dict] = []
        self.history_published: list[dict] = []
        self.history_queue: deque[str] = deque(maxlen=16)

    def on_sample(self, payload: str, online: bool) -> None:
        # Live channel: Latest-Wins QoS0 when online, never writes Flash
        if online:
            self.live_published.append(json.loads(payload))
        # History channel: enqueue to bounded FIFO
        self.history_queue.append(payload)

    def step_history_task(self, online: bool, puback_ok: bool = True, batch_limit: int = 5) -> None:
        # 1. Ingest all queued samples
        while self.history_queue:
            payload = self.history_queue.popleft()
            if online and self.cache.pending_cnt == 0:
                if puback_ok:
                    self.history_published.append(json.loads(payload))
                else:
                    self.cache.push(payload)
            else:
                self.cache.push(payload)

        # 2. Drain bounded batch from Flash FIFO when online
        if online and self.cache.pending_cnt > 0:
            drained = 0
            while self.cache.pending_cnt > 0 and drained < batch_limit:
                status, peeked = self.cache.peek()
                if status != "OK" or peeked is None:
                    break
                if puback_ok:
                    self.history_published.append(json.loads(peeked))
                    self.cache.ack()
                    drained += 1
                else:
                    break


class TestDualChannelTelemetry(unittest.TestCase):
    def test_worst_case_json_fits_in_128b_cache_slot(self):
        payload = format_telemetry_json(
            boot_id=0xFFFFFFFF,
            seq=0xFFFFFFFF,
            temp=-99.9,
            humi=100.0,
            light=99999.0,
            relay=1,
            ts_ms=0xFFFFFFFF,
        )
        raw = payload.encode("utf-8")
        self.assertLessEqual(len(raw), MAX_JSON_LEN)

        parsed = json.loads(payload)
        self.assertEqual(parsed["boot"], 0xFFFFFFFF)
        self.assertEqual(parsed["seq"], 0xFFFFFFFF)
        self.assertEqual(parsed["relay"], 1)

        # Verify push/peek roundtrip within 128B slot limit
        cache = _FifoCacheStub()
        cache.push(payload)
        status, peeked = cache.peek()
        self.assertEqual(status, "OK")
        self.assertEqual(peeked, payload)

    def test_telemetry_json_with_quality_fits_in_mqtt_128b_buf(self):
        payload = format_telemetry_json(
            boot_id=0xFFFFFFFF,
            seq=0xFFFFFFFF,
            temp=-99.9,
            humi=100.0,
            light=99999.0,
            relay=1,
            ts_ms=0xFFFFFFFF,
            quality_mask=3,
        )
        self.assertLessEqual(len(payload.encode("utf-8")), 127)
        parsed = json.loads(payload)
        self.assertEqual(parsed["q"], 3)

    def test_online_telemetry_json_with_epoch_fits_in_160b_buf(self):
        payload = format_telemetry_json(
            boot_id=0xFFFFFFFF,
            seq=0xFFFFFFFF,
            temp=-99.9,
            humi=100.0,
            light=99999.0,
            relay=1,
            ts_ms=0xFFFFFFFF,
            quality_mask=127,
            epoch_s=4102444800,
        )
        raw = payload.encode("utf-8")
        # Exceeds legacy 128B buffer, fits comfortably inside v1.5 160B online buffer
        self.assertGreater(len(raw), 127)
        self.assertLessEqual(len(raw), 159)
        parsed = json.loads(payload)
        self.assertEqual(parsed["epoch"], 4102444800)

    def test_offline_backfill_preserves_strict_history_fifo_while_live_stays_realtime(self):
        cache = _FifoCacheStub()
        router = DualChannelRouterModel(cache)

        # 1. Offline: 7 samples accumulate in Flash FIFO, nothing sent on live or history
        for seq in range(1, 8):
            router.on_sample(format_telemetry_json(10, seq, 25.0 + seq * 0.1, 50.0, 300, 0, seq * 1000), online=False)
        router.step_history_task(online=False)
        self.assertEqual(len(router.live_published), 0)
        self.assertEqual(len(router.history_published), 0)
        self.assertEqual(cache.pending_cnt, 7)

        # 2. Reconnect while new samples 8..9 arrive during catch-up:
        #    Live immediately gets 8 & 9; history must push 8 & 9 to Flash tail and drain 1..5 first.
        for seq in (8, 9):
            router.on_sample(format_telemetry_json(10, seq, 25.0 + seq * 0.1, 50.0, 300, 0, seq * 1000), online=True)
        router.step_history_task(online=True, puback_ok=True, batch_limit=5)

        self.assertEqual([m["seq"] for m in router.live_published], [8, 9])
        self.assertEqual([m["seq"] for m in router.history_published], [1, 2, 3, 4, 5])
        self.assertEqual(cache.pending_cnt, 4)

        # 3. Next cycle finishes draining 6..9 in strict FIFO order
        router.step_history_task(online=True, puback_ok=True, batch_limit=5)
        self.assertEqual([m["seq"] for m in router.history_published], list(range(1, 10)))
        self.assertEqual(cache.pending_cnt, 0)

        # 4. Caught up & online: sample 10 publishes directly without touching Flash
        writes_before = cache.flash_writes
        router.on_sample(format_telemetry_json(10, 10, 26.0, 50.0, 300, 0, 10000), online=True)
        router.step_history_task(online=True, puback_ok=True)
        self.assertEqual([m["seq"] for m in router.history_published], list(range(1, 11)))
        self.assertEqual(cache.pending_cnt, 0)
        self.assertEqual(cache.flash_writes, writes_before)

    def test_puback_failure_keeps_record_in_flash_for_at_least_once(self):
        cache = _FifoCacheStub()
        router = DualChannelRouterModel(cache)

        # Direct publish fails PUBACK -> falls back to Flash
        router.on_sample(format_telemetry_json(3, 1, 24.5, 48.0, 200, 1, 1000), online=True)
        router.step_history_task(online=True, puback_ok=False)
        self.assertEqual(len(router.history_published), 0)
        self.assertEqual(cache.pending_cnt, 1)

        # Retry succeeds -> drained and acknowledged
        router.step_history_task(online=True, puback_ok=True)
        self.assertEqual(len(router.history_published), 1)
        self.assertEqual(router.history_published[0]["boot"], 3)
        self.assertEqual(router.history_published[0]["seq"], 1)
        self.assertEqual(cache.pending_cnt, 0)


if __name__ == "__main__":
    unittest.main()
