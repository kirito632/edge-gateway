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

    def __init__(self, key: bytes | None, auth_required: bool, window_s: int = 300):
        self.key = key if (key is not None and 16 <= len(key) <= 64) else None
        self.auth_required = auth_required
        self.window_s = window_s
        self.replay_ring: deque[str] = deque(maxlen=self.REPLAY_SLOTS)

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
        v = CmdAuthVerifier(self.TEST_KEY, auth_required=True, window_s=300)
        cmd = sign_command(
            {"cmd": "get_status", "ts": 45, "nonce": "uptime-1"},
            self.TEST_KEY,
        )
        self.assertEqual(v.verify(cmd, time_synced=False, now_sec=50), (True, None))

        stale = sign_command(
            {"cmd": "get_status", "ts": 1732950000, "nonce": "epoch-while-unsynced"},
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


class TestOtaSemverAntiDowngrade(unittest.TestCase):
    def test_semver_upgrade_same_and_downgrade(self):
        self.assertEqual(compare_fw_versions("1.2.0", "1.1.9"), 1)
        self.assertEqual(compare_fw_versions("v1.1.0", "1.1.0"), 0)
        self.assertEqual(compare_fw_versions("1.0.9", "1.1.0"), -1)
        self.assertEqual(compare_fw_versions("1.1.0", "1.1.1"), -1)
        self.assertEqual(compare_fw_versions("2.0", "1.9.9"), 1)


if __name__ == "__main__":
    unittest.main()
