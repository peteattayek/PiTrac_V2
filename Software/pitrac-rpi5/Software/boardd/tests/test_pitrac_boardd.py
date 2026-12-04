# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""M1/M4 pitrac-boardd tests against real Protocol 4 (1.23) and Protocol 5 (1.46) fake RP2354B boards."""

from __future__ import annotations

import hashlib
import pathlib
import struct
import sys
import tempfile
import unittest

BOARDD_ROOT = pathlib.Path(__file__).resolve().parents[1]
if str(BOARDD_ROOT) not in sys.path:
    sys.path.insert(0, str(BOARDD_ROOT))

from pitrac_boardd import pitrac_link as pl
from pitrac_boardd.daemon import BoardDaemonCore
from pitrac_boardd.leases import PeerIdentity, PeerRole
from pitrac_boardd.ota import classify_upd_status, compute_hist_deltas, parse_shutdown_check_output


def build_fake_tbyb_image(major: int = 1, minor: int = 24, size: int = 4096) -> bytes:
    """Build a minimal valid RP2350 Arm Secure TBYB image_def binary."""
    buf = bytearray(size)
    # IMAGE_DEF block: MARKER_START, item 0x42 (size=1, img_type=0x9021 = arm_s|tbyb),
    # item 0x48 (size=2, minor, major), item 0xFF (size=3), link=0, MARKER_END
    struct.pack_into("<I", buf, 0, pl.MARKER_START)
    struct.pack_into("<BBH", buf, 4, 0x42, 1, 0x1021 | 0x8000)
    struct.pack_into("<BBHHH", buf, 8, 0x48, 2, 0, minor, major)
    struct.pack_into("<BBHII", buf, 16, 0xFF, 3, 0, 0, pl.MARKER_END)
    return bytes(buf)


