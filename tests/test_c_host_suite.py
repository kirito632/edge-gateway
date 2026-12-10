"""Compile and execute unmodified firmware C modules on the host via a C shim."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HOST_C_DIR = ROOT / "tests" / "host_c"

SHIM_FORWARD_HEADERS = (
    "esp_err.h",
    "esp_partition.h",
    "esp_rom_crc.h",
    "esp_timer.h",
    "esp_log.h",
    "esp_random.h",
    "esp_ota_ops.h",
    "nvs.h",
    "nvs_flash.h",
    "sdkconfig.h",
    "freertos/FreeRTOS.h",
    "freertos/semphr.h",
    "freertos/queue.h",
    "freertos/task.h",
    "esp_task_wdt.h",
    "driver/uart.h",
)


def _find_host_cc() -> str | None:
    env_cc = os.environ.get("HOST_CC")
    if env_cc:
        resolved = shutil.which(env_cc) or (env_cc if Path(env_cc).exists() else None)
        if resolved:
            return resolved
    for candidate in ("gcc", "clang", "cc"):
        resolved = shutil.which(candidate)
        if resolved:
            return resolved
    return None


def _write_forwarding_headers(inc_dir: Path) -> None:
    shim_h = (HOST_C_DIR / "esp_idf_shim.h").as_posix()
    for rel in SHIM_FORWARD_HEADERS:
        hdr = inc_dir / rel
        hdr.parent.mkdir(parents=True, exist_ok=True)
        hdr.write_text(f'#include "{shim_h}"\n', encoding="utf-8")


class TestHostCSuite(unittest.TestCase):
    def test_compile_and_run_c_storage_and_modbus(self) -> None:
        cc = _find_host_cc()
        if cc is None:
            self.fail(
                "No host C compiler found (checked HOST_CC, gcc, clang, cc). "
                "Install gcc/clang/MinGW-w64 or set HOST_CC to run the host C suite."
            )

        with tempfile.TemporaryDirectory(prefix="gw_host_c_") as tmp:
            tmp_path = Path(tmp)
            inc_dir = tmp_path / "shim_inc"
            _write_forwarding_headers(inc_dir)

            exe_name = "test_host_runner.exe" if os.name == "nt" else "test_host_runner"
            exe_path = tmp_path / exe_name

            sources = [
                HOST_C_DIR / "esp_idf_shim.c",
                HOST_C_DIR / "test_host_runner.c",
                ROOT / "components" / "edge_storage" / "edge_storage.c",
                ROOT / "components" / "edge_storage" / "edge_config.c",
                ROOT / "components" / "edge_storage" / "edge_syslog.c",
                ROOT / "components" / "edge_storage" / "edge_cache_v3_codec.c",
                ROOT / "components" / "modbus_rtu" / "modbus_rtu.c",
            ]
            cmd = [
                cc,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{inc_dir}",
                f"-I{HOST_C_DIR}",
                f"-I{ROOT / 'components' / 'edge_storage' / 'include'}",
                f"-I{ROOT / 'components' / 'edge_storage' / 'priv_include'}",
                f"-I{ROOT / 'components' / 'modbus_rtu' / 'include'}",
                f"-I{ROOT / 'components' / 'net_mqtt'}",
                *[str(s) for s in sources],
                "-lm",
                "-o",
                str(exe_path),
            ]
            compile_res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(
                compile_res.returncode,
                0,
                f"Host C compilation failed:\nCMD: {' '.join(cmd)}\n"
                f"STDOUT:\n{compile_res.stdout}\nSTDERR:\n{compile_res.stderr}",
            )

            run_res = subprocess.run([str(exe_path)], capture_output=True, text=True, check=False)
            self.assertEqual(
                run_res.returncode,
                0,
                f"Host C test runner failed:\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}",
            )
            self.assertIn("PASSED", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
