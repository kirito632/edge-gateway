import pathlib
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
PARTITIONS_CSV = REPO_ROOT / "partitions.csv"
SDKCONFIG_DEFAULTS = REPO_ROOT / "sdkconfig.defaults"
FLASH_SIZE_BYTES = 8 * 1024 * 1024  # 8MB (0x800000)


def parse_partitions(path: pathlib.Path):
    entries = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = [p.strip() for p in line.split(",")]
        name, ptype, subtype, offset_s, size_s = parts[:5]
        entries.append(
            {
                "name": name,
                "type": ptype,
                "subtype": subtype,
                "offset": int(offset_s, 0),
                "size": int(size_s, 0),
            }
        )
    return entries


class TestPartitionLayoutInvariants(unittest.TestCase):
    def test_existing_offsets_locked_and_no_overlap(self):
        parts = parse_partitions(PARTITIONS_CSV)
        by_name = {p["name"]: p for p in parts}

        # AGENTS.md Invariants #2, #5, #6: existing critical partitions must stay locked
        self.assertEqual(by_name["ota_0"]["offset"], 0x20000)
        self.assertEqual(by_name["ota_0"]["size"], 0x280000)
        self.assertEqual(by_name["ota_1"]["offset"], 0x2A0000)
        self.assertEqual(by_name["ota_1"]["size"], 0x280000)
        self.assertEqual(by_name["cache"]["offset"], 0x520000)
        self.assertEqual(by_name["cache"]["size"], 0x100000)
        self.assertEqual(by_name["syslog"]["offset"], 0x620000)
        self.assertEqual(by_name["syslog"]["size"], 0x100000)

        # M6 coredump partition appended after syslog (>= 0x720000) within 8MB Flash
        self.assertIn("coredump", by_name)
        cd = by_name["coredump"]
        self.assertEqual(cd["type"], "data")
        self.assertEqual(cd["subtype"], "coredump")
        self.assertGreaterEqual(cd["offset"], 0x720000)
        self.assertGreaterEqual(cd["size"], 0x10000)
        self.assertEqual(cd["offset"] % 0x1000, 0)
        self.assertEqual(cd["size"] % 0x1000, 0)

        # Ensure strict non-overlap and 8MB upper bound
        ordered = sorted(parts, key=lambda p: p["offset"])
        prev_end = 0
        for p in ordered:
            self.assertGreaterEqual(
                p["offset"],
                prev_end,
                f"Partition {p['name']} overlaps previous partition",
            )
            prev_end = p["offset"] + p["size"]
            self.assertLessEqual(
                prev_end,
                FLASH_SIZE_BYTES,
                f"Partition {p['name']} exceeds 8MB Flash",
            )

    def test_sdkconfig_defaults_invariants(self):
        text = SDKCONFIG_DEFAULTS.read_text(encoding="utf-8")
        required_lines = [
            "CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y",
            "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y",
            "CONFIG_SPIRAM_IGNORE_NOTFOUND=y",
            "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y",
            "CONFIG_MBEDTLS_DEFAULT_MEM_ALLOC=y",
            "CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096",
            "CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=32768",
            "CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y",
            "CONFIG_GATEWAY_LCD_PIXEL_CLOCK_MHZ=20",
            "CONFIG_GATEWAY_LCD_DOUBLE_BUFFER=n",
        ]
        for line in required_lines:
            self.assertIn(line, text)
        # Never force external-only mbedTLS allocation (breaks graceful fallback without PSRAM)
        self.assertNotIn("CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y", text)

        ble_text = (REPO_ROOT / "sdkconfig.defaults.ble").read_text(encoding="utf-8")
        self.assertIn("CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_DEFAULT=y", ble_text)
        self.assertIn("CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=5120", ble_text)
        self.assertNotIn("CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y", ble_text)


if __name__ == "__main__":
    unittest.main()