class FakeBoardPort:
    """In-memory Protocol 4 RP2354B board speaking real framed CRC-16 packets."""

    def __init__(self, *, proto: int = 4, version: int = (1 << 16) | 23, partitioned: bool = True) -> None:
        self.proto = proto
        self.version = version
        self.partitioned = partitioned
        self.power_state = 3  # RUNNING
        self.fault = 0
        self.mv = 5200
        self.hist = [5, 0, 3, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
        self.upd_state = 0
        self.upd_err = 0
        self.upd_size = 0
        self.upd_buf = bytearray()
        self.upd_digest = b""
        self.upd_staged_ver = 0
        self.upd_result = 0
        self.upd_from = version
        self.upd_to = version
        self.upd_detail = 0

        self.session = 0x5EED0001
        self.next_ticket = 0
        self.tickets: dict[tuple[int, int], dict] = {}
        self.executed_commands: list[str] = []
        self.cli_overrides: dict[str, str] = {}
        self.shot_report_payload: bytes | None = None

        self.dec = pl.Decoder()
        self.rx = bytearray()
        self.drop_next_cli_reply = False
        self.drop_next_apply_reply = False
        self.fail_io = False

    def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
        if self.fail_io:
            raise pl.WriteFailure(0, len(data), OSError("UART unplugged"))
        for b in data:
            f = self.dec.push(b, 0.0)
            if f is not None:
                self._handle(f)
        return len(data)

    def read(self, timeout: float) -> bytes:
        if self.fail_io:
            raise OSError("UART unplugged")
        out = bytes(self.rx)
        self.rx.clear()
        return out

    def close(self) -> None:
        pass

    def _reply(self, ftype: int, seq: int, payload: bytes) -> None:
        self.rx.extend(pl.encode(ftype | pl.RESPONSE, seq, payload))

    def _handle(self, f: pl.Frame) -> None:
        if f.type == pl.PING:
            self._reply(f.type, f.seq, struct.pack("<BBI", 0, self.proto, self.version))
        elif f.type == pl.INFO:
            stamp = b"Nov 27 2026 22:52:29"
            flags = (1 if self.partitioned else 0) | 4
            self._reply(
                f.type,
                f.seq,
                struct.pack(
                    "<BI20sBbBIIIII",
                    0,
                    self.version,
                    stamp,
                    0,
                    0,
                    flags,
                    0x002000,
                    0x0FA000,
                    0x0FC000,
                    0x0FA000,
                    288 * 1024,
                ),
            )
        elif f.type == pl.STATUS:
            self._reply(
                f.type,
                f.seq,
                struct.pack("<BBBHBII", 0, self.power_state, self.fault, self.mv, 0x07, 10000, 5000),
            )
        elif f.type == pl.HIST:
            self._reply(f.type, f.seq, struct.pack("<B16I", 0, *self.hist))
        elif f.type == pl.SHOT_REPORT:
            if self.proto < pl.SHOT_PROTO:
                self._reply(f.type, f.seq, struct.pack("<B", pl.E_LINK_UNKNOWN))
                return
            if self.shot_report_payload is not None:
                self._reply(f.type, f.seq, self.shot_report_payload)
            else:
                empty = struct.pack(
                    pl.SHOT_HDR,
                    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                    pl.SHOT_NO_LUT_BIN, 0, 0, 0, 0,
                )
                self._reply(f.type, f.seq, empty)
        elif f.type == pl.UPD_STATUS:
            self._reply(
                f.type,
                f.seq,
                struct.pack(
                    "<BBBIIIBIIB",
                    0,
                    self.upd_state,
                    self.upd_err,
                    self.upd_size,
                    len(self.upd_buf),
                    self.upd_staged_ver,
                    self.upd_result,
                    self.upd_from,
                    self.upd_to,
                    self.upd_detail,
                ),
            )
        elif f.type == pl.UPD_BEGIN:
            if not self.partitioned:
                self._reply(f.type, f.seq, struct.pack("<BI", pl.ERRORS.index("NO_SLOT"), 0))
                return
            self.upd_size = struct.unpack_from("<I", f.payload, 0)[0]
            self.upd_digest = bytes(f.payload[4:36])
            self.upd_buf = bytearray()
            self.upd_state = 1
            self._reply(f.type, f.seq, struct.pack("<BI", 0, pl.DATA_MAX))
        elif f.type == pl.UPD_DATA:
            off = struct.unpack_from("<I", f.payload, 0)[0]
            chunk = f.payload[4:]
            if off != len(self.upd_buf):
                self._reply(f.type, f.seq, struct.pack("<BI", pl.ERRORS.index("OFFSET"), len(self.upd_buf)))
                return
            self.upd_buf.extend(chunk)
            self._reply(f.type, f.seq, struct.pack("<BI", 0, len(self.upd_buf)))
        elif f.type == pl.UPD_END:
            img = pl.parse_image_def(bytes(self.upd_buf))
            if hashlib.sha256(self.upd_buf).digest() != self.upd_digest:
                self._reply(f.type, f.seq, struct.pack("<BI", pl.ERRORS.index("DIGEST"), 0))
                return
            self.upd_staged_ver = (img["version"][0] << 16) | img["version"][1]
            self.upd_state = 2
            self._reply(f.type, f.seq, struct.pack("<BI", 0, self.upd_staged_ver))
        elif f.type == pl.UPD_APPLY:
            if self.upd_state != 2:
                self._reply(f.type, f.seq, struct.pack("<B", pl.ERRORS.index("STATE")))
                return
            self.upd_state = 3
            if self.drop_next_apply_reply:
                self.drop_next_apply_reply = False
                return  # Simulate lost ACK after board accepted APPLY (retry will see STATE error)
            self._reply(f.type, f.seq, struct.pack("<B", 0))
        elif f.type == pl.UPD_ABORT:
            self.upd_state = 0
            self.upd_buf.clear()
            self._reply(f.type, f.seq, struct.pack("<B", 0))
        elif f.type == pl.CLI_BEGIN:
            if self.proto < 4:
                self._reply(f.type, f.seq, struct.pack("<B", pl.E_LINK_UNKNOWN))
                return
            self.next_ticket += 1
            t = self.next_ticket
            self.tickets[(self.session, t)] = {"state": "issued", "out": b"", "crc": 0xFFFF, "flags": 0}
            self._reply(f.type, f.seq, struct.pack("<BII", 0, self.session, t))
        elif f.type == pl.CLI:
            s, t = struct.unpack_from("<II", f.payload, 0)
            line = f.payload[8:].decode("ascii")
            rec = self.tickets.get((s, t))
            if rec is None:
                self._reply(f.type, f.seq, struct.pack(pl.RESULT, pl.E_LINK_SESSION, 0, s, t, 0, 0))
                return
            if rec["state"] == "issued":
                self.executed_commands.append(line)
                if line == "fault clear" and self.power_state == 3 and self.fault in (7, 8, 9):
                    self.fault = 0
                out_str = self.cli_overrides.get(line, f"OK: {line}\n")
                out = out_str.encode("ascii")
                rec["state"] = "done"
                rec["out"] = out
                rec["crc"] = pl.crc16(out)
                if self.drop_next_cli_reply:
                    self.drop_next_cli_reply = False
                    return  # Simulate crash/loss right after board executed it
                for off in range(0, len(out), pl.CHUNK):
                    chunk = out[off : off + pl.CHUNK]
                    self._reply(pl.CLI_OUT, f.seq, struct.pack(pl.OUT_HDR, s, t, off) + chunk)
                self._reply(f.type, f.seq, struct.pack(pl.RESULT, 0, 0, s, t, len(out), rec["crc"]))
            elif rec["state"] == "done":
                self._reply(
                    f.type,
                    f.seq,
                    struct.pack(pl.RESULT, 0, pl.F_REPEAT, s, t, len(rec["out"]), rec["crc"]),
                )
            elif rec["state"] == "cancelled":
                self._reply(f.type, f.seq, struct.pack(pl.RESULT, 0, pl.F_CANCELLED | pl.F_REPEAT, s, t, 0, 0))
        elif f.type == pl.CLI_ABORT:
            s, t = struct.unpack_from("<II", f.payload, 0)
            rec = self.tickets.get((s, t))
            if rec is None:
                self._reply(f.type, f.seq, struct.pack(pl.RESULT, pl.E_LINK_SESSION, 0, s, t, 0, 0))
                return
            if rec["state"] == "issued":
                rec["state"] = "cancelled"
                self._reply(f.type, f.seq, struct.pack(pl.RESULT, 0, pl.F_CANCELLED, s, t, 0, 0))
            elif rec["state"] == "done":
                self._reply(
                    f.type,
                    f.seq,
                    struct.pack(pl.RESULT, 0, pl.F_REPEAT, s, t, len(rec["out"]), rec["crc"]),
                )
            elif rec["state"] == "cancelled":
                self._reply(f.type, f.seq, struct.pack(pl.RESULT, 0, pl.F_CANCELLED | pl.F_REPEAT, s, t, 0, 0))


class TestPitracBoarddM1(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.state_dir = pathlib.Path(self.tmp.name)
        self.board = FakeBoardPort()
        self.lm_stopped = False
        self.poweroff_called = False
        self.now_ms = 1000
        self.core = BoardDaemonCore(
            link_factory=lambda: pl.Link(self.board, timeout=0.02, tries=2),
            state_dir=self.state_dir,
            clock_ms=lambda: self.now_ms,
            stop_lm_fn=self._stop_lm,
            poweroff_fn=self._poweroff,
        )
        self.core.connect_and_reconcile()
        self.cam = PeerIdentity(uid=1001, gid=1001, pid=2001, role=PeerRole.CAM)
        self.web = PeerIdentity(uid=1002, gid=1002, pid=2002, role=PeerRole.WEB)
        self.unknown = PeerIdentity(uid=9999, gid=9999, pid=9999, role=PeerRole.UNKNOWN)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _stop_lm(self) -> bool:
        self.lm_stopped = True
        return True

    def _poweroff(self) -> str:
        self.poweroff_called = True
        return "requested (mock systemctl poweroff)"

    def test_peercred_role_authorization_and_forbidden_commands(self) -> None:
        # Web cannot acquire SHOT_SESSION; Cam cannot acquire SUPERVISED_CAL or OTA_UPDATE
        r = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
        self.assertFalse(r["ok"])
        self.assertEqual(r["error"], "PERMISSION_DENIED")

        r = self.core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
        self.assertFalse(r["ok"])
        self.assertEqual(r["error"], "PERMISSION_DENIED")

        r = self.core.handle_request(self.unknown, {"op": "acquire_lease", "params": {"kind": "MONITOR"}})
        self.assertFalse(r["ok"])
        self.assertEqual(r["error"], "PERMISSION_DENIED")

        # Hard safety filter rejects seated power-cut / BOOTSEL / GPIO27 over IPC
        lease = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
        self.assertTrue(lease["ok"])
        for forbidden in ("forceoff confirm", "reset force confirm", "bootsel force confirm", "gpio 27 1", "gpio 10 1", "adc5vcal 5.0 confirm"):
            res = self.core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": forbidden}})
            self.assertFalse(res["ok"], f"{forbidden} must be rejected")
            self.assertEqual(res["error"], "FORBIDDEN_COMMAND")
        self.assertEqual(self.board.executed_commands, [])

        # Procedural 30% open-load stop enforced in software
        res = self.core.handle_request(
            self.web,
            {
                "op": "run_supervised_cli",
                "params": {"command": "strobe pulse 20", "gate_percent": 30.0, "measured_peak_amps": 0.01},
            },
        )
        self.assertFalse(res["ok"])
        self.assertEqual(res["error"], "OPEN_LOAD_STOP")

    def test_1_23_capability_gating_blocks_detected_arm_and_live_arm(self) -> None:
        st = self.core.handle_request(self.web, {"op": "get_status"})
        self.assertTrue(st["ok"])
        gates = st["data"]["gates"]
        self.assertTrue(gates["can_start_diagnostics"])
        self.assertFalse(gates["can_arm_dry"])
        self.assertFalse(gates["can_arm_live"])
        self.assertTrue(gates["can_run_maintenance_or_ota"])

        l = self.core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
        self.assertTrue(l["ok"])
        arm = self.core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False}})
        self.assertFalse(arm["ok"])
        self.assertEqual(arm["error"], "CAPABILITY_UNAVAILABLE")

    def test_pre_write_ticket_journal_crash_before_first_byte_and_after_execution(self) -> None:
        # Case A: Crash AFTER CLI_BEGIN + fsync, BEFORE first CLI byte goes out
        lease = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
        self.assertTrue(lease["ok"])

        class SimulatedCrash(RuntimeError):
            pass

        with self.assertRaises(SimulatedCrash):
            with self.core._uart_lock:
                self.core._run_ticketed_cli_locked(
                    "stat",
                    intent="crash_before_send",
                    pre_send_hook=lambda _s, _t: (_ for _ in ()).throw(SimulatedCrash("boom before wire")),
                )
        # Zero CLI commands executed on board, yet ticket IS durably journaled on disk!
        self.assertEqual(self.board.executed_commands, [])
        restarted = BoardDaemonCore(
            link_factory=lambda: pl.Link(self.board, timeout=0.02, tries=2),
            state_dir=self.state_dir,
        )
        rec = restarted.connect_and_reconcile()
        self.assertEqual(len(rec["reconciled_tickets"]), 1)
        self.assertEqual(restarted.journal.get(self.board.session, 1).state, "CANCELLED")
        self.assertEqual(self.board.executed_commands, [])

        # Case B: Crash AFTER first CLI byte executed on board (reply lost) -> startup reconciles, never re-runs!
        self.board.drop_next_cli_reply = True
        with self.core._uart_lock:
            # Force single-send failure by making board drop first reply then checking journal
            r = self.core._run_ticketed_cli_locked("cam", intent="crash_after_send")
        # Board ran `cam` ONCE (even though first reply dropped and retry got F_REPEAT)
        self.assertEqual(self.board.executed_commands, ["cam"])
        self.assertEqual(r["outcome"], "done")

    def test_unified_handover_and_client_death_while_armed(self) -> None:
        # Enable WP6 capability flag on fake board to exercise armed handover & disconnect recovery
        self.core._capabilities.detected_dry_pass_arm = True
        l_cam = self.core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
        self.assertTrue(l_cam["ok"])
        arm = self.core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False}})
        self.assertTrue(arm["ok"])
        self.assertTrue(self.core.leases.shot_armed)

        # Unified handover: web requests OTA_UPDATE -> blocks arms, disarms MCU & verifies, stops LM, grants OTA lease
        l_ota = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
        self.assertTrue(l_ota["ok"])
        self.assertFalse(self.core.leases.shot_armed)
        self.assertTrue(self.lm_stopped)

        # Release OTA, re-arm, then drop UART and kill cam client -> RECONCILE_REQUIRED latched!
        self.core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": l_ota["data"]["lease_id"]}})
        self.core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
        self.core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False}})
        self.board.fail_io = True
        self.core.on_client_disconnect(self.cam)
        self.assertTrue(self.core.leases.reconcile_required)

        # Blocked while RECONCILE_REQUIRED
        blocked = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
        self.assertFalse(blocked["ok"])
        self.assertEqual(blocked["error"], "RECONCILE_REQUIRED")

        # Restore UART and reconcile cleanly
        self.board.fail_io = False
        rec = self.core.handle_request(self.web, {"op": "reconcile"})
        self.assertTrue(rec["ok"])
        self.assertFalse(self.core.leases.reconcile_required)

    def test_reviewed_ota_paths_and_shutdown_deltas(self) -> None:
        img_new = build_fake_tbyb_image(1, 24)
        img_same = build_fake_tbyb_image(1, 23)
        p_new = self.state_dir / "pitrac_1_24.bin"
        p_same = self.state_dir / "pitrac_1_23.bin"
        p_new.write_bytes(img_new)
        p_same.write_bytes(img_same)
        sha_new = hashlib.sha256(img_new).hexdigest()
        sha_same = hashlib.sha256(img_same).hexdigest()

        l_ota = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
        self.assertTrue(l_ota["ok"])

        # Bad SHA rejected
        bad = self.core.handle_request(
            self.web, {"op": "ota_preflight", "params": {"image_path": str(p_new), "expected_sha256": "00" * 32}}
        )
        self.assertFalse(bad["ok"])
        self.assertEqual(bad["error"], "MANIFEST_MISMATCH")

        # Non-newer version requires explicit ack
        nn = self.core.handle_request(
            self.web, {"op": "ota_preflight", "params": {"image_path": str(p_same), "expected_sha256": sha_same}}
        )
        self.assertFalse(nn["ok"])
        self.assertEqual(nn["error"], "NON_NEWER_ACK_REQUIRED")

        # Lost APPLY reply -> APPLY_UNCERTAIN blocks blind re-apply!
        self.board.drop_next_apply_reply = True
        unc = self.core.handle_request(
            self.web, {"op": "ota_apply", "params": {"image_path": str(p_new), "expected_sha256": sha_new}}
        )
        self.assertFalse(unc["ok"])
        self.assertEqual(unc["error"], "APPLY_UNCERTAIN")
        again = self.core.handle_request(
            self.web, {"op": "ota_apply", "params": {"image_path": str(p_new), "expected_sha256": sha_new}}
        )
        self.assertFalse(again["ok"])
        self.assertEqual(again["error"], "APPLY_UNCERTAIN")

        # Simulate clean reboot into 1.24 + TRIAL_BOUGHT_OK + clean LINK_HIST deltas
        self.board.version = (1 << 16) | 24
        self.board.upd_state = 0
        self.board.upd_result = 1  # installed
        self.board.upd_detail = 0  # trial bought ok
        self.board.upd_from = (1 << 16) | 23
        self.board.upd_to = (1 << 16) | 24
        self.board.hist[0] += 1  # boots +1
        self.board.hist[2] += 1  # shutdown request +1
        self.board.hist[3] += 1  # shutdown clean +1
        rec = self.core.handle_request(self.web, {"op": "ota_reconcile"})
        self.assertTrue(rec["ok"])
        self.assertEqual(rec["data"]["classification"]["outcome"], "TRIAL_BOUGHT_OK")
        self.assertTrue(rec["data"]["hist_deltas"]["clean_board_shutdown_verified"])

    def test_fw_update_outcomes_and_shutdown_check_stdout_parser(self) -> None:
        self.assertEqual(classify_upd_status({"result": 1, "detail": 0})["outcome"], "TRIAL_BOUGHT_OK")
        self.assertEqual(classify_upd_status({"result": 1, "detail": 1})["outcome"], "INSTALLED_WITHOUT_TRIAL")
        self.assertEqual(classify_upd_status({"result": 2, "detail": 0})["outcome"], "ROLLED_BACK")
        self.assertEqual(classify_upd_status({"result": 3, "detail": pl.ERRORS.index("FLASH")})["outcome"], "INSTALL_FAILED")
        cln = classify_upd_status({"result": 3, "detail": pl.ERRORS.index("CLEANUP")})
        self.assertEqual(cln["outcome"], "CLEANUP_FAILED")
        self.assertTrue(cln["auto_reset_forbidden"])

        # Both safe & NOT safe exit 0 in shell; stdout text MUST govern verdict!
        not_safe = parse_shutdown_check_output(
            "pitrac: NOT safe -- / (/dev/mmcblk0p2) is still writable: would leave RPI5_ON (GPIO22) high"
        )
        self.assertTrue(not_safe["parsed"])
        self.assertFalse(not_safe["safe_to_drop_rpi5_on"])
        self.assertEqual(not_safe["verdict"], "NOT_SAFE")

        safe = parse_shutdown_check_output("pitrac: safe -- all block mounts are read-only")
        self.assertTrue(safe["parsed"])
        self.assertTrue(safe["safe_to_drop_rpi5_on"])
        self.assertEqual(safe["verdict"], "SAFE")

        bad = parse_shutdown_check_output("")
        self.assertFalse(bad["parsed"])
        self.assertFalse(bad["safe_to_drop_rpi5_on"])

        # Clean shutdown delta fails if timeout or power_cut incremented
        h0 = [0] * 16
        h1 = [1, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
        self.assertFalse(compute_hist_deltas(h0, h1)["clean_board_shutdown_verified"])

    def test_protocol_5_1_46_dry_shot_arm_disarm_and_binary_report(self) -> None:
        # Protocol 4 (1.23) fails closed on get_shot_report
        r4 = self.core.handle_request(self.cam, {"op": "get_shot_report"})
        self.assertFalse(r4["ok"])
        self.assertEqual(r4["error"], "CAPABILITY_UNAVAILABLE")

        # Stand up a Protocol 5 / image 1.46 (Checkpoint 2 DRY ONLY) fake board
        board5 = FakeBoardPort(proto=5, version=(1 << 16) | 46, partitioned=True)
        with tempfile.TemporaryDirectory() as td5:
            core5 = BoardDaemonCore(
                link_factory=lambda: pl.Link(board5, timeout=0.02, tries=2),
                state_dir=pathlib.Path(td5),
                clock_ms=lambda: self.now_ms,
                stop_lm_fn=self._stop_lm,
                poweroff_fn=self._poweroff,
            )
            boot = core5.connect_and_reconcile()
            caps = boot["capabilities"]
            self.assertEqual(caps["protocol"], 5)
            self.assertEqual(caps["fw_version_str"], "1.46")
            self.assertTrue(caps["detected_dry_pass_arm"])
            self.assertTrue(caps["binary_shot_report"])
            # Checkpoint 2 (1.46) is DRY ONLY: live attestation MUST stay False!
            self.assertFalse(caps["live_strobe_attestation"])

            # Cameras ready -> can_arm_dry True, can_arm_live MUST stay False
            core5.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})
            st = core5.handle_request(self.web, {"op": "get_status"})
            self.assertTrue(st["data"]["gates"]["can_arm_dry"])
            self.assertFalse(st["data"]["gates"]["can_arm_live"])

            # Acquire SHOT_SESSION; live arm MUST fail closed
            self.assertTrue(core5.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])
            live_ref = core5.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True}})
            self.assertFalse(live_ref["ok"])
            self.assertEqual(live_ref["error"], "LIVE_NOT_ATTESTED")

            # MCU refusal on `shot arm` fails cleanly without latching shot_armed
            board5.cli_overrides["shot arm"] = "REFUSED: beam is off.\n"
            ref = core5.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False}})
            self.assertFalse(ref["ok"])
            self.assertEqual(ref["error"], "BOARD_REFUSED")
            self.assertFalse(core5.leases.shot_armed)

            # Successful dry arm issues `shot arm` over ticketed CLI and exposes shot_armed in get_status
            board5.cli_overrides["shot arm"] = "shot ARMED (dry only, hand RH, mode lut).\n"
            arm = core5.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False}})
            self.assertTrue(arm["ok"])
            self.assertEqual(arm["data"]["generation"], 1)
            self.assertFalse(arm["data"]["strobe_live"])
            self.assertIn("shot arm", board5.executed_commands)
            st_armed = core5.handle_request(self.cam, {"op": "get_status"})
            self.assertTrue(st_armed["data"]["shot_armed"])
            self.assertFalse(st_armed["data"]["armed_live"])

            # Encode a real Protocol 5 LINK_SHOT_REPORT (dry LUT bin 60, 3 pulses, peak_ma=0)
            pulses = [(0, 9, 0), (789, 10, 0), (1578, 12, 0)]
            hdr = struct.pack(
                pl.SHOT_HDR,
                0,                      # status OK
                7,                      # seq
                123456,                 # t_ms
                pl.SHOT_F_SPEED_VALID,  # flags (dry, valid speed)
                1,                      # end = FIRED
                6,                      # ended_in = SHOT_LOGGING
                0,                      # hand = RH
                0,                      # mode = lut
                0,                      # quality
                1200,                   # cmp_transit_us
                1180000,                # adc_transit_ns
                2800,                   # adc_peak
                410,                    # adc_baseline
                0,                      # adc_sat_samples
                12,                     # adc_asym_q8
                60250,                  # speed_mm_s -> 60.25 m/s
                60,                     # lut_bin
                0,                      # lut_flags
                220,                    # t_cam_ns -> 0.22 us
                195,                    # first_delay_us
                len(pulses),
            )
            board5.shot_report_payload = hdr + b"".join(struct.pack(pl.SHOT_PULSE, *p) for p in pulses)

            rep = core5.handle_request(self.cam, {"op": "get_shot_report"})
            self.assertTrue(rep["ok"])
            d = rep["data"]
            self.assertEqual(d["seq"], 7)
            self.assertEqual(d["end_name"], "FIRED")
            self.assertFalse(d["live"])
            self.assertTrue(d["speed_valid"])
            self.assertAlmostEqual(d["speed_mps"], 60.25, places=3)
            self.assertEqual(d["lut_bin"], 60)
            self.assertAlmostEqual(d["t_cam_us"], 0.22, places=3)
            self.assertEqual(len(d["pulses"]), 3)
            self.assertEqual(
                d["pulses"][1],
                {"t_rise_us": 789, "width_us": 10, "peak_ma": 0, "unwatched": False},
            )
            self.assertEqual(d["host_generation"], 1)

            # Fallback report with SHOT_NO_LUT_BIN (0xFF) & SHOT_F_UNCERTAIN
            hdr_fb = struct.pack(
                pl.SHOT_HDR,
                0, 8, 124000,
                pl.SHOT_F_FALLBACK | pl.SHOT_F_UNCERTAIN,
                1, 6, 1, 0, 0x04, 1500, 0, 0, 0, 0, 0, 0,
                pl.SHOT_NO_LUT_BIN, 0, 230, 0, 1,
            ) + struct.pack(pl.SHOT_PULSE, 0, 9, 0)
            board5.shot_report_payload = hdr_fb
            rep_fb = core5.handle_request(self.web, {"op": "get_shot_report"})
            self.assertTrue(rep_fb["ok"])
            self.assertIsNone(rep_fb["data"]["lut_bin"])
            self.assertTrue(rep_fb["data"]["used_fallback"])
            self.assertTrue(rep_fb["data"]["interval_uncertain"])
            self.assertEqual(rep_fb["data"]["hand"], "LH")

            # Unauthorized peer rejected
            unauth = core5.handle_request(self.unknown, {"op": "get_shot_report"})
            self.assertFalse(unauth["ok"])
            self.assertEqual(unauth["error"], "PERMISSION_DENIED")

            # Explicit disarm sends `shot disarm` and verifies MCU status
            dis = core5.handle_request(self.cam, {"op": "disarm_shot"})
            self.assertTrue(dis["ok"])
            self.assertIn("shot disarm", board5.executed_commands)
            st_idle = core5.handle_request(self.cam, {"op": "get_status"})
            self.assertFalse(st_idle["data"]["shot_armed"])

            # Optional enable_beam_for_dry turns beam on before `shot arm` and beam off on disarm
            board5.executed_commands.clear()
            board5.cli_overrides["beam on"] = "beam ON at 104166 Hz, 2.00 % duty\n"
            board5.cli_overrides["beam off"] = "beam off\n"
            arm_b = core5.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}}
            )
            self.assertTrue(arm_b["ok"])
            self.assertEqual(board5.executed_commands[:2], ["beam on", "shot arm"])
            dis_b = core5.handle_request(self.cam, {"op": "disarm_shot"})
            self.assertTrue(dis_b["ok"])
            self.assertEqual(board5.executed_commands[-2:], ["shot disarm", "beam off"])

            # 1.46 DRY ONLY must still refuse verify_live_readiness
            v146 = core5.handle_request(self.web, {"op": "verify_live_readiness"})
            self.assertFalse(v146["ok"])
            self.assertEqual(v146["error"], "CAPABILITY_UNAVAILABLE")

    def test_protocol_5_1_63_wp5_live_readiness_arm_and_unwatched_tail(self) -> None:
        board63 = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
        with tempfile.TemporaryDirectory() as td63:
            core63 = BoardDaemonCore(
                link_factory=lambda: pl.Link(board63, timeout=0.02, tries=2),
                state_dir=pathlib.Path(td63),
                clock_ms=lambda: self.now_ms,
                stop_lm_fn=self._stop_lm,
                poweroff_fn=self._poweroff,
            )
            boot = core63.connect_and_reconcile()
            caps = boot["capabilities"]
            self.assertEqual(caps["protocol"], 5)
            self.assertEqual(caps["fw_version_str"], "1.63")
            self.assertTrue(caps["detected_dry_pass_arm"])
            self.assertTrue(caps["binary_shot_report"])
            self.assertTrue(caps["live_strobe_attestation"])

            # Starts fail-closed: can_arm_live MUST be False until verify_live_readiness proves live MCU state
            core63.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})
            st0 = core63.handle_request(self.web, {"op": "get_status"})
            self.assertTrue(st0["data"]["gates"]["can_arm_dry"])
            self.assertFalse(st0["data"]["gates"]["can_arm_live"])

            self.assertTrue(
                core63.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"]
            )
            ref0 = core63.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True}})
            self.assertFalse(ref0["ok"])
            self.assertEqual(ref0["error"], "LIVE_NOT_ATTESTED")

            # Live OFF or uncalibrated (no session cap) MUST NOT attest live readiness
            board63.cli_overrides["strobe live"] = (
                "live     : OFF -- last ended: never\n"
                "may arm  : yes -- 'strobe live on' prints the checklist\n"
            )
            v_off = core63.handle_request(self.web, {"op": "verify_live_readiness"})
            self.assertTrue(v_off["ok"])
            self.assertFalse(v_off["data"]["attested"])
            self.assertFalse(v_off["data"]["status"]["gates"]["can_arm_live"])

            board63.cli_overrides["strobe live"] = (
                "live     : *** ARMED *** for 5 s; idle exit in 295 s\n"
                "staircase: proven to level 436 (42.58 %); may raise to 467 (45.61 %, TP3 4.56 V)\n"
                "cap      : none yet -- a solved 'strobe cal' sets one\n"
                "may fire : yes\n"
            )
            v_nocap = core63.handle_request(self.web, {"op": "verify_live_readiness"})
            self.assertTrue(v_nocap["ok"])
            self.assertFalse(v_nocap["data"]["attested"])

            # Calibrated & armed `strobe live` output attests live readiness on current epoch
            board63.cli_overrides["strobe live"] = (
                "live     : *** ARMED *** for 12 s; idle exit in 288 s\n"
                "watchdog : off: not armed with a Pi powered (a reset would cut its power)\n"
                "staircase: proven to level 436 (42.58 %); may raise to 467 (45.61 %, TP3 4.56 V)\n"
                "           ceiling 717 (70.02 %, TP3 7.00 V)\n"
                "cap      : level 467 (45.61 %, TP3 4.56 V), from 'strobe cal': where the\n"
                "           current could first reach the 10.8 A stop. Re-run the cal to move it.\n"
                "may fire : yes\n"
                "budget   : 0.00 of 30.0 mC used in the last 10 s; >= 100 ms between firings\n"
            )
            v_ok = core63.handle_request(self.web, {"op": "verify_live_readiness"})
            self.assertTrue(v_ok["ok"])
            self.assertTrue(v_ok["data"]["attested"])
            self.assertTrue(v_ok["data"]["status"]["gates"]["can_arm_live"])

            # Live arm issues explicit `shot arm live` over ticketed CLI
            board63.cli_overrides["shot arm live"] = "shot ARMED (LIVE, hand RH, mode lut).\n"
            arm_live = core63.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True}})
            self.assertTrue(arm_live["ok"])
            self.assertTrue(arm_live["data"]["strobe_live"])
            self.assertIn("shot arm live", board63.executed_commands)

            # Live D3 long-span report: watched pulses carry real mA, tail pulses > 30 ms carry 0xFFFF
            pulses = [
                (0, 9, 9015),
                (5000, 9, 8990),
                (35000, 9, pl.SHOT_PEAK_UNWATCHED),
                (65000, 9, pl.SHOT_PEAK_UNWATCHED),
            ]
            hdr_live = struct.pack(
                pl.SHOT_HDR,
                0, 12, 234567,
                pl.SHOT_F_SPEED_VALID | pl.SHOT_F_LIVE,
                1, 6, 0, 0, 0,
                18000, 17900000, 2900, 405, 0, 4, 4200, 4, 0, 215, 210, len(pulses),
            )
            board63.shot_report_payload = hdr_live + b"".join(struct.pack(pl.SHOT_PULSE, *p) for p in pulses)
            rep = core63.handle_request(self.cam, {"op": "get_shot_report"})
            self.assertTrue(rep["ok"])
            d = rep["data"]
            self.assertTrue(d["live"])
            self.assertEqual(d["pulses"][0], {"t_rise_us": 0, "width_us": 9, "peak_ma": 9015, "unwatched": False})
            self.assertEqual(
                d["pulses"][2],
                {"t_rise_us": 35000, "width_us": 9, "peak_ma": 0xFFFF, "unwatched": True},
            )

            # Disarm, take SUPERVISED_CAL, run `strobe live off` -> invalidates live attestation!
            self.assertTrue(core63.handle_request(self.cam, {"op": "disarm_shot"})["ok"])
            self.assertTrue(
                core63.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"]
            )
            self.assertTrue(
                core63.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "strobe live off"}})["ok"]
            )
            st_after = core63.handle_request(self.web, {"op": "get_status"})
            self.assertFalse(st_after["data"]["gates"]["can_arm_live"])

    def test_reconcile_clears_running_soft_fault_but_refuses_hard_fault(self) -> None:
        # Non-rail-dropping operational fault (CAM_TIMEOUT = 9) while PS_RUNNING (state 3)
        self.board.power_state = 3
        self.board.fault = 9  # CAM_TIMEOUT
        self.core.leases.flag_reconcile_required("CAM_TIMEOUT during diagnostic")

        rec = self.core.handle_request(self.web, {"op": "reconcile"})
        self.assertTrue(rec["ok"], rec)
        self.assertEqual(rec["data"]["cleared_soft_fault"], "CAM_TIMEOUT")
        self.assertIn("fault clear", self.board.executed_commands)
        self.assertFalse(self.core.leases.reconcile_required)
        self.assertEqual(rec["data"]["status"]["fault_code"], 0)

        # Hard/strobe fault (STROBE_OVERCURRENT = 10) must NEVER be auto-cleared by reconcile!
        self.board.executed_commands.clear()
        self.board.power_state = 3
        self.board.fault = 10  # STROBE_OVERCURRENT
        self.core.leases.flag_reconcile_required("hard fault")
        rec_hard = self.core.handle_request(self.web, {"op": "reconcile"})
        self.assertFalse(rec_hard["ok"])
        self.assertEqual(rec_hard["error"], "RECONCILE_FAILED")
        self.assertNotIn("fault clear", self.board.executed_commands)
        self.assertTrue(self.core.leases.reconcile_required)


if __name__ == "__main__":
    unittest.main()
