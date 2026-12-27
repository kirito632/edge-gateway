"""Host unit tests for M5 downlink command HMAC-SHA256 auth, anti-replay,
SNTP time-window degradation, and OTA SemVer anti-downgrade comparison.

Mirrors the exact canonicalization, constant-time HMAC-SHA256 verification,
16-slot nonce replay ring, and SemVer rules implemented in:
  - main/cmd_auth.c
  - components/edge_ota/edge_ota.c
"""

from collections import deque
import hashlib
import hmac
import json
import re
import unittest


def parse_json_reject_duplicate_keys(raw_json: str) -> dict | None:
    """Parse JSON string rejecting duplicate keys anywhere in the object tree (mirrors cmd_auth.c)."""

    def _no_dup_pairs(pairs: list[tuple[str, object]]) -> dict:
        out: dict = {}
        for k, v in pairs:
            if k in out:
                raise ValueError(f"duplicate key: {k}")
            out[k] = v
        return out

    try:
        parsed = json.loads(raw_json, object_pairs_hook=_no_dup_pairs)
    except (ValueError, TypeError):
        return None
    return parsed if isinstance(parsed, dict) else None


def canonical_cmd_json(cmd_obj: dict) -> str:
    """Build canonical sorted-key compact JSON excluding 'sig' (matches cmd_auth.c)."""
    filtered = {k: v for k, v in cmd_obj.items() if k != "sig"}
    return json.dumps(filtered, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def sign_command(cmd_obj: dict, secret_key: bytes) -> dict:
    """Return a copy of cmd_obj with lowercase hex HMAC-SHA256 'sig' attached."""
    signed = dict(cmd_obj)
    signed.pop("sig", None)
    canon = canonical_cmd_json(signed).encode("utf-8")
    signed["sig"] = hmac.new(secret_key, canon, hashlib.sha256).hexdigest()
    return signed


class CmdAuthVerifier:
    """Python reference model mirroring main/cmd_auth.c."""

    REPLAY_SLOTS = 16

    def __init__(self, key: bytes | None, auth_required: bool, window_s: int = 300, boot_id: int = 1):
        self.key = key if (key is not None and 16 <= len(key) <= 64) else None
        self.auth_required = auth_required
        self.window_s = window_s
        self.boot_id = boot_id
        self.replay_ring: deque[str] = deque(maxlen=self.REPLAY_SLOTS)

    def verify_raw(self, raw_json: str, time_synced: bool, now_sec: int) -> tuple[bool, str | None]:
        """Parse raw JSON rejecting duplicate keys before DEV_BYPASS or sig extraction."""
        obj = parse_json_reject_duplicate_keys(raw_json)
        if obj is None:
            return False, "invalid_json"
        return self.verify(obj, time_synced=time_synced, now_sec=now_sec)

    def verify(self, obj: dict, time_synced: bool, now_sec: int) -> tuple[bool, str | None]:
        if not isinstance(obj, dict):
            return False, "invalid_json"

        sig = obj.get("sig")
        if not self.auth_required and sig is None:
            return True, None

        if self.key is None:
            return False, "auth_key_missing"

        ts = obj.get("ts")
        nonce = obj.get("nonce")
        if (
            not isinstance(sig, str)
            or not isinstance(ts, (int, float))
            or isinstance(ts, bool)
            or not isinstance(nonce, str)
            or not (1 <= len(nonce) <= 32)
        ):
            return False, "auth_missing"

        boot = obj.get("boot")
        if not time_synced:
            if not isinstance(boot, int) or isinstance(boot, bool) or boot != self.boot_id:
                return False, "auth_boot_mismatch"
        elif boot is not None:
            if not isinstance(boot, int) or isinstance(boot, bool) or boot != self.boot_id:
                return False, "auth_boot_mismatch"

        if len(sig) != 64:
            return False, "auth_invalid_sig"
        try:
            provided = bytes.fromhex(sig)
        except ValueError:
            return False, "auth_invalid_sig"

        cmd_ts = int(ts)
        if cmd_ts < 0 or abs(now_sec - cmd_ts) > self.window_s:
            return False, "auth_expired"

        if nonce in self.replay_ring:
            return False, "auth_replay"

        canon = canonical_cmd_json(obj).encode("utf-8")
        expected = hmac.new(self.key, canon, hashlib.sha256).digest()
        if not hmac.compare_digest(expected, provided):
            return False, "auth_invalid_sig"

        self.replay_ring.append(nonce)
        return True, None


_SEMVER_RE = re.compile(r"^[vV]?(\d+)(?:\.(\d+))?(?:\.(\d+))?")


def compare_fw_versions(new_ver: str, cur_ver: str) -> int:
    """Mirror compare_fw_versions() in components/edge_ota/edge_ota.c."""
    m_new = _SEMVER_RE.match(new_ver or "")
    m_cur = _SEMVER_RE.match(cur_ver or "")
    if m_new and m_cur:
        nv = tuple(int(g) if g is not None else 0 for g in m_new.groups())
        cv = tuple(int(g) if g is not None else 0 for g in m_cur.groups())
        return (nv > cv) - (nv < cv)
    return ((new_ver or "") > (cur_ver or "")) - ((new_ver or "") < (cur_ver or ""))


class TestCmdAuth(unittest.TestCase):
    TEST_KEY = b"test-only-hmac-key-not-for-prod!"

    def test_valid_signed_command_passes_strict_mode(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True, window_s=300)
        cmd = sign_command(
            {"cmd": "set_relay", "state": 1, "req_id": "r1", "ts": 1732950000, "nonce": "n001"},
            self.TEST_KEY,
        )
        ok, err = v.verify(cmd, time_synced=True, now_sec=1732950020)
        self.assertTrue(ok)
        self.assertIsNone(err)

    def test_uppercase_hex_signature_is_accepted(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True)
        cmd = sign_command(
            {"cmd": "get_status", "req_id": "r2", "ts": 1732950000, "nonce": "n002"},
            self.TEST_KEY,
        )
        cmd["sig"] = cmd["sig"].upper()
        ok, err = v.verify(cmd, time_synced=True, now_sec=1732950000)
        self.assertTrue(ok)
        self.assertIsNone(err)

    def test_tampered_parameter_rejected(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True)
        cmd = sign_command(
            {"cmd": "ota", "url": "https://good.example/fw.bin", "force": False, "ts": 1732950000, "nonce": "n003"},
            self.TEST_KEY,
        )
        cmd["url"] = "https://evil.example/fw.bin"
        ok, err = v.verify(cmd, time_synced=True, now_sec=1732950005)
        self.assertFalse(ok)
        self.assertEqual(err, "auth_invalid_sig")

        # Forged signature must NOT pollute replay cache for the real signed command
        cmd["url"] = "https://good.example/fw.bin"
        ok2, err2 = v.verify(cmd, time_synced=True, now_sec=1732950006)
        self.assertTrue(ok2)
        self.assertIsNone(err2)

    def test_replay_rejected_and_ring_evicts_after_16_valid_cmds(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True)
        first = sign_command(
            {"cmd": "get_status", "ts": 1732950000, "nonce": "dup-nonce"},
            self.TEST_KEY,
        )
        self.assertEqual(v.verify(first, True, 1732950000), (True, None))
        self.assertEqual(v.verify(first, True, 1732950001), (False, "auth_replay"))

        # Fill 16 newer distinct nonces to evict the oldest slot
        for i in range(16):
            c = sign_command(
                {"cmd": "get_status", "ts": 1732950010 + i, "nonce": f"new-{i}"},
                self.TEST_KEY,
            )
            self.assertEqual(v.verify(c, True, 1732950010 + i), (True, None))

        self.assertEqual(v.verify(first, True, 1732950030), (True, None))

    def test_expired_timestamp_rejected(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True, window_s=300)
        cmd = sign_command(
            {"cmd": "reboot", "ts": 1732950000, "nonce": "old-1"},
            self.TEST_KEY,
        )
        ok, err = v.verify(cmd, time_synced=True, now_sec=1732950301)
        self.assertFalse(ok)
        self.assertEqual(err, "auth_expired")

    def test_sntp_unsynced_fallback_uses_monotonic_uptime_window(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True, window_s=300, boot_id=7)
        # Missing boot_id when unsynced is rejected
        no_boot = sign_command(
            {"cmd": "get_status", "ts": 45, "nonce": "uptime-0"},
            self.TEST_KEY,
        )
        self.assertEqual(v.verify(no_boot, time_synced=False, now_sec=50), (False, "auth_boot_mismatch"))

        # Matching boot_id passes
        cmd = sign_command(
            {"cmd": "get_status", "boot": 7, "ts": 45, "nonce": "uptime-1"},
            self.TEST_KEY,
        )
        self.assertEqual(v.verify(cmd, time_synced=False, now_sec=50), (True, None))

        # After reboot (boot_id=8), previous signed packet is permanently rejected
        v_reboot = CmdAuthVerifier(self.TEST_KEY, auth_required=True, window_s=300, boot_id=8)
        self.assertEqual(v_reboot.verify(cmd, time_synced=False, now_sec=50), (False, "auth_boot_mismatch"))

        stale = sign_command(
            {"cmd": "get_status", "boot": 7, "ts": 1732950000, "nonce": "epoch-while-unsynced"},
            self.TEST_KEY,
        )
        self.assertEqual(v.verify(stale, time_synced=False, now_sec=50), (False, "auth_expired"))

    def test_dev_mode_allows_unsigned_but_verifies_signed(self):
        v_dev = CmdAuthVerifier(self.TEST_KEY, auth_required=False)
        self.assertEqual(v_dev.verify({"cmd": "get_status"}, True, 1732950000), (True, None))

        bad_signed = {"cmd": "reboot", "ts": 1732950000, "nonce": "n1", "sig": "00" * 32}
        self.assertEqual(v_dev.verify(bad_signed, True, 1732950000), (False, "auth_invalid_sig"))

    def test_strict_mode_missing_key_or_fields(self):
        v_nokey = CmdAuthVerifier(None, auth_required=True)
        self.assertEqual(
            v_nokey.verify({"cmd": "reboot"}, True, 1732950000),
            (False, "auth_key_missing"),
        )
        v_strict = CmdAuthVerifier(self.TEST_KEY, auth_required=True)
        self.assertEqual(
            v_strict.verify({"cmd": "reboot"}, True, 1732950000),
            (False, "auth_missing"),
        )

    def test_duplicate_json_keys_rejected_in_strict_and_dev_mode(self):
        v_strict = CmdAuthVerifier(self.TEST_KEY, auth_required=True)
        v_dev = CmdAuthVerifier(self.TEST_KEY, auth_required=False)

        valid = sign_command(
            {"cmd": "get_status", "ts": 1732950000, "nonce": "dup-k1"},
            self.TEST_KEY,
        )
        sig = valid["sig"]

        # Duplicate "sig" key (matches v1.5 Task 2.3)
        dup_sig = (
            f'{{"cmd":"get_status","ts":1732950000,"nonce":"dup-k1",'
            f'"sig":"{sig}","sig":"{"00" * 32}"}}'
        )
        self.assertEqual(v_strict.verify_raw(dup_sig, True, 1732950000), (False, "invalid_json"))
        self.assertEqual(v_dev.verify_raw(dup_sig, True, 1732950000), (False, "invalid_json"))

        # Duplicate "cmd" key rejected even in DEV_BYPASS without "sig"
        dup_cmd = '{"cmd":"get_status","cmd":"reboot"}'
        self.assertEqual(v_dev.verify_raw(dup_cmd, True, 1732950000), (False, "invalid_json"))

        # Nested duplicate key rejected
        dup_nested = '{"cmd":"get_status","meta":{"a":1,"a":2}}'
        self.assertEqual(v_dev.verify_raw(dup_nested, True, 1732950000), (False, "invalid_json"))

        # Clean raw JSON passes
        clean_raw = json.dumps(valid, separators=(",", ":"))
        self.assertEqual(v_strict.verify_raw(clean_raw, True, 1732950000), (True, None))


class TestOtaSemverAntiDowngrade(unittest.TestCase):
    def test_semver_upgrade_same_and_downgrade(self):
        self.assertEqual(compare_fw_versions("1.2.0", "1.1.9"), 1)
        self.assertEqual(compare_fw_versions("v1.1.0", "1.1.0"), 0)
        self.assertEqual(compare_fw_versions("1.0.9", "1.1.0"), -1)
        self.assertEqual(compare_fw_versions("1.1.0", "1.1.1"), -1)
        self.assertEqual(compare_fw_versions("2.0", "1.9.9"), 1)


def evaluate_cmd_policy(
    source: str,
    cmd_obj: dict,
    *,
    window_type: str = "none",
    prov_active: bool = False,
    auth_verifier: CmdAuthVerifier | None = None,
    time_synced: bool = True,
    now_sec: int = 1732950000,
) -> tuple[bool, str | None]:
    """Mirror v1.4 §2.2.3 decoupled ingress auth & BLE command whitelist in main/cmd_handler.c.

    CRITICAL: 'source' is determined strictly by the ingress entry point ('mqtt' vs 'ble')
    and MUST ignore any 'source' field inside cmd_obj.
    """
    if source == "mqtt":
        if auth_verifier is not None:
            ok, err = auth_verifier.verify(cmd_obj, time_synced=time_synced, now_sec=now_sec)
            if not ok:
                return False, err

    cmd = cmd_obj.get("cmd")
    if not isinstance(cmd, str) or not cmd:
        return False, "missing_cmd"

    if source == "ble":
        if cmd in ("ota", "rollback", "factory_reset"):
            return False, "ble_cmd_forbidden"
        if cmd in ("net_reset", "ble_unpair_all"):
            if window_type != "physical":
                return False, "PHYSICAL_WINDOW_REQUIRED"
            if cmd == "net_reset" and prov_active:
                return False, "prov_in_progress"
            return True, None
        if cmd == "ble_adv":
            en = cmd_obj.get("enable")
            if not isinstance(en, bool):
                return False, "invalid_ble_adv_param"
            if en is True:
                return False, "ble_cmd_forbidden"
            return True, None
        if cmd in ("get_status", "set_interval", "set_relay", "reboot"):
            return True, None
        return False, "unknown_cmd"

    # MQTT ingress
    if cmd in ("net_reset", "ble_unpair_all"):
        return False, "unknown_cmd"
    if cmd in ("ota", "rollback") and prov_active:
        return False, "prov_in_progress"
    if cmd in ("get_status", "set_interval", "set_relay", "reboot", "factory_reset", "ota", "rollback", "ble_adv"):
        return True, None
    return False, "unknown_cmd"


class TestBleCmdPolicy(unittest.TestCase):
    TEST_KEY = b"test-only-hmac-key-not-for-prod!"

    def test_ble_whitelist_allows_ops_and_forbids_ota_rollback_factory_reset(self):
        for allowed in ("get_status", "set_interval", "set_relay", "reboot"):
            self.assertEqual(evaluate_cmd_policy("ble", {"cmd": allowed}), (True, None))

        for forbidden in ("ota", "rollback", "factory_reset"):
            self.assertEqual(
                evaluate_cmd_policy("ble", {"cmd": forbidden}, window_type="physical"),
                (False, "ble_cmd_forbidden"),
            )

    def test_ble_adv_only_allows_disable_from_ble(self):
        self.assertEqual(evaluate_cmd_policy("ble", {"cmd": "ble_adv", "enable": False}), (True, None))
        self.assertEqual(
            evaluate_cmd_policy("ble", {"cmd": "ble_adv", "enable": True}, window_type="physical"),
            (False, "ble_cmd_forbidden"),
        )
        self.assertEqual(evaluate_cmd_policy("mqtt", {"cmd": "ble_adv", "enable": True}), (True, None))

    def test_physical_window_required_for_net_reset_and_unpair_all(self):
        for cmd in ("net_reset", "ble_unpair_all"):
            self.assertEqual(
                evaluate_cmd_policy("ble", {"cmd": cmd}, window_type="none"),
                (False, "PHYSICAL_WINDOW_REQUIRED"),
            )
            self.assertEqual(
                evaluate_cmd_policy("ble", {"cmd": cmd}, window_type="remote"),
                (False, "PHYSICAL_WINDOW_REQUIRED"),
            )
            self.assertEqual(
                evaluate_cmd_policy("ble", {"cmd": cmd}, window_type="physical"),
                (True, None),
            )
            # MQTT must never execute BLE physical-only commands
            self.assertEqual(
                evaluate_cmd_policy("mqtt", {"cmd": cmd}),
                (False, "unknown_cmd"),
            )

    def test_json_source_spoofing_cannot_bypass_mqtt_hmac(self):
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True)
        forged = {"cmd": "reboot", "source": "ble"}
        self.assertEqual(
            evaluate_cmd_policy("mqtt", forged, auth_verifier=v),
            (False, "auth_missing"),
        )

    def test_mqtt_ota_and_rollback_blocked_during_active_provisioning(self):
        for cmd in ("ota", "rollback"):
            self.assertEqual(
                evaluate_cmd_policy("mqtt", {"cmd": cmd}, prov_active=True),
                (False, "prov_in_progress"),
            )
            self.assertEqual(
                evaluate_cmd_policy("mqtt", {"cmd": cmd}, prov_active=False),
                (True, None),
            )

    def test_ble_net_reset_blocked_during_active_provisioning(self):
        self.assertEqual(
            evaluate_cmd_policy("ble", {"cmd": "net_reset"}, window_type="physical", prov_active=True),
            (False, "prov_in_progress"),
        )
        self.assertEqual(
            evaluate_cmd_policy("ble", {"cmd": "net_reset"}, window_type="physical", prov_active=False),
            (True, None),
        )


if __name__ == "__main__":
    unittest.main()
