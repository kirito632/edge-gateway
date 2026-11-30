"""
Host-side binary-level unit tests for edge_storage NOR Flash ring cache v2
(mirrors components/edge_storage/edge_storage.c layout & recovery invariants).

Run:
    python -m unittest discover -s tests -v
"""

import struct
import unittest
import zlib

FLASH_SECTOR_SIZE = 4096
CACHE_ENTRY_SIZE = 128
CACHE_MAGIC_VALID = 0x5A5AA5A6
CACHE_MAGIC_SENT = 0x5A5AA500

# Matches packed cache_entry_t in components/edge_storage/edge_storage.c:
# uint32 magic, uint32 seq_id, uint32 crc32, uint32 timestamp_ms,
# uint16 data_len, uint16 reserved, char payload[108]
ENTRY_STRUCT = struct.Struct("<IIIIHH108s")
assert ENTRY_STRUCT.size == CACHE_ENTRY_SIZE


class MockNorFlashPartition:
    """Simulates physical NOR Flash: erase sets 0xFF, write can only clear 1->0."""

    def __init__(self, num_sectors: int = 4):
        self.size = num_sectors * FLASH_SECTOR_SIZE
        self.mem = bytearray(b"\xFF" * self.size)
        self.erase_count = 0

    def erase_sector(self, offset: int) -> None:
        if offset % FLASH_SECTOR_SIZE != 0 or offset + FLASH_SECTOR_SIZE > self.size:
            raise ValueError(f"Unaligned or out-of-range erase offset: {offset}")
        self.mem[offset : offset + FLASH_SECTOR_SIZE] = b"\xFF" * FLASH_SECTOR_SIZE
        self.erase_count += 1

    def write(self, offset: int, data: bytes) -> None:
        if offset < 0 or offset + len(data) > self.size:
            raise ValueError("Out-of-range Flash write")
        for i, b in enumerate(data):
            cur = self.mem[offset + i]
            # NOR Flash physical invariant: cannot program 0 -> 1 without erase
            if (b & ~cur) != 0:
                raise RuntimeError(
                    f"NOR Flash violation at 0x{offset + i:X}: 0x{cur:02X} -> 0x{b:02X}"
                )
            self.mem[offset + i] = cur & b

    def read(self, offset: int, length: int) -> bytes:
        if offset < 0 or offset + length > self.size:
            raise ValueError("Out-of-range Flash read")
        return bytes(self.mem[offset : offset + length])


