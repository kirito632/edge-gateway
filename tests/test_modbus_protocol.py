"""Host unit tests for Modbus/RS485 Kconfig defaults and Wokwi pin/diagram alignment."""

from __future__ import annotations

import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class TestModbusProtocol(unittest.TestCase):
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
