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
    "mbedtls/md.h",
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


def _resolve_sanitizer_flags(cc: str, tmp_path: Path, sub_env: dict[str, str]) -> list[str]:
    """Probe and return ASan/UBSan flags based on HOST_C_SANITIZE (auto|1|0).

    - 'auto' (default): enable ASan+UBSan (or UBSan) when compiler+linker+runtime support it;
      gracefully fall back to [] on toolchains without sanitizer libs (e.g. Windows MinGW-w64).
    - '1': strictly require sanitizer support (for Linux CI gate).
    - '0': disable sanitizers explicitly.
    """
    mode = sub_env.get("HOST_C_SANITIZE", "auto").strip().lower()
    if mode in ("0", "false", "no", "off"):
        return []
    if mode not in ("", "auto", "1", "true", "yes", "on"):
        raise ValueError(f"Unsupported HOST_C_SANITIZE={mode!r} (expected auto, 1, or 0)")

    probe_src = tmp_path / "san_probe.c"
    probe_exe = tmp_path / ("san_probe.exe" if os.name == "nt" else "san_probe")
    probe_src.write_text("int main(void) { return 0; }\n", encoding="utf-8")

    candidates = (
        ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"],
        ["-fsanitize=undefined", "-fno-sanitize-recover=all", "-g"],
    )
    last_err = ""
    for flags in candidates:
        comp = subprocess.run(
            [cc, "-std=c11", *flags, str(probe_src), "-o", str(probe_exe)],
            capture_output=True,
            text=True,
            errors="replace",
            env=sub_env,
            check=False,
        )
        if comp.returncode == 0:
            run = subprocess.run(
                [str(probe_exe)],
                capture_output=True,
                text=True,
                errors="replace",
                env=sub_env,
                check=False,
            )
            if run.returncode == 0:
                return list(flags)
            last_err = run.stderr or run.stdout
        else:
            last_err = comp.stderr or comp.stdout

    if mode in ("1", "true", "yes", "on"):
        raise RuntimeError(
            f"HOST_C_SANITIZE={mode} required sanitizer support, but probe failed with {cc}:\n{last_err}"
        )
    return []


class TestHostCSuite(unittest.TestCase):
    def test_compile_and_run_c_storage_and_modbus(self) -> None:
        cc = _find_host_cc()
        if cc is None:
            self.fail(
                "No host C compiler found (checked HOST_CC, gcc, clang, cc). "
                "Install gcc/clang/MinGW-w64 or set HOST_CC to run the host C suite."
            )

        cjson_dir = HOST_C_DIR / "vendor" / "cJSON"
        cjson_src = cjson_dir / "cJSON.c"

        idf_path_env = os.environ.get("IDF_PATH", "").strip()
        if idf_path_env:
            idf_cjson_dir = Path(idf_path_env) / "components" / "json" / "cJSON"
            idf_cjson_src = idf_cjson_dir / "cJSON.c"
            if idf_cjson_src.is_file() and os.access(idf_cjson_src, os.R_OK):
                try:
                    with idf_cjson_src.open("rb") as fh:
                        fh.read(16)
                    cjson_dir = idf_cjson_dir
                    cjson_src = idf_cjson_src
                except OSError:
                    pass

        if not cjson_src.is_file():
            self.fail(f"cJSON source not found at: {cjson_src}")

        tmp_parent = None
        if not tempfile.gettempdir().isascii():
            tmp_parent = HOST_C_DIR

        with tempfile.TemporaryDirectory(prefix="gw_host_c_", dir=tmp_parent) as tmp:
            tmp_path = Path(tmp)
            inc_dir = tmp_path / "shim_inc"
            _write_forwarding_headers(inc_dir)

            sub_env = os.environ.copy()
            if tmp_parent is not None:
                sub_env["TMP"] = str(tmp_path)
                sub_env["TEMP"] = str(tmp_path)
            # FreeRTOS mutex/queue shims allocate singleton handles for process lifetime like MCU tasks
            sub_env.setdefault("ASAN_OPTIONS", "detect_leaks=0:halt_on_error=1")
            sub_env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")

            san_flags = _resolve_sanitizer_flags(cc, tmp_path, sub_env)

            cjson_obj = tmp_path / "cJSON.o"
            cjson_cmd = [
                cc,
                "-std=c11",
                "-O2",
                *san_flags,
                f"-I{cjson_dir}",
                "-c",
                str(cjson_src),
                "-o",
                str(cjson_obj),
            ]
            cjson_res = subprocess.run(
                cjson_cmd, capture_output=True, text=True, errors="replace", env=sub_env, check=False
            )
            self.assertEqual(
                cjson_res.returncode,
                0,
                f"cJSON compilation failed:\nCMD: {' '.join(cjson_cmd)}\n"
                f"STDOUT:\n{cjson_res.stdout}\nSTDERR:\n{cjson_res.stderr}",
            )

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
                ROOT / "components" / "ble_gateway" / "ble_prov_core.c",
                ROOT / "main" / "prov_txn.c",
                ROOT / "main" / "cmd_auth.c",
            ]
            cmd = [
                cc,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                *san_flags,
                f"-I{inc_dir}",
                f"-I{HOST_C_DIR}",
                f"-I{cjson_dir}",
                f"-I{ROOT / 'components' / 'edge_storage' / 'include'}",
                f"-I{ROOT / 'components' / 'edge_storage' / 'priv_include'}",
                f"-I{ROOT / 'components' / 'modbus_rtu' / 'include'}",
                f"-I{ROOT / 'components' / 'net_mqtt'}",
                f"-I{ROOT / 'components' / 'ble_gateway' / 'include'}",
                f"-I{ROOT / 'main'}",
                *[str(s) for s in sources],
                str(cjson_obj),
                "-lm",
                "-o",
                str(exe_path),
            ]
            compile_res = subprocess.run(
                cmd, capture_output=True, text=True, errors="replace", env=sub_env, check=False
            )
            self.assertEqual(
                compile_res.returncode,
                0,
                f"Host C compilation failed:\nCMD: {' '.join(cmd)}\n"
                f"STDOUT:\n{compile_res.stdout}\nSTDERR:\n{compile_res.stderr}",
            )

            run_res = subprocess.run(
                [str(exe_path)], capture_output=True, text=True, errors="replace", env=sub_env, check=False
            )
            self.assertEqual(
                run_res.returncode,
                0,
                f"Host C test runner failed:\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}",
            )
            self.assertIn("PASSED", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