class EdgeCacheModel:
    """Python mirror of edge_storage.c ring cache v2 logic for fast wrap-around verification."""

    def __init__(self, flash: MockNorFlashPartition):
        self.flash = flash
        self.write_off = 0
        self.read_off = 0
        self.pending_cnt = 0
        self.next_seq = 1
        self.scan_cache_partition()

    def scan_cache_partition(self) -> None:
        has_any = False
        max_seq = 0
        max_seq_off = 0

        has_valid = False
        min_valid_seq = 0
        min_valid_off = 0
        pending_count = 0

        for sec in range(0, self.flash.size, FLASH_SECTOR_SIZE):
            sec_buf = self.flash.read(sec, FLASH_SECTOR_SIZE)
            for pos in range(0, FLASH_SECTOR_SIZE, CACHE_ENTRY_SIZE):
                off = sec + pos
                magic, seq_id, _crc, _ts, _dlen, _res, _payload = ENTRY_STRUCT.unpack_from(
                    sec_buf, pos
                )
                is_valid = magic == CACHE_MAGIC_VALID
                is_sent = magic == CACHE_MAGIC_SENT
                if (not is_valid and not is_sent) or seq_id == 0 or seq_id == 0xFFFFFFFF:
                    continue
                if not has_any or seq_id > max_seq:
                    max_seq = seq_id
                    max_seq_off = off
                    has_any = True
                if is_valid:
                    if not has_valid or seq_id < min_valid_seq:
                        min_valid_seq = seq_id
                        min_valid_off = off
                        has_valid = True
                    pending_count += 1

        if not has_any:
            self.write_off = 0
            self.read_off = 0
            self.pending_cnt = 0
            self.next_seq = 1
            return

        self.write_off = (max_seq_off + CACHE_ENTRY_SIZE) % self.flash.size
        self.next_seq = 1 if max_seq >= 0xFFFFFFFE else max_seq + 1
        self.pending_cnt = pending_count

        if (self.write_off % FLASH_SECTOR_SIZE) != 0:
            next_slot = self.flash.read(self.write_off, CACHE_ENTRY_SIZE)
            if any(b != 0xFF for b in next_slot):
                self.write_off = (
                    ((self.write_off // FLASH_SECTOR_SIZE) + 1) * FLASH_SECTOR_SIZE
                ) % self.flash.size

        self.read_off = min_valid_off if has_valid else self.write_off

    def push(self, payload_str: str) -> int:
        raw = payload_str.encode("utf-8")
        if len(raw) == 0 or len(raw) >= 108:
            raise ValueError("Invalid payload length")

        if self.write_off + CACHE_ENTRY_SIZE > self.flash.size:
            self.write_off = 0

        was_empty = self.pending_cnt == 0

        if (self.write_off % FLASH_SECTOR_SIZE) == 0:
            if (
                not was_empty
                and self.read_off >= self.write_off
                and self.read_off < self.write_off + FLASH_SECTOR_SIZE
            ):
                dropped = (self.write_off + FLASH_SECTOR_SIZE - self.read_off) // CACHE_ENTRY_SIZE
                self.pending_cnt = max(0, self.pending_cnt - dropped)
                self.read_off = (self.write_off + FLASH_SECTOR_SIZE) % self.flash.size
            self.flash.erase_sector(self.write_off)

        seq = self.next_seq
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        padded = raw + b"\x00" + b"\xFF" * (108 - len(raw) - 1)
        # Two-phase atomic commit: phase 1 writes body (magic=0xFFFFFFFF), phase 2 commits magic
        packed = ENTRY_STRUCT.pack(0xFFFFFFFF, seq, crc, 1000, len(raw), 0, padded)
        self.flash.write(self.write_off + 4, packed[4:])
        self.flash.write(self.write_off, struct.pack("<I", CACHE_MAGIC_VALID))

        if was_empty:
            self.read_off = self.write_off
        self.write_off = (self.write_off + CACHE_ENTRY_SIZE) % self.flash.size
        self.next_seq = 1 if self.next_seq >= 0xFFFFFFFE else self.next_seq + 1
        self.pending_cnt += 1
        return seq

    def has_data(self) -> bool:
        return self.pending_cnt > 0

    def peek(self) -> tuple[str, str | None]:
        if self.pending_cnt == 0:
            return ("NOT_FOUND", None)

        max_slots = self.flash.size // CACHE_ENTRY_SIZE
        for _ in range(max_slots):
            if self.pending_cnt == 0:
                break
            raw_entry = self.flash.read(self.read_off, CACHE_ENTRY_SIZE)
            magic, _seq, crc, _ts, dlen, _res, payload = ENTRY_STRUCT.unpack(raw_entry)
            if magic == CACHE_MAGIC_SENT:
                self.read_off = (self.read_off + CACHE_ENTRY_SIZE) % self.flash.size
                continue
            if magic != CACHE_MAGIC_VALID or dlen == 0 or dlen >= 108:
                if magic == CACHE_MAGIC_VALID:
                    self.flash.write(self.read_off, struct.pack("<I", CACHE_MAGIC_SENT))
                self.read_off = (self.read_off + CACHE_ENTRY_SIZE) % self.flash.size
                self.pending_cnt = max(0, self.pending_cnt - 1)
                return ("INVALID_STATE", None)
            data = payload[:dlen]
            if (zlib.crc32(data) & 0xFFFFFFFF) != crc:
                self.flash.write(self.read_off, struct.pack("<I", CACHE_MAGIC_SENT))
                self.read_off = (self.read_off + CACHE_ENTRY_SIZE) % self.flash.size
                self.pending_cnt = max(0, self.pending_cnt - 1)
                return ("INVALID_CRC", None)
            return ("OK", data.decode("utf-8"))

        self.pending_cnt = 0
        return ("NOT_FOUND", None)

    def ack(self) -> None:
        if self.pending_cnt == 0:
            raise RuntimeError("ACK on empty cache")
        # NOR Flash 1->0 bit-clear logical delete (0x5A5AA5A6 -> 0x5A5AA500)
        self.flash.write(self.read_off, struct.pack("<I", CACHE_MAGIC_SENT))
        self.read_off = (self.read_off + CACHE_ENTRY_SIZE) % self.flash.size
        self.pending_cnt -= 1


class TestEdgeCacheWrapAround(unittest.TestCase):
    def test_basic_push_peek_ack_and_nor_bitclear(self):
        flash = MockNorFlashPartition(num_sectors=4)
        cache = EdgeCacheModel(flash)
        for i in range(1, 6):
            cache.push(f'{{"id":{i}}}')

        erases_before_ack = flash.erase_count
        self.assertEqual(cache.pending_cnt, 5)
        for i in range(1, 6):
            status, payload = cache.peek()
            self.assertEqual(status, "OK")
            self.assertEqual(payload, f'{{"id":{i}}}')
            cache.ack()

        # Logical delete via NOR 1->0 bit-clear must perform zero sector erases
        self.assertEqual(flash.erase_count, erases_before_ack)
        self.assertFalse(cache.has_data())

    def test_wraparound_power_loss_preserves_fifo_order(self):
        # 4 sectors * 32 slots/sector = 128 slots total
        flash = MockNorFlashPartition(num_sectors=4)
        cache = EdgeCacheModel(flash)

        # Push 150 records: wraps past slot 127, erases sector 0 (drops seq 1..32),
        # and writes seq 129..150 into sector 0 (22 slots).
        for i in range(1, 151):
            cache.push(f'{{"seq":{i}}}')

        # Simulate sudden power loss by constructing a brand-new instance on same Flash
        rebooted = EdgeCacheModel(flash)
        self.assertEqual(rebooted.next_seq, 151)
        # Oldest surviving record is seq 33 at sector 1 (offset 4096)
        self.assertEqual(rebooted.read_off, FLASH_SECTOR_SIZE)
        # Write pointer sits right after seq 150 in sector 0 (22 * 128 = 2816)
        self.assertEqual(rebooted.write_off, 22 * CACHE_ENTRY_SIZE)
        # Remaining pending: seq 33..150 = 118 records
        self.assertEqual(rebooted.pending_cnt, 118)

        drained = []
        while rebooted.has_data():
            status, payload = rebooted.peek()
            self.assertEqual(status, "OK")
            drained.append(payload)
            rebooted.ack()

        expected = [f'{{"seq":{i}}}' for i in range(33, 151)]
        self.assertEqual(drained, expected)

    def test_partial_ack_then_wraparound_power_loss(self):
        flash = MockNorFlashPartition(num_sectors=4)
        cache = EdgeCacheModel(flash)

        for i in range(1, 51):
            cache.push(f'{{"seq":{i}}}')
        for _ in range(40):
            self.assertEqual(cache.peek()[0], "OK")
            cache.ack()

        # Push 90 more (total 140 -> wraps into sector 0, erases sector 0, writes seq 129..140)
        for i in range(51, 141):
            cache.push(f'{{"seq":{i}}}')

        rebooted = EdgeCacheModel(flash)
        # seq 1..40 were ACKed (1..32 erased, 33..40 remain SENT in sector 1);
        # oldest unread record must be seq 41!
        self.assertEqual(rebooted.pending_cnt, 100)
        status, first_payload = rebooted.peek()
        self.assertEqual(status, "OK")
        self.assertEqual(first_payload, '{"seq":41}')

    def test_exact_full_ring_not_treated_as_empty(self):
        flash = MockNorFlashPartition(num_sectors=4)
        cache = EdgeCacheModel(flash)

        for i in range(1, 129):
            cache.push(f'{{"seq":{i}}}')

        # Exactly 128 records: write_off wrapped to 0 == read_off, must NOT look empty!
        self.assertEqual(cache.read_off, 0)
        self.assertEqual(cache.write_off, 0)
        self.assertTrue(cache.has_data())
        self.assertEqual(cache.pending_cnt, 128)

        rebooted = EdgeCacheModel(flash)
        self.assertTrue(rebooted.has_data())
        self.assertEqual(rebooted.pending_cnt, 128)
        self.assertEqual(rebooted.peek(), ("OK", '{"seq":1}'))

    def test_interrupted_mid_sector_write_advances_to_next_sector(self):
        flash = MockNorFlashPartition(num_sectors=4)
        cache = EdgeCacheModel(flash)
        cache.push('{"seq":1}')
        cache.push('{"seq":2}')

        # Corrupt slot 2 (mid-sector at offset 256) to simulate torn write on power loss
        flash.write(2 * CACHE_ENTRY_SIZE, struct.pack("<I", 0x12345678))

        rebooted = EdgeCacheModel(flash)
        # Must advance write_off to start of sector 1 (4096) instead of writing onto dirty slot
        self.assertEqual(rebooted.write_off, FLASH_SECTOR_SIZE)
        self.assertEqual(rebooted.pending_cnt, 2)
        # Pushing a new record must succeed without NOR Flash violation
        rebooted.push('{"seq":3}')
        self.assertEqual(rebooted.pending_cnt, 3)

    def test_crc_corruption_detected_and_skipped(self):
        flash = MockNorFlashPartition(num_sectors=4)
        cache = EdgeCacheModel(flash)
        cache.push('{"seq":1}')
        cache.push('{"seq":2}')

        # Flip 1 bit in payload of slot 0 (offset 20 is start of payload)
        flash.mem[20] &= 0xFE

        status1, _ = cache.peek()
        self.assertEqual(status1, "INVALID_CRC")
        status2, payload2 = cache.peek()
        self.assertEqual(status2, "OK")
        self.assertEqual(payload2, '{"seq":2}')


if __name__ == "__main__":
    unittest.main()
