"""Host unit tests for Modbus RTU framing, CRC16, exception responses, and pin/Kconfig alignment."""

from __future__ import annotations

import json
import re
import struct
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def modbus_crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc & 0xFFFF


def parse_read_response(stream: bytes, expected_addr: int, expected_func: int, reg_cnt: int) -> tuple[str, list[int] | int]:
    """Mirror modbus_read_registers() 3-byte header + 5-byte exception frame state machine."""
    if len(stream) < 3:
        return ("ESP_ERR_TIMEOUT", 0)
    addr, func, byte_cnt_or_exc = stream[0], stream[1], stream[2]
    if addr != expected_addr:
        return ("ESP_ERR_INVALID_RESPONSE", 0)
    if func == (expected_func | 0x80):
        if len(stream) >= 5:
            crc_calc = modbus_crc16(stream[:3])
            crc_recv = struct.unpack_from("<H", stream, 3)[0]
            if crc_calc != crc_recv:
                return ("ESP_ERR_INVALID_CRC", 0)
        return ("ESP_ERR_INVALID_RESPONSE", byte_cnt_or_exc)
    if func != expected_func or byte_cnt_or_exc != reg_cnt * 2:
        return ("ESP_ERR_INVALID_RESPONSE", 0)
    expected_len = 3 + reg_cnt * 2 + 2
    if len(stream) < expected_len:
        return ("ESP_ERR_TIMEOUT", 0)
    crc_calc = modbus_crc16(stream[: expected_len - 2])
    crc_recv = struct.unpack_from("<H", stream, expected_len - 2)[0]
    if crc_calc != crc_recv:
        return ("ESP_ERR_INVALID_CRC", 0)
    regs = [struct.unpack_from(">H", stream, 3 + i * 2)[0] for i in range(reg_cnt)]
    return ("ESP_OK", regs)


class TestModbusProtocol(unittest.TestCase):
    def test_crc16_known_vector(self) -> None:
        req = bytes([0x01, 0x03, 0x00, 0x01, 0x00, 0x02])
        crc = modbus_crc16(req)
        self.assertEqual(crc & 0xFF, 0x95)
        self.assertEqual((crc >> 8) & 0xFF, 0xCB)

    def test_valid_read_response_parsed(self) -> None:
        body = bytes([0x01, 0x03, 0x04, 0x00, 0xFA, 0x02, 0x30])
        crc = modbus_crc16(body)
        frame = body + struct.pack("<H", crc)
        status, regs = parse_read_response(frame, 0x01, 0x03, 2)
        self.assertEqual(status, "ESP_OK")
        self.assertEqual(regs, [250, 560])

    def test_5byte_exception_frame_detected_without_full_payload(self) -> None:
        exc_body = bytes([0x01, 0x83, 0x02])
        crc = modbus_crc16(exc_body)
        exc_frame = exc_body + struct.pack("<H", crc)
        status, exc_code = parse_read_response(exc_frame, 0x01, 0x03, 2)
        self.assertEqual(status, "ESP_ERR_INVALID_RESPONSE")
        self.assertEqual(exc_code, 0x02)

    def test_exception_frame_bad_crc_rejected(self) -> None:
        exc_frame = bytes([0x01, 0x83, 0x02, 0x00, 0x00])
        status, _ = parse_read_response(exc_frame, 0x01, 0x03, 2)
        self.assertEqual(status, "ESP_ERR_INVALID_CRC")

    def test_kconfig_defaults_and_diagram_alignment(self) -> None:
        kconfig = (ROOT / "main" / "Kconfig.projbuild").read_text(encoding="utf-8")
        self.assertIn("config GATEWAY_RS485_DE_PIN", kconfig)
        self.assertRegex(kconfig, r"config GATEWAY_RS485_DE_PIN[\s\S]*?default -1")

        sdk_defaults = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8")
        self.assertIn("CONFIG_GATEWAY_RS485_DE_PIN=-1", sdk_defaults)

        diagram = json.loads((ROOT / "diagram.json").read_text(encoding="utf-8"))
        used_pins = {conn[1] for conn in diagram.get("connections", []) if str(conn[1]).startswith("esp:")}
        for gpio in ("esp:8", "esp:9", "esp:10", "esp:11", "esp:12", "esp:14", "esp:4", "esp:5", "esp:6", "esp:7"):
            self.assertIn(gpio, used_pins)
        self.assertNotIn("esp:17", used_pins)
        self.assertNotIn("esp:18", used_pins)


if __name__ == "__main__":
    unittest.main()
