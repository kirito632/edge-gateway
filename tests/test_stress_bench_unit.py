import hashlib
import hmac
import importlib.util
import os
import sys
import unittest


def _load_bench_module():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    path = os.path.join(root, "tools", "wokwi_stress_bench.py")
    spec = importlib.util.spec_from_file_location("wokwi_stress_bench", path)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


bench = _load_bench_module()


class TestStressBenchOffline(unittest.TestCase):
    def test_mqtt_remaining_length_roundtrip(self):
        for val in (0, 1, 127, 128, 16383, 16384, 2097151):
            enc = bench.encode_remaining_length(val)
            it = iter(enc)
            dec = bench.decode_remaining_length(lambda: next(it))
            self.assertEqual(dec, val)

    def test_mqtt_publish_packet_qos0_and_qos1_roundtrip(self):
        payload = b'{"boot":1,"seq":42}'
        pkt0 = bench.build_publish_packet("esp32s3/edge_gateway/telemetry/live", payload, qos=0)
        rem0 = bench.decode_remaining_length(iter(pkt0[1:]).__next__)
        body0 = pkt0[-rem0:]
        topic0, data0, qos0, pid0 = bench.parse_publish_body(pkt0[0], body0)
        self.assertEqual(topic0, "esp32s3/edge_gateway/telemetry/live")
        self.assertEqual(data0, payload)
        self.assertEqual(qos0, 0)
        self.assertIsNone(pid0)

        pkt1 = bench.build_publish_packet("esp32s3/edge_gateway/cmd", payload, qos=1, packet_id=1234)
        rem1 = bench.decode_remaining_length(iter(pkt1[1:]).__next__)
        body1 = pkt1[-rem1:]
        topic1, data1, qos1, pid1 = bench.parse_publish_body(pkt1[0], body1)
        self.assertEqual(topic1, "esp32s3/edge_gateway/cmd")
        self.assertEqual(data1, payload)
        self.assertEqual(qos1, 1)
        self.assertEqual(pid1, 1234)

    def test_parse_telemetry_single_and_batch(self):
        single = bench.parse_telemetry_payload(b'{"boot":3,"seq":10,"temp":25.1}')
        self.assertEqual(len(single), 1)
        self.assertEqual(single[0]["seq"], 10)

        batch = bench.parse_telemetry_payload(b'[{"boot":3,"seq":11},{"boot":3,"seq":12}]')
        self.assertEqual([x["seq"] for x in batch], [11, 12])

    def test_audit_sequence_pairs_gaps_reorders_dups_and_reboots(self):
        pairs = [
            (1, 1),
            (1, 2),
            (1, 4),  # missing 3 -> gap=1
            (1, 4),  # duplicate -> dup=1
            (1, 3),  # out of order -> out_of_order=1
            (2, 1),  # reboot -> boot_changes=1
            (2, 2),
        ]
        res = bench.audit_sequence_pairs(pairs)
        self.assertEqual(res.total_records, 7)
        self.assertEqual(res.unique_records, 6)
        self.assertEqual(res.missing_gaps, 1)
        self.assertEqual(res.duplicates, 1)
        self.assertEqual(res.out_of_order, 1)
        self.assertEqual(res.boot_changes, 1)

    def test_compute_interval_stats_jitter(self):
        ts = [0.0, 1000.0, 2005.0, 3000.0, 4020.0, 5000.0]
        stats = bench.compute_interval_stats(ts, expected_ms=1000.0)
        self.assertEqual(stats["count"], 5)
        self.assertAlmostEqual(stats["p50_ms"], 1000.0, places=2)
        self.assertAlmostEqual(stats["max_abs_jitter_ms"], 20.0, places=2)

    def test_sign_command_matches_canonical_hmac_sha256(self):
        key = "unit_test_secret_key"
        cmd = {"req_id": "r1", "cmd": "set_relay", "state": 1}
        signed = bench.sign_command(cmd, key, nonce="n_fixed", ts=1700000000)
        expected_canon = '{"cmd":"set_relay","nonce":"n_fixed","req_id":"r1","state":1,"ts":1700000000}'
        expected_sig = hmac.new(key.encode("utf-8"), expected_canon.encode("utf-8"), hashlib.sha256).hexdigest()
        self.assertEqual(bench.canonicalize_cmd_json(signed), expected_canon)
        self.assertEqual(signed["sig"], expected_sig)

    def test_evaluate_cmd_burst_acks_handles_replay_same_req_id(self):
        sent_meta = {
            "b000": ("get_status", 10.0, True),
            "b001": ("set_relay", 10.2, True),
            "b002": ("unknown_cmd", 10.4, False),
        }
        acks = [
            ({"req_id": "b000", "ok": True}, 10.1),
            ({"req_id": "b001", "ok": True}, 10.3),
            ({"req_id": "b002", "ok": False, "err": "unknown_cmd"}, 10.5),
            ({"req_id": "none", "ok": False, "err": "invalid_json"}, 10.6),
            # Replay of b001 carries the same req_id="b001" with err="auth_replay"
            ({"req_id": "b001", "ok": False, "err": "auth_replay"}, 10.7),
        ]
        res = bench.evaluate_cmd_burst_acks(acks, sent_meta, malformed_sent=1, replay_sent=1)
        self.assertEqual(res["total_tracked"], 5)
        self.assertEqual(res["total_acked"], 5)
        self.assertEqual(res["dropped_or_backpressured"], 0)
        self.assertEqual(res["valid_ok"], 2)
        self.assertEqual(res["invalid_rejected"], 2)
        self.assertEqual(res["malformed_acks"], 1)
        self.assertEqual(res["replay_rejected"], 1)

    def test_arg_parser_supports_interval_ms(self):
        args = bench.build_arg_parser().parse_args(["--mode", "quick", "--interval-ms", "200"])
        self.assertEqual(args.interval_ms, 200)

    def test_render_markdown_report_contains_all_sections(self):
        args = bench.build_arg_parser().parse_args(["--env", "wokwi", "--mode", "all"])
        sections = {
            "steady": {
                "duration_s": 20.0,
                "expected_interval_ms": 1000.0,
                "live_count": 20,
                "live_rate_hz": 1.0,
                "history_count": 20,
                "live_seq_audit": {"missing_gaps": 0, "out_of_order": 0, "duplicates": 0},
                "history_seq_audit": {"missing_gaps": 0, "out_of_order": 0, "duplicates": 0},
                "device_ts_interval": {"p50_ms": 1000.0, "p95_ms": 1005.0, "p99_ms": 1008.0, "max_ms": 1010.0, "max_abs_jitter_ms": 10.0},
                "status_before": None,
                "status_after": {"fw_ver": "1.2.0", "partition": "ota_0", "reset_reason": "POWERON", "coredump_part": True, "free_heap": 180000, "min_free_heap": 160000, "stack_hwm": {"sensor_poll": 2048}},
                "status_rtt_ms": 85.2,
            },
            "cmd_burst": {
                "total_sent": 24,
                "target_rate_hz": 6.0,
                "wall_s": 8.0,
                "acked_total": 22,
                "ack_ratio_pct": 91.7,
                "backpressure_dropped": 2,
                "valid_ok": 8,
                "invalid_rejected": 10,
                "malformed_rejected": 4,
                "rtt_p50_ms": 120.0,
                "rtt_p95_ms": 340.0,
                "rtt_p99_ms": 410.0,
                "rtt_max_ms": 450.0,
                "reboot_detected": False,
                "heap_delta_bytes": 0,
                "core1_live_during_burst": {"p99_ms": 1012.0, "max_abs_jitter_ms": 12.0},
            },
            "backfill": {
                "offline_sec": 25,
                "received_history_records": 25,
                "device_cache_drained_delta": 25,
                "device_cache_pending_after": 0,
                "drain_window_s": 5.0,
                "throughput_rec_per_sec": 5.0,
                "avg_batch_size": 1.0,
                "max_batch_size": 1,
                "seq_audit": {"missing_gaps": 0, "out_of_order": 0, "duplicates": 0},
                "live_count_during_backfill": 5,
                "live_during_backfill": {"p99_ms": 1010.0, "max_abs_jitter_ms": 10.0},
                "cmd_during_backfill": {"sent": 2, "ok": 2, "rtt_p50_ms": 180.0, "rtt_p95_ms": 420.0, "rtt_max_ms": 450.0},
            },
        }
        md = bench.render_markdown_report(args, sections)
        self.assertIn("steady", md)
        self.assertIn("cmd_burst", md)
        self.assertIn("backfill", md)
        self.assertIn("5.0 rec/s", md)
        self.assertIn("cmd_probe", md)
        self.assertIn("450.0 ms", md)


if __name__ == "__main__":
    unittest.main()
