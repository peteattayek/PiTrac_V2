# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""M1/M4 pitrac-boardd tests against real Protocol 4 (1.23) and Protocol 5 (1.46) fake RP2354B boards."""

from __future__ import annotations

from contextlib import nullcontext
import errno
import hashlib
import pathlib
import re
import struct
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

BOARDD_ROOT = pathlib.Path(__file__).resolve().parents[1]
if str(BOARDD_ROOT) not in sys.path:
    sys.path.insert(0, str(BOARDD_ROOT))

from pitrac_boardd import pitrac_link as pl
import pitrac_boardd.daemon as daemon_mod
from pitrac_boardd.daemon import (
    BoardDaemonCore,
    _read_bounded_json_line,
    _stop_lm_and_verify_camera_release,
)
from pitrac_boardd.leases import PeerIdentity, PeerRole, validate_ipc_cli_command
from pitrac_boardd.ota import classify_upd_status, compute_hist_deltas, parse_shutdown_check_output
from pitrac_boardd.ticket_journal import TicketJournal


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
        self.boot_partition = 0  # 0=A (0x002000), 1=B (0x0FC000)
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
        self.upd_abort_calls = 0
        self.force_upd_begin_error: int | None = None

        self.session = 0x5EED0001
        self.next_ticket = 0
        self.tickets: dict[tuple[int, int], dict] = {}
        self.executed_commands: list[str] = []
        self.cli_overrides: dict[str, str] = {"strobe live on confirm": "LIVE: ARMED. Gate 0; the staircase starts from level 0.\n", "strobe live off": "live OFF: gate 0, engine stopped, GPIO25 low. Watchdog now off.\n", "strobe live": "live     : OFF -- last ended: cli\n"}
        self.shot_report_payload: bytes | None = None
        self.shot_mic_payload: bytes | None = None
        self.mic_tap_seq: int = 0
        self.last_tap_ms: int = 0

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
            run_start = 0x002000 if self.boot_partition == 0 else 0x0FC000
            other_start = 0x0FC000 if self.boot_partition == 0 else 0x002000
            self._reply(
                f.type,
                f.seq,
                struct.pack(
                    "<BI20sBbBIIIII",
                    0,
                    self.version,
                    stamp,
                    self.boot_partition,
                    0,
                    flags,
                    run_start,
                    0x0FA000,
                    other_start,
                    0x0FA000,
                    288 * 1024,
                ),
            )
        elif f.type == pl.STATUS:
            base = struct.pack("<BBBHBII", 0, self.power_state, self.fault, self.mv, 0x07, 10000, 5000)
            if self.version >= ((1 << 16) | 72):
                base += struct.pack("<II", self.mic_tap_seq, self.last_tap_ms)
            self._reply(f.type, f.seq, base)
        elif f.type == pl.HIST:
            self._reply(f.type, f.seq, struct.pack("<B16I", 0, *self.hist))
        elif f.type == pl.SHOT_MIC:
            if self.version < ((1 << 16) | 72):
                self._reply(f.type, f.seq, struct.pack("<B", pl.E_LINK_UNKNOWN))
                return
            if self.shot_mic_payload is not None:
                self._reply(f.type, f.seq, self.shot_mic_payload)
            else:
                self._reply(f.type, f.seq, struct.pack(pl.SHOT_MIC_FMT, 0, 0, 0, 0, 0, 0, 0, 0, 0))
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
            if self.force_upd_begin_error is not None:
                err_code = self.force_upd_begin_error
                self.force_upd_begin_error = None
                self._reply(f.type, f.seq, struct.pack("<BI", err_code, 0))
                return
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
            self.upd_abort_calls += 1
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
                default = {"shot disarm": "shot IDLE.\n", "beam off": "beam off\n"}.get(line, f"OK: {line}\n")
                out_str = self.cli_overrides.get(line, default)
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
        else:
            # Real firmware immediately replies E_LINK_UNKNOWN (0xFE) for unsupported opcodes (e.g., 0x07..0x0A on pre-1.74).
            self._reply(f.type, f.seq, struct.pack("<B", pl.E_LINK_UNKNOWN))


class SingleShotPort(FakeBoardPort):
    """Model manual LIVE separately from the shot sequencer, including a refused OFF."""

    def __init__(self):
        super().__init__(proto=5, version=(1 << 16) | 73)
        self.live = self.armed = False
        self.live_status = (
            "live     : *** ARMED *** for 12 s; idle exit in 288 s\n"
            "watchdog : off: not armed with a Pi powered (a reset would cut its power)\n"
            "staircase: proven to level 437 (42.68 %); may raise to 462\n"
            "cap      : level 462 (45.12 %), from 'strobe cal': where the\n"
            "may fire : yes\ncal      : 9.00 A -> level 437 (42.68 %), confirmation mean 8.999 A, within 5 %.\n"
        )
        self.cli_overrides.update({
            "beam duty 15": "duty <- 15.00 %  (level 216 of 1440, on the pin)\n",
            "strobe": "strobe   : *** LIVE *** -- pulses fire WITH the gate setpoint\n"
                      "rail     : up (state RUNNING)   fault none   pi PRESENT\n"
                      "GPIO27   : SIO output, driven 0, pad 0  -> U5 pulse limiter armed\n"
                      "A7       : GPIO12 ready LED on SIO (on/off); slice 6 belongs to the gate DAC\n"
                      "gate DAC : level 437 of 1024 (42.68 %)   hw compare 437   GPIO28 PWM\n"
                      "engine   : idle   PIO0 SM1 @ 1 MHz, offset 0, DMA ch 1   GPIO25 SIO, pad 0\n" + self.live_status,
            "adc 0 4096": "ch0 = 14  (0.0113 V at pin, n=4096)\n",
            "strobe pulse 20": "  pulse  1: 0.25 A plateau   peak 0.29 A\n",
            "strobe cal 9.0": "SOLVED: level 437 (42.68 %, TP3 nominal 5.29 V) for 9.00 A.\n"
                              "  confirmation mean 8.999 A (-0.0 %) over 3 pulses: every pulse within 5 % -- PASS\n"
                              "  Gate left at level 437. RAM only -- nothing is saved.\n"
                              "  Session cap: level 462 (45.12 %, TP3 nominal 5.60 V).\n",
            "shot arm live": "shot SETTLING (LIVE, 500 ms HPF_TRACK settle -> armed track, gate level 437, hand RH, mode lut).\n",
        })

    def _handle(self, f):
        if f.type == pl.CLI:
            cmd = f.payload[8:].decode("ascii")
            if cmd == "strobe live on confirm":
                self.live = True
            if cmd == "strobe live off" and self.cli_overrides[cmd].startswith("live OFF:"):
                self.live = False
                self.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli\n"
            if cmd == "strobe cal 9.0":
                self.cli_overrides["strobe live"] = self.live_status
            if cmd in ("shot arm live", "shot disarm"):
                self.armed = cmd == "shot arm live"
        super()._handle(f)


class TestSingleShotFailures(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.port = SingleShotPort()
        self.core = BoardDaemonCore(lambda: pl.Link(self.port, timeout=0.02, tries=2),
                                    pathlib.Path(tmp.name), beam_duty_pct=15)
        self.core.connect_and_reconcile()
        self.cam = PeerIdentity(101, 101, 201, PeerRole.CAM, conn_id=8)
        self.web = PeerIdentity(102, 102, 202, PeerRole.WEB, conn_id=9)
        self.addCleanup(self.core.on_client_disconnect, self.cam)
        self.addCleanup(self.core.on_client_disconnect, self.web)
        self.camera_lease = self.ok(self.cam, "acquire_lease", kind="SHOT_SESSION")["lease_id"]
        self.ok(self.cam, "set_cameras_ready", ready=True)
        self.ok(self.cam, "register_live_once", beam_duty_pct=15, require_ready_ball=False)
        token = self.ok(self.cam, "get_status")["live_once"]["request_id"]
        self.cal_lease = self.ok(self.web, "acquire_lease", kind="SUPERVISED_CAL", live_once_id=token)["lease_id"]

    def rpc(self, peer, op, **params):
        return self.core.handle_request(peer, {"op": op, "params": params})

    def ok(self, peer, op, **params):
        resp = self.rpc(peer, op, **params)
        self.assertTrue(resp["ok"], resp)
        return resp["data"]

    def cli(self, command):
        return self.ok(self.web, "run_supervised_cli", command=command)

    def solve(self):
        for cmd in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0",
                    "strobe pulse 20", "strobe cal 9.0"):
            self.cli(cmd)

    def approve(self):
        self.solve()
        self.ok(self.web, "handover_live_once", lease_id=self.cal_lease)
        token = self.ok(self.cam, "get_status")["live_once"]["request_id"]
        self.ok(self.web, "confirm_live_once", request_id=token, confirm_one_shot=True)

    def arm(self):
        self.approve()
        self.assertTrue(self.ok(self.cam, "verify_live_readiness")["attested"])
        self.ok(self.cam, "arm_shot", strobe_live=True, beam_duty_pct=15)
        self.assertTrue(self.port.live and self.port.armed)

    def assert_closed(self, *, reconcile=False):
        self.assertFalse(self.port.live)
        self.assertFalse(self.port.armed)
        self.assertEqual(self.core.leases.reconcile_required, reconcile)
        self.assertEqual(self.ok(self.cam, "get_status")["live_once"]["phase"], "ended")
        self.assertFalse(self.rpc(self.web, "run_supervised_cli", command="strobe live on confirm")["ok"])
        self.assertLessEqual(self.port.executed_commands.count("strobe live on confirm"), 1)

    def test_failed_live_off_never_reports_verified_shot_disarm(self):
        self.arm()
        self.port.cli_overrides["strobe live off"] = "REFUSED: strobe busy\n"
        for op in ("disarm_shot", "disarm_live_for_sleep", "disarm_shot"):
            resp = self.rpc(self.cam, op)
            self.assertFalse(resp["ok"])
            self.assertEqual(resp["error"], "DISARM_VERIFY_FAILED")
        self.assertTrue(self.core.leases.reconcile_required and self.port.live)
        self.assertFalse(self.port.armed)

    def test_latch_fsync_failure_before_arm_forces_stop(self):
        self.approve()
        self.assertTrue(self.ok(self.cam, "verify_live_readiness")["attested"])
        with patch("pitrac_boardd.daemon.atomic_write_json", side_effect=OSError(errno.EIO, "fsync")):
            self.assertFalse(self.rpc(self.cam, "arm_shot", strobe_live=True, beam_duty_pct=15)["ok"])
        self.assertNotIn("shot arm live", self.port.executed_commands)
        self.assert_closed(reconcile=True)

    def test_uart_loss_on_verification_forces_stop(self):
        self.approve()
        with patch.object(self.core._link, "cli", side_effect=pl.LinkError("UART error")):
            self.assertFalse(self.rpc(self.cam, "verify_live_readiness")["ok"])
        self.assert_closed(reconcile=True)

    def test_handover_journal_failure_cannot_prevent_stop(self):
        self.solve()
        with patch("pitrac_boardd.ticket_journal.atomic_write_json", side_effect=OSError(errno.ENOSPC, "full")):
            self.assertFalse(self.rpc(self.web, "handover_live_once", lease_id=self.cal_lease)["ok"])
        self.assert_closed(reconcile=True)

    def test_disk_full_still_sends_both_stops_but_never_verifies(self):
        self.arm()
        self.port.executed_commands.clear()
        with patch("pitrac_boardd.ticket_journal.atomic_write_json", side_effect=OSError(errno.ENOSPC, "full")):
            self.assertEqual(self.rpc(self.cam, "disarm_live_for_sleep")["error"], "DISARM_VERIFY_FAILED")
        self.assertEqual(self.port.executed_commands, ["strobe live off", "shot disarm"])
        self.assert_closed(reconcile=True)

    def test_reconnect_and_full_journal_cannot_block_timer_stops(self):
        self.arm()
        self.core.journal.record_issued_before_send(self.port.session, 9000, "interrupted", "shot")
        self.core._drop_link_locked()
        self.port.executed_commands.clear()
        with patch("pitrac_boardd.ticket_journal.atomic_write_json", side_effect=OSError(errno.ENOSPC, "full")):
            self.core._live_once.timer.function()
        self.assertEqual(self.port.executed_commands, ["strobe live off", "shot disarm"])
        self.assert_closed(reconcile=True)

    def test_journal_error_never_lets_an_activation_command_through(self):
        with patch("pitrac_boardd.ticket_journal.atomic_write_json", side_effect=OSError(errno.EIO, "fsync")):
            resp = self.rpc(self.web, "run_supervised_cli", command="strobe live on confirm")
        self.assertFalse(resp["ok"])
        self.assertNotIn("strobe live on confirm", self.port.executed_commands)
        self.assertNotIn("beam duty 15", self.port.executed_commands)
        self.assert_closed(reconcile=True)

    def test_warmup_power_state_retires_attestation(self):
        self.approve()
        self.port.power_state = 1
        self.assertFalse(self.ok(self.cam, "verify_live_readiness")["attested"])
        self.assert_closed()

    def test_shutdown_after_attestation_blocks_arm(self):
        self.approve()
        self.assertTrue(self.ok(self.cam, "verify_live_readiness")["attested"])
        self.port.power_state = 5
        self.assertEqual(self.rpc(self.cam, "arm_shot", strobe_live=True, beam_duty_pct=15)["error"], "BOARD_NOT_READY")
        self.assertNotIn("shot arm live", self.port.executed_commands)
        self.assert_closed()

    def test_mismatched_measurement_and_armed_watchdog_block_handover(self):
        self.solve()
        self.port.cli_overrides["strobe live"] = self.port.live_status.replace(
            "9.00 A ->", "2.00 A ->").replace("8.999 A", "0.500 A").replace(
            "off: not armed with a Pi powered", "ARMED by 'wdog on'")
        response = self.rpc(self.web, "handover_live_once", lease_id=self.cal_lease)
        self.assertEqual(response["error"], "HANDOVER_REFUSED")
        self.assert_closed()

    def test_live_status_evidence_is_unique_and_matches_verified_solve(self):
        self.solve()
        from pitrac_boardd.daemon import _matches_once_solve
        for old, new in (("9.00 A ->", "8.99 A ->"), ("8.999 A", "8.998 A"), ("8.999 A", "0.500 A"),
                         ("off: not armed with a Pi powered", "ARMED by 'wdog on'"),
                         ("may fire : yes", "may fire : yes\nmay fire : no"),
                         ("cap      : level 462", "cap : level 462\ncap : none yet")):
            with self.subTest(new=new):
                self.assertFalse(_matches_once_solve(self.core._live_once, self.port.live_status.replace(old, new)))

    def test_contradictory_hardware_readback_ends_approved_session(self):
        self.approve()
        self.port.cli_overrides["strobe"] += "live : OFF -- last ended: fault\nmay fire : no\n"
        self.assertFalse(self.ok(self.cam, "verify_live_readiness")["attested"])
        self.assert_closed()

    def test_hardware_lines_must_individually_support_live_state(self):
        self.solve()
        evidence = self.core._run_ticketed_cli_locked("strobe live", "fixture")
        original = self.port.cli_overrides["strobe"]
        for old, new in (("up (state RUNNING)", "DOWN (state SHUTTING_DOWN)"),
                         ("fault none", "fault STROBE_CLAMP"), ("pi PRESENT", "pi absent"),
                         ("on SIO", "*** NOT SIO ***"), ("engine   : idle", "engine   : BUSY"),
                         ("may fire : yes", "may fire : no"), ("*** ARMED ***", "OFF"),
                         ("pad 0  ->", "pad 1  ->")):
            with self.subTest(new=new):
                self.port.cli_overrides["strobe"] = original.replace(old, new)
                self.assertFalse(self.core._once_evidence_locked(self.core._live_once, evidence))

    def test_bad_duty_ack_prevents_calibration_retry(self):
        self.port.cli_overrides["beam duty 15"] = "duty <- 5.00 %  (level 72 of 1440, on the pin)\n"
        self.assertEqual(self.rpc(self.web, "run_supervised_cli", command="strobe live on confirm")["error"],
                         "BEAM_DUTY_MISMATCH")
        self.assert_closed()

    def test_unclean_pulse_ends_calibration(self):
        self.cli("strobe live on confirm")
        self.cli("strobe gate 0")
        self.port.cli_overrides["strobe pulse 20"] = "NOT CLEAN: shape\n"
        self.assertEqual(self.rpc(self.web, "run_supervised_cli", command="strobe pulse 20")["error"], "BOARD_REFUSED")
        self.assert_closed()

    def test_unverified_arm_ends_calibration(self):
        self.port.cli_overrides["strobe live on confirm"] = "unknown\n"
        self.assertEqual(self.rpc(self.web, "run_supervised_cli", command="strobe live on confirm")["error"],
                         "ARM_UNVERIFIED")
        self.assert_closed()

    def test_calibration_guard_is_terminal_without_client_cleanup(self):
        self.cli("strobe live on confirm")
        for level in range(0, 30, 3):
            self.cli(f"strobe gate {level}")
            self.cli("strobe pulse 20")
        self.cli("strobe gate 30")
        self.port.cli_overrides["strobe pulse 20"] = "0.080 A plateau\n"
        resp = self.rpc(self.web, "run_supervised_cli", command="strobe pulse 20")
        self.assertEqual(resp["error"], "OPEN_LOAD_STOP")
        self.assert_closed()

    def test_second_live_arm_is_terminal(self):
        self.cli("strobe live on confirm")
        self.assertEqual(self.rpc(self.web, "run_supervised_cli", command="strobe live on confirm")["error"], "ARM_BLOCKED")
        self.assert_closed()

    def test_calibration_disallows_camera_trigger(self):
        self.assertEqual(self.rpc(self.web, "run_supervised_cli", command="cam trig 2000 5000")["error"], "FORBIDDEN_COMMAND")
        self.assertNotIn("cam trig 2000 5000", self.port.executed_commands)
        self.assert_closed()

    def test_web_disconnect_returns_only_spent_camera_lease(self):
        self.cli("strobe live on confirm")
        self.core.on_client_disconnect(self.web)
        self.assert_closed()
        self.assertTrue(self.ok(self.cam, "disarm_live_for_sleep")["verified"])
        self.assertFalse(self.rpc(self.cam, "arm_shot", strobe_live=True, beam_duty_pct=15)["ok"])
        self.ok(self.cam, "release_lease", lease_id=self.camera_lease)

    def test_camera_heartbeat_does_not_wait_on_calibration_uart(self):
        started = threading.Event()
        release = threading.Event()
        for cmd in ("strobe live on confirm", "strobe gate 0", "strobe pulse 20"):
            self.cli(cmd)
        original = self.port._handle
        def blocked_calibration(frame):
            if frame.type == pl.CLI and frame.payload[8:] == b"strobe cal 9.0":
                started.set()
                release.wait(3)
            original(frame)
        self.port._handle = blocked_calibration
        results = []
        t = threading.Thread(target=lambda: results.append(self.rpc(self.web, "run_supervised_cli", command="strobe cal 9.0")))
        t.start()
        try:
            self.assertTrue(started.wait(1))
            status = self.ok(self.cam, "get_status", fresh=True)
            self.assertTrue(t.is_alive(), "camera heartbeat blocked behind UART")
            self.assertTrue(status["stale"])
            self.assertFalse(status["gates"]["can_arm_live"])
            self.assertEqual(status["live_once"]["phase"], "calibrating")
        finally:
            release.set()
            t.join(1)
        self.assertTrue(results[0]["ok"], results)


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

    def test_idle_readbacks_never_take_over_or_disarm(self) -> None:
        board = FakeBoardPort(proto=5, version=(1 << 16) | 73)
        board.cli_overrides.update({
            "shot cfg": "shot cfg : hand=RH mode=lut xref=45.00 mm hpf=track clip=hybrid mic=off path=40.79 mm\n",
            "beam": "beam     : off\nfreq     : 104166 Hz\nduty     : 2.00 %  (level 29)\n",
        })
        core = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), self.state_dir / "idle",
                               stop_lm_fn=self._stop_lm)
        core.connect_and_reconcile()
        for key, command in (("shot_cfg", "shot cfg"), ("beam", "beam")):
            req = {"op": "read_idle_diagnostic", "params": {"diagnostic": key}}
            result = core.handle_request(self.web, req)
            self.assertTrue(result["ok"], result)
            self.assertEqual(result["data"]["output"], board.cli_overrides[command])
            self.assertIsNone(core.leases.exclusive_lease)
            core.on_client_disconnect(self.web)
        self.assertEqual(board.executed_commands, ["shot cfg", "beam"])
        self.assertFalse(self.lm_stopped)
        self.assertEqual(core.journal.unresolved_records(), [])
        self.assertIsNone(core.handle_request(self.web, {"op": "get_status"})["data"]["live_applied_beam_duty_pct"])

        for kind, peer in (("SHOT_SESSION", self.cam), ("SUPERVISED_CAL", self.web), ("OTA_UPDATE", self.web)):
            lease = core.handle_request(peer, {"op": "acquire_lease", "params": {"kind": kind}})
            self.assertTrue(lease["ok"], lease)
            self.lm_stopped = False  # Acquiring OTA itself invokes the stop hook.
            before = list(board.executed_commands)
            for key in ("shot_cfg", "beam"):
                busy = core.handle_request(self.web, {"op": "read_idle_diagnostic", "params": {"diagnostic": key}})
                self.assertEqual(busy["error"], "LEASE_BUSY")
            self.assertEqual(board.executed_commands, before)
            self.assertFalse(self.lm_stopped)
            self.assertEqual(core.leases.exclusive_lease.lease_id, lease["data"]["lease_id"])
            released = core.handle_request(peer, {"op": "release_lease", "params": {"lease_id": lease["data"]["lease_id"]}})
            self.assertTrue(released["ok"], released)

    def test_idle_readbacks_reject_bad_input_and_uncertain_evidence(self) -> None:
        def read(peer, name, **extra):
            return self.core.handle_request(peer, {"op": "read_idle_diagnostic",
                                                  "params": {"diagnostic": name, **extra}})

        self.assertEqual(read(self.unknown, "beam")["error"], "PERMISSION_DENIED")
        self.assertEqual(read(self.cam, "beam")["error"], "PERMISSION_DENIED")
        self.assertEqual(read(self.web, "shot_cfg")["error"], "CAPABILITY_UNAVAILABLE")
        for key in ("shot cfg hand lh", "beam off", "cam_trig_dry", "adc0", ["beam"]):
            self.assertEqual(read(self.web, key)["error"], "INVALID_DIAGNOSTIC")
        self.assertEqual(read(self.web, "beam", command="beam on")["error"], "INVALID_DIAGNOSTIC")
        self.board.fault = 9
        self.assertEqual(read(self.web, "beam")["error"], "BOARD_NOT_READY")
        self.board.fault = 0
        self.assertEqual(self.board.executed_commands, [])
        for output in ("REFUSED: busy\n", "", "beam     : off\n"):
            self.board.cli_overrides["beam"] = output
            self.assertEqual(read(self.web, "beam")["error"], "READBACK_FAILED")
        self.core.leases.flag_reconcile_required("test unresolved state")
        self.assertEqual(read(self.web, "beam")["error"], "RECONCILE_REQUIRED")
        self.assertEqual(self.board.executed_commands, ["beam"] * 3)

    def test_supervised_optical_pilot_checks_idle_and_reads_back_without_saving(self) -> None:
        board = FakeBoardPort(proto=5, version=(1 << 16) | 73)
        core = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), self.state_dir / "pilot")
        core.connect_and_reconcile()
        args = {"path_hundredths_mm": 4079, "confirm_optical_pilot": True}
        req = {"op": "configure_optical_pilot", "params": args}
        self.assertEqual(core.handle_request(self.web, req)["error"], "LEASE_REQUIRED")
        self.assertEqual(core.handle_request(self.cam, req)["error"], "PERMISSION_DENIED")
        lease = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
        self.assertTrue(lease["ok"], lease)
        board.executed_commands.clear()
        for invalid in ({"path_hundredths_mm": True}, {"path_hundredths_mm": 0}, {"path_hundredths_mm": 100001},
                        {"command": "cfg save"}, {"confirm_optical_pilot": 1}):
            self.assertEqual(core.handle_request(self.web, dict(req, params={**args, **invalid}))["error"], "INVALID_PARAMS")
        self.assertFalse(board.executed_commands)
        board.cli_overrides.update({
            "shot": "shot state : IDLE (dry)\n",
            "beam": "beam     : off\nfreq     : 104166 Hz\n",
            "shot cfg clip hybrid": "shot cfg updated (runtime-only; not persisted in flash).\n",
            "shot mic log": "shot mic updated (runtime-only): log  thresh=120/3x/1500us\n",
            "detect path 40.79": "beam path <- 40.79 mm\n",
            "shot cfg": "shot cfg : hand=RH mode=lut hpf=track clip=hybrid clip_max=100% mic=log path=40.79 mm\n",
        })
        for command, bad in (("strobe live", "live : *** ARMED ***"), ("shot", "shot state : ARMED (dry)"),
                             ("beam", "beam : ON"), ("shot mic log", "REFUSED: busy"),
                             ("shot cfg", "shot cfg : clip=hybrid mic=log path=0.00 mm"),
                             ("shot cfg", "shot cfg : clip=hybrid mic=off path=40.79 mm")):
            previous = board.cli_overrides[command]
            board.cli_overrides[command] = bad
            board.executed_commands.clear()
            self.assertEqual(core.handle_request(self.web, req)["error"], "PILOT_UNVERIFIED")
            self.assertEqual(board.executed_commands[-1], command)
            board.cli_overrides[command] = previous
        board.executed_commands.clear()
        result = core.handle_request(self.web, req)
        self.assertTrue(result["ok"], result)
        self.assertIn("mic=log", result["data"]["output"])
        self.assertIn("path=40.79 mm", result["data"]["output"])
        self.assertEqual(board.executed_commands, ["strobe live", "shot", "beam", "shot cfg clip hybrid",
                                                   "shot mic log", "detect path 40.79", "shot cfg"])

    def test_optical_pilot_rejects_stale_gaps_and_wrong_field_ack(self) -> None:
        board = FakeBoardPort(proto=5, version=(1 << 16) | 74)
        core = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), self.state_dir / "pilot_ack")
        core.connect_and_reconcile()
        lease = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
        self.assertTrue(lease["ok"], lease)
        board.cli_overrides.update({
            "shot": "shot state : IDLE (dry)\n",
            "beam": "beam     : off\n",
            "shot pat gaps default": "gaps(4)  : 64.0 72.0 108.0 68.0 mm\n",
            # Firmware 1.74 cli.c: only runtime fields (e.g. clip) give this ack, NOT mode.
            "shot cfg mode lut": "shot cfg updated (runtime-only; not persisted in flash).\n",
        })
        for extra, stop_at in (({"gaps_preset": "default"}, "shot pat gaps default"), ({}, "shot cfg mode lut")):
            board.executed_commands.clear()
            params = {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "lut", **extra}
            res = core.handle_request(self.web, {"op": "configure_optical_pilot", "params": params})
            self.assertEqual(res["error"], "PILOT_UNVERIFIED")
            self.assertEqual(board.executed_commands[-1], stop_at)
        for preset, gaps in (("alt_56", "56 98 65 79"), ("alt_53", "53 99 64 78")):
            command = f"shot pat gaps {gaps}"
            values = " ".join(f"{n}.0" for n in gaps.split())
            for bad in (f"gaps(5)  : {values} 60.0 mm", f"gaps(4)  : {values} 60.0 mm",
                        f"gaps(3)  : {values} mm", f"gaps(4)  : {values}"):
                with self.subTest(preset=preset, readback=bad):
                    board.cli_overrides[command] = bad + "\n"
                    params = {"confirm_optical_pilot": True, "gaps_preset": preset, "pattern_mode": "lut"}
                    res = core.handle_request(self.web, {"op": "configure_optical_pilot", "params": params})
                    self.assertEqual(res.get("error"), "PILOT_UNVERIFIED", res)
                    self.assertEqual(board.executed_commands[-1], command)

    def test_optical_pilot_short_preset_and_lut_restore(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            b174 = V174FakeBoardPort()
            b174.short_spacing_mm = 50.0  # pre-set uniform spacing to verify reset to 0
            core = BoardDaemonCore(lambda: pl.Link(b174, timeout=0.02, tries=2), pathlib.Path(td))
            core.connect_and_reconcile()
            lease = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertTrue(lease["ok"], lease)

            # Reject invalid gaps_preset / pattern_mode / short_* combinations without touching UART
            b174.executed_commands.clear()
            bad_params = [
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "gaps_preset": "bogus"},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "mixed"},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "short_width_us": 20},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "short_count": 5},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "lut", "short_width_us": 20},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "short", "short_width_us": 4},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "short", "short_width_us": 101},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "short", "short_width_us": True},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "short", "short_count": 1},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "short", "short_count": 11},
                {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "pattern_mode": "short", "short_count": True},
            ]
            for bp in bad_params:
                res_bad = core.handle_request(self.web, {"op": "configure_optical_pilot", "params": bp})
                self.assertEqual(res_bad["error"], "INVALID_PARAMS", bp)
            self.assertEqual(b174.executed_commands, [])

            # Apply new Board v4 Optical Pilot SHORT preset (5x20us, wide_halfball, 38.00mm)
            res_short = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {
                        "confirm_optical_pilot": True,
                        "path_hundredths_mm": 3800,
                        "gaps_preset": "wide_halfball",
                        "pattern_mode": "short",
                        "short_width_us": 20,
                        "short_count": 5,
                    },
                },
            )
            self.assertTrue(res_short["ok"], res_short)
            self.assertEqual(
                b174.executed_commands,
                [
                    "strobe live",
                    "shot",
                    "beam",
                    "shot pat gaps 64 72 108 68",
                    "shot pat short_count 5",
                    "shot pat short_w 20",
                    "shot pat short_spacing_mm 0",
                    "shot cfg mode short",
                    "shot cfg clip hybrid",
                    "shot mic log",
                    "detect path 38.00",
                    "shot cfg",
                ],
            )
            self.assertEqual(b174.gaps_mm, [64.0, 72.0, 108.0, 68.0])
            self.assertEqual(b174.pattern_mode, "short")
            self.assertEqual(b174.mic_mode, "log")
            self.assertEqual(b174.short_count, 5)
            self.assertEqual(b174.short_w, 20)
            self.assertEqual(b174.short_spacing_mm, 0.0)
            self.assertIn("mode=short", res_short["data"]["output"])
            self.assertIn("mic=log", res_short["data"]["output"])
            self.assertIn("path=38.00 mm", res_short["data"]["output"])

            # Daemon defaults also apply to direct IPC callers (38.00 mm, 5 x 20 us).
            b174.executed_commands.clear()
            res_def = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {
                        "confirm_optical_pilot": True,
                        "pattern_mode": "short",
                    },
                },
            )
            self.assertTrue(res_def["ok"], res_def)
            self.assertIn("detect path 38.00", b174.executed_commands)
            self.assertIn("shot pat short_count 5", b174.executed_commands)

            # Alternating 2a gap presets: alt_56 [56, 98, 65, 79] and alt_53 [53, 99, 64, 78]
            for preset_name, expected_cmd, expected_gaps in (
                ("alt_56", "shot pat gaps 56 98 65 79", [56.0, 98.0, 65.0, 79.0]),
                ("alt_53", "shot pat gaps 53 99 64 78", [53.0, 99.0, 64.0, 78.0]),
            ):
                b174.executed_commands.clear()
                res_alt = core.handle_request(
                    self.web,
                    {
                        "op": "configure_optical_pilot",
                        "params": {
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "gaps_preset": preset_name,
                            "pattern_mode": "short",
                            "short_width_us": 20,
                            "short_count": 5,
                        },
                    },
                )
                self.assertTrue(res_alt["ok"], (preset_name, res_alt))
                self.assertIn(expected_cmd, b174.executed_commands)
                self.assertEqual(b174.gaps_mm, expected_gaps)
                self.assertEqual(res_alt["data"]["gaps_preset"], preset_name)
            self.assertIn("shot pat short_w 20", b174.executed_commands)
            self.assertIn("shot pat short_spacing_mm 0", b174.executed_commands)

            # Firmware restores all nine gaps, not just the first four used by five flashes.
            b174.executed_commands.clear()
            res_lut = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {
                        "confirm_optical_pilot": True,
                        "path_hundredths_mm": 3800,
                        "gaps_preset": "default",
                        "pattern_mode": "lut",
                    },
                },
            )
            self.assertTrue(res_lut["ok"], res_lut)
            self.assertEqual(
                b174.executed_commands,
                [
                    "strobe live",
                    "shot",
                    "beam",
                    "shot pat gaps default",
                    "shot cfg mode lut",
                    "shot cfg clip hybrid",
                    "shot mic log",
                    "detect path 38.00",
                    "shot cfg",
                ],
            )
            self.assertEqual(b174.gaps_mm, [54.0, 60.0, 96.0, 58.0, 82.0, 64.0, 90.0, 56.0, 76.0])
            self.assertEqual(b174.pattern_mode, "lut")
            self.assertEqual(b174.mic_mode, "log")
            self.assertIn("mode=lut", res_lut["data"]["output"])
            self.assertIn("mic=log", res_lut["data"]["output"])

            # Verify 2a OPTICAL_ONLY with mic=log keeps triggering strictly optical-only
            # (beam turns ON during DRY arm_shot with enable_beam_for_dry=True, mic_only_beam_off is False)
            # and explicit operator "shot mic off" over CLI still works unchanged.
            self.assertTrue(
                core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": lease["data"]["lease_id"]}})["ok"]
            )
            self.assertTrue(
                core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"]
            )
            shot_lease = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertTrue(shot_lease["ok"], shot_lease)
            arm_res = core.handle_request(
                self.cam,
                {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}},
            )
            self.assertTrue(arm_res["ok"], arm_res)
            self.assertFalse(arm_res["data"]["mic_only_beam_off"])
            self.assertTrue(b174.beam_on)
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot", "params": {}})["ok"])
            self.assertTrue(
                core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": shot_lease["data"]["lease_id"]}})["ok"]
            )

            # Explicit direct CLI "shot mic off" remains intact.
            off_chunks = []
            direct_off = pl.Link(b174, timeout=0.02, tries=2).cli("shot mic off", out=off_chunks.append)
            self.assertEqual(direct_off.outcome, "done")
            self.assertEqual(direct_off.status, 0)
            self.assertIn("shot mic updated (runtime-only): off", "".join(off_chunks))
            self.assertEqual(b174.mic_mode, "off")

            lease = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertTrue(lease["ok"], lease)

            # Mismatched mode in shot cfg readback must fail closed with PILOT_UNVERIFIED
            orig_sync = b174._sync_dynamic_cli_overrides

            def stale_lut_sync() -> None:
                orig_sync()
                b174.cli_overrides["shot cfg"] = (
                    "shot cfg : hand=RH mode=lut xref=45.00 mm hpf=track clip=hybrid mic=log path=38.00 mm\n"
                )

            b174._sync_dynamic_cli_overrides = stale_lut_sync  # type: ignore[method-assign]
            res_mismatch = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {
                        "confirm_optical_pilot": True,
                        "path_hundredths_mm": 3800,
                        "pattern_mode": "short",
                    },
                },
            )
            self.assertEqual(res_mismatch["error"], "PILOT_UNVERIFIED")
            self.assertEqual(b174.executed_commands[-1], "shot cfg")

    def test_optical_pilot_piv_period_us_and_roi_period_helper(self) -> None:
        # Recommended FW 1.82 PIV period helper mapping exact Mira220 row-clock timing
        self.assertEqual(daemon_mod.recommended_piv_period_us_for_roi_height(1400), 11500)
        self.assertEqual(daemon_mod.recommended_piv_period_us_for_roi_height(1000), 8350)
        self.assertEqual(daemon_mod.recommended_piv_period_us_for_roi_height(900), 7550)
        self.assertEqual(daemon_mod.recommended_piv_period_us_for_roi_height(64), 4500)
        for bad_h in (63, 902, 1404, 0, -900, True, 900.0):
            with self.assertRaises(ValueError):
                daemon_mod.recommended_piv_period_us_for_roi_height(bad_h)  # type: ignore[arg-type]

        with tempfile.TemporaryDirectory() as td:
            b182 = V174FakeBoardPort(version=(1 << 16) | 82, cap_flags=0x7F)
            core = BoardDaemonCore(lambda: pl.Link(b182, timeout=0.02, tries=2), pathlib.Path(td))
            core.connect_and_reconcile()
            lease = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertTrue(lease["ok"], lease)

            # Reject invalid piv_period_us values without touching UART
            b182.executed_commands.clear()
            for bad_period in (None, 4499, 25001, 0, -7550, 7550.0, True, False, "7550"):
                res_bad = core.handle_request(
                    self.web,
                    {
                        "op": "configure_optical_pilot",
                        "params": {
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "piv_period_us": bad_period,
                        },
                    },
                )
                self.assertEqual(res_bad["error"], "INVALID_PARAMS", bad_period)
            self.assertEqual(b182.executed_commands, [])

            # Even full-height auto must undo a stale runtime-only override.
            b182.piv_period_us = 7550
            res_omit = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {"confirm_optical_pilot": True, "path_hundredths_mm": 3800},
                },
            )
            self.assertTrue(res_omit["ok"], res_omit)
            self.assertEqual(res_omit["data"]["piv_period_us"], 11500)
            self.assertIn("shot pat piv", b182.executed_commands)
            self.assertEqual(b182.piv_period_us, 11500)

            # Valid piv_period_us values (7550, 8350, 4500, 25000) send command + readback verify
            for period in (7550, 8350, 4500, 25000):
                b182.executed_commands.clear()
                res_ok = core.handle_request(
                    self.web,
                    {
                        "op": "configure_optical_pilot",
                        "params": {
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "piv_period_us": period,
                        },
                    },
                )
                self.assertTrue(res_ok["ok"], (period, res_ok))
                self.assertEqual(b182.piv_period_us, period)
                self.assertEqual(res_ok["data"]["piv_period_us"], period)
                self.assertIn(f"shot pat piv_period_us {period}", b182.executed_commands)
                self.assertIn("shot pat piv", b182.executed_commands)
                self.assertLess(
                    b182.executed_commands.index(f"shot pat piv_period_us {period}"),
                    b182.executed_commands.index("shot pat piv"),
                )

            # Fail closed if firmware rejects shot pat piv_period_us (e.g. older firmware)
            orig_sync = b182._sync_dynamic_cli_overrides
            def reject_piv_param() -> None:
                orig_sync()
                b182.cli_overrides["shot pat piv_period_us 7550"] = (
                    "ERR: unknown param 'piv_period_us'. Nothing was changed.\n"
                )
            b182._sync_dynamic_cli_overrides = reject_piv_param  # type: ignore[method-assign]
            b182.executed_commands.clear()
            res_rej = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {
                        "confirm_optical_pilot": True,
                        "path_hundredths_mm": 3800,
                        "piv_period_us": 7550,
                    },
                },
            )
            self.assertEqual(res_rej["error"], "PILOT_UNVERIFIED")
            self.assertEqual(b182.executed_commands[-1], "shot pat piv_period_us 7550")

            # Fail closed if shot pat piv readback reports a different period
            def stale_piv_readback() -> None:
                orig_sync()
                b182.cli_overrides["shot pat piv"] = (
                    "piv      : on (gap=100 period=11500 bg=1 fov=340 max=12 w=10)\n"
                )
            b182._sync_dynamic_cli_overrides = stale_piv_readback  # type: ignore[method-assign]
            b182.executed_commands.clear()
            res_stale = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {
                        "confirm_optical_pilot": True,
                        "path_hundredths_mm": 3800,
                        "piv_period_us": 7550,
                    },
                },
            )
            self.assertEqual(res_stale["error"], "PILOT_UNVERIFIED")
            self.assertEqual(b182.executed_commands[-1], "shot pat piv")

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
        self.assertTrue(self.core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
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
        self.assertTrue(self.core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
        self.core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
        self.assertTrue(self.core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False}})["ok"])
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

    @patch("pitrac_boardd.daemon._camera_lock_held", new=nullcontext)  # protocol-only fake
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

        # Simulate clean reboot into 1.24 on partner partition B + TRIAL_BOUGHT_OK + clean LINK_HIST deltas
        self.board.version = (1 << 16) | 24
        self.board.boot_partition = 1
        self.board.upd_state = 0
        self.board.upd_result = 1  # installed
        self.board.upd_detail = 0  # trial bought ok
        self.board.upd_from = (1 << 16) | 23
        self.board.upd_to = (1 << 16) | 24
        self.board.hist[0] += 1  # boots +1
        self.board.hist[2] += 1  # shutdown request +1
        self.board.hist[3] += 1  # shutdown clean +1
        # Even the right running target/slot must not certify another transfer's note.
        self.board.upd_from = (1 << 16) | 22
        wrong_source = self.core.handle_request(self.web, {"op": "ota_reconcile"})["data"]
        self.assertEqual(wrong_source["classification"]["outcome"], "INTENT_MISMATCH")
        self.assertFalse(wrong_source["intent_verification"]["matched"])
        self.board.upd_from = (1 << 16) | 23
        rec = self.core.handle_request(self.web, {"op": "ota_reconcile"})
        self.assertTrue(rec["ok"])
        self.assertEqual(rec["data"]["classification"]["outcome"], "TRIAL_BOUGHT_OK")
        self.assertTrue(rec["data"]["hist_deltas"]["clean_board_shutdown_verified"])
        self.assertTrue(rec["data"]["intent_verification"]["matched"])
        self.assertEqual(rec["data"]["intent_state"], "RECONCILED")

        # A settled receipt is historical: subsequent reads must still check the running image.
        state_path = self.state_dir / "ota_intent.json"
        settled_bytes = state_path.read_bytes()
        with patch.object(self.core.ota, "_save_intent", side_effect=AssertionError("rewrote settled receipt")):
            repeat = self.core.handle_request(self.web, {"op": "ota_reconcile"})["data"]
            self.assertTrue(repeat["intent_verification"]["matched"])
            self.board.boot_partition = 0
            self.board.version = (1 << 16) | 23
            self.board.hist[0] += 1
            after_slot_change = self.core.handle_request(self.web, {"op": "ota_reconcile"})["data"]
            self.assertEqual(after_slot_change["classification"]["outcome"], "INTENT_MISMATCH")
            self.assertEqual(after_slot_change["classification"]["raw_upd_outcome"], "TRIAL_BOUGHT_OK")
            self.assertFalse(after_slot_change["intent_verification"]["matched"])
            self.assertEqual(after_slot_change["intent_state"], "RECONCILED")
        self.assertEqual(state_path.read_bytes(), settled_bytes)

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
                {"t_rise_us": 789, "width_us": 10, "peak_ma": 0, "unwatched": False, "frame_index": 0},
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

            # Optional enable_beam_for_dry sets 25 % operating duty, turns beam on before
            # `shot arm`, and turns beam off on disarm
            board5.executed_commands.clear()
            board5.cli_overrides["beam duty 25"] = "duty <- 25.00 %  (level 360 of 1440, on the pin)\n"
            board5.cli_overrides["beam on"] = "beam ON at 104166 Hz, 25.00 % duty\n"
            board5.cli_overrides["beam off"] = "beam off\n"
            arm_b = core5.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}}
            )
            self.assertTrue(arm_b["ok"])
            self.assertEqual(board5.executed_commands[:3], ["beam duty 25", "beam on", "shot arm"])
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
            self.assertEqual(
                d["pulses"][0],
                {"t_rise_us": 0, "width_us": 9, "peak_ma": 9015, "unwatched": False, "frame_index": 0},
            )
            self.assertEqual(
                d["pulses"][2],
                {"t_rise_us": 35000, "width_us": 9, "peak_ma": 0xFFFF, "unwatched": True, "frame_index": 0},
            )

            # Disarm, take SUPERVISED_CAL, run `strobe live off` -> invalidates live attestation!
            self.assertTrue(core63.handle_request(self.cam, {"op": "disarm_shot"})["ok"])
            board63.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli\n"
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

    def test_w2_1_connection_scoped_leases_and_supervised_cal_disconnect_disarm(self) -> None:
        board63 = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
        with tempfile.TemporaryDirectory() as td:
            core = BoardDaemonCore(
                link_factory=lambda: pl.Link(board63, timeout=0.02, tries=2),
                state_dir=pathlib.Path(td),
                clock_ms=lambda: self.now_ms,
                stop_lm_fn=self._stop_lm,
            )
            core.connect_and_reconcile()

            # Two distinct sockets from the EXACT SAME worker PID/UID!
            conn_a = PeerIdentity(uid=1002, gid=1002, pid=2002, role=PeerRole.WEB, conn_id=1)
            conn_b = PeerIdentity(uid=1002, gid=1002, pid=2002, role=PeerRole.WEB, conn_id=2)

            # Conn A acquires SUPERVISED_CAL
            la = core.handle_request(conn_a, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertTrue(la["ok"], la)
            lease_id = la["data"]["lease_id"]

            # Conn B (same PID!) CANNOT share the exclusive lease or run CLI or release Conn A's lease
            lb = core.handle_request(conn_b, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertFalse(lb["ok"])
            self.assertEqual(lb["error"], "LEASE_BUSY")
            cli_b = core.handle_request(conn_b, {"op": "run_supervised_cli", "params": {"command": "stat"}})
            self.assertFalse(cli_b["ok"])
            self.assertEqual(cli_b["error"], "LEASE_REQUIRED")
            rel_b = core.handle_request(conn_b, {"op": "release_lease", "params": {"lease_id": lease_id}})
            self.assertFalse(rel_b["ok"])
            self.assertEqual(rel_b["error"], "PERMISSION_DENIED")

            # Conn B polls get_status and disconnects -> Conn A's lease MUST survive!
            st_b = core.handle_request(conn_b, {"op": "get_status"})
            self.assertTrue(st_b["ok"])
            core.on_client_disconnect(conn_b)
            self.assertIsNotNone(core.leases.exclusive_lease)
            self.assertEqual(core.leases.exclusive_lease.lease_id, lease_id)

            # Conn A arms live strobe, then unexpectedly drops -> boardd runs verified safe disarm!
            board63.executed_commands.clear()
            board63.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli\n"
            r_on = core.handle_request(conn_a, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})
            self.assertTrue(r_on["ok"], r_on)
            def step(cmd):
                return core.handle_request(conn_a, {"op": "run_supervised_cli", "params": {"command":cmd}})
            self.assertFalse(step("strobe gate 30")["ok"])
            self.assertFalse(step("strobe cal 9.0")["ok"])
            self.assertTrue(step("strobe gate 0")["ok"])
            self.assertFalse(step("strobe gate 3")["ok"])
            board63.cli_overrides["strobe pulse 20"] = "no current pulse above floor"
            self.assertTrue(step("strobe pulse 20")["ok"])
            self.assertTrue(step("strobe gate 3")["ok"])
            for pct in range(6, 31, 3):
                self.assertTrue(step("strobe pulse 20")["ok"])
                self.assertTrue(step(f"strobe gate {pct}")["ok"])
            self.assertEqual(step("strobe pulse 20")["error"], "OPEN_LOAD_STOP")
            self.assertFalse(step("strobe pulse 20")["ok"])
            core.on_client_disconnect(conn_a)
            self.assertIsNone(core.leases.exclusive_lease)
            self.assertFalse(core.leases.reconcile_required)
            self.assertIn("strobe live off", board63.executed_commands)
            self.assertIn("shot disarm", board63.executed_commands)

            # Refused disarm on disconnect -> MUST latch reconcile_required!
            conn_c = PeerIdentity(uid=1002, gid=1002, pid=2002, role=PeerRole.WEB, conn_id=3)
            self.assertTrue(core.handle_request(conn_c, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"])
            board63.cli_overrides["strobe live off"] = "REFUSED: hardware stuck\n"
            core.on_client_disconnect(conn_c)
            self.assertTrue(core.leases.reconcile_required)
            self.assertEqual(board63.executed_commands[-1], "shot disarm")
            for cmd, status in (("", "live     : OFF"), ("live OFF: gate 0, engine stopped", "")):
                board63.cli_overrides.update({"strobe live off": cmd, "strobe live": status})
                self.assertFalse(core.handle_request(conn_c, {"op": "reconcile"})["ok"])
                self.assertTrue(core.leases.reconcile_required)
            board63.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli"
            self.assertTrue(core.handle_request(conn_c, {"op": "reconcile"})["ok"])

            # Fine +1%..+3% staircase steps are permitted after verified pulses, while
            # jumping > +3%, repeating/reversing, skipping 30%, or exceeding 42% remain refused!
            conn_d = PeerIdentity(uid=1002, gid=1002, pid=2003, role=PeerRole.WEB, conn_id=4)
            self.assertTrue(core.handle_request(conn_d, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"])
            board63.cli_overrides["strobe live off"] = "live OFF: gate 0, engine stopped\n"
            board63.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli\n"
            self.assertTrue(core.handle_request(conn_d, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})["ok"])
            def step_d(cmd: str) -> Dict[str, Any]:
                return core.handle_request(conn_d, {"op": "run_supervised_cli", "params": {"command": cmd}})
            board63.cli_overrides["strobe pulse 20"] = "  2.500 A plateau, peak 2.700 A\n"
            self.assertTrue(step_d("strobe gate 0")["ok"])
            for pct in (3, 6, 9, 12, 15, 18, 21, 24, 27, 29):
                self.assertTrue(step_d("strobe pulse 20")["ok"])
                self.assertTrue(step_d(f"strobe gate {pct}")["ok"])
            self.assertTrue(step_d("strobe pulse 20")["ok"])
            # Cannot skip over 30% (29 -> 31 or 29 -> 32)!
            self.assertEqual(step_d("strobe gate 31")["error"], "STAIRCASE_STOPPED")
            self.assertEqual(step_d("strobe gate 32")["error"], "STAIRCASE_STOPPED")
            # Must land on 30%, pulse with >= 0.1 A load proof, then +1% fine steps succeed!
            self.assertTrue(step_d("strobe gate 30")["ok"])
            self.assertEqual(step_d("strobe gate 31")["error"], "STAIRCASE_STOPPED")
            self.assertTrue(step_d("strobe pulse 20")["ok"])
            self.assertTrue(step_d("strobe gate 33")["ok"])
            self.assertTrue(step_d("strobe pulse 20")["ok"])
            self.assertEqual(step_d("strobe gate 37")["error"], "STAIRCASE_STOPPED")  # +4% refused
            self.assertEqual(step_d("strobe gate 33")["error"], "STAIRCASE_STOPPED")  # repeat refused
            self.assertEqual(step_d("strobe gate 32")["error"], "STAIRCASE_STOPPED")  # reverse refused
            self.assertTrue(step_d("strobe gate 34")["ok"])
            self.assertTrue(step_d("strobe pulse 20")["ok"])
            self.assertTrue(step_d("strobe gate 35")["ok"])
            self.assertTrue(step_d("strobe pulse 20")["ok"])
            self.assertTrue(step_d("strobe gate 36")["ok"])
            for pct in (39, 42):
                self.assertTrue(step_d("strobe pulse 20")["ok"])
                self.assertTrue(step_d(f"strobe gate {pct}")["ok"])
            self.assertTrue(step_d("strobe pulse 20")["ok"])
            self.assertEqual(step_d("strobe gate 43")["error"], "STAIRCASE_STOPPED")
            core.on_client_disconnect(conn_d)
            self.assertFalse(core.leases.reconcile_required)

    def test_w2_2_cli_pin_validation_diagnostics_and_ota_path_confinement(self) -> None:
        # Reject leading-zero, hex, signed, and shell-metacharacter CLI tokens
        for bad_cmd in (
            "gpio 027 1",
            "gpio 010 1",
            "gpio 0x1b 1",
            "gpio +27 1",
            "gpio -1 1",
            "gpio 00 1",
            "stat; forceoff",
            "reset   force confirm",
            "fault   clear   confirm",
        ):
            self.assertIsNotNone(validate_ipc_cli_command(bad_cmd), f"{bad_cmd!r} must be rejected")
        self.assertIsNone(validate_ipc_cli_command("gpio 0"))
        self.assertIsNone(validate_ipc_cli_command("gpio 12"))

        # Typed allowlisted diagnostics work; unknown diagnostic fails
        l_cal = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
        self.assertTrue(l_cal["ok"])
        ok_diag = self.core.handle_request(self.web, {"op": "run_diagnostic", "params": {"diagnostic": "adc0"}})
        self.assertTrue(ok_diag["ok"])
        self.assertIn("adc 0 4096", self.board.executed_commands)
        bad_diag = self.core.handle_request(self.web, {"op": "run_diagnostic", "params": {"diagnostic": "forceoff"}})
        self.assertFalse(bad_diag["ok"])
        self.assertEqual(bad_diag["error"], "INVALID_DIAGNOSTIC")
        self.core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": l_cal["data"]["lease_id"]}})

        # OTA path confinement: outside directory, .. traversal, directory, and >512 KiB rejected
        with tempfile.TemporaryDirectory() as outside_td:
            outside_file = pathlib.Path(outside_td) / "evil.bin"
            img = build_fake_tbyb_image(1, 24)
            outside_file.write_bytes(img)
            sha = hashlib.sha256(img).hexdigest()

            r_out = self.core.handle_request(
                self.web,
                {"op": "ota_preflight", "params": {"image_path": str(outside_file), "expected_sha256": sha}},
            )
            self.assertFalse(r_out["ok"])
            self.assertEqual(r_out["error"], "PATH_OUTSIDE_STAGING")

            traversal = str(self.state_dir / ".." / outside_file.name)
            r_trav = self.core.handle_request(
                self.web,
                {"op": "ota_preflight", "params": {"image_path": traversal, "expected_sha256": sha}},
            )
            self.assertFalse(r_trav["ok"])
            self.assertEqual(r_trav["error"], "PATH_OUTSIDE_STAGING")

            # Directory rejected
            sub_dir = self.state_dir / "not_a_file"
            sub_dir.mkdir()
            r_dir = self.core.handle_request(
                self.web,
                {"op": "ota_preflight", "params": {"image_path": str(sub_dir), "expected_sha256": sha}},
            )
            self.assertFalse(r_dir["ok"])

            # >512 KiB up to 1,016 KiB accepted by size cap; >1,016 KiB rejected before reading into RAM
            mid = self.state_dir / "mid_600k.bin"
            mid_img = build_fake_tbyb_image(1, 84) + (b"\x00" * (600 * 1024))
            mid.write_bytes(mid_img)
            mid_sha = hashlib.sha256(mid_img).hexdigest()
            r_mid = self.core.handle_request(
                self.web,
                {"op": "ota_preflight", "params": {"image_path": str(mid), "expected_sha256": mid_sha}},
            )
            # Capacity on 1.23 mock is smaller than 600 KiB, so size read succeeds and hits IMAGE_TOO_LARGE (not INVALID_SIZE)
            self.assertNotEqual(r_mid.get("error"), "INVALID_SIZE", r_mid)

            exact_cap = self.state_dir / "exact_1016k.bin"
            exact_cap.write_bytes(b"\x00" * (1016 * 1024))
            r_exact = self.core.handle_request(
                self.web,
                {"op": "ota_preflight", "params": {"image_path": str(exact_cap), "expected_sha256": sha}},
            )
            # Exact 1,016 KiB passes size cap and fails on manifest SHA mismatch (not INVALID_SIZE)
            self.assertEqual(r_exact.get("error"), "MANIFEST_MISMATCH")

            big = self.state_dir / "too_large.bin"
            big.write_bytes(b"\x00" * (1016 * 1024 + 1))
            r_big = self.core.handle_request(
                self.web,
                {"op": "ota_preflight", "params": {"image_path": str(big), "expected_sha256": sha}},
            )
            self.assertFalse(r_big["ok"])
            self.assertEqual(r_big["error"], "INVALID_SIZE")

    def test_w2_3_gates_reconnect_probe_authoritative_disarm_corrupt_state_and_journal_prune(self) -> None:
        # 1) Reconnect probe: starts unreachable (proto=0), recovers on next request without permanent proto=0!
        board63 = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
        board63.fail_io = True
        clock = {"ms": 1000}
        with tempfile.TemporaryDirectory() as td:
            core = BoardDaemonCore(
                link_factory=lambda: pl.Link(board63, timeout=0.02, tries=2),
                state_dir=pathlib.Path(td),
                clock_ms=lambda: clock["ms"],
                live_attestation_ttl_ms=5000,
                stop_lm_fn=self._stop_lm,
            )
            with self.assertRaises(Exception):
                core.connect_and_reconcile()
            self.assertEqual(core._capabilities.protocol, 0)

            board63.fail_io = False
            st = core.handle_request(self.web, {"op": "get_status"})
            self.assertTrue(st["ok"])
            self.assertTrue(st["data"]["reachable"])
            self.assertEqual(st["data"]["capabilities"]["protocol"], 5)
            self.assertEqual(st["data"]["capabilities"]["fw_version_str"], "1.63")

            # 2) Authoritative disarm: reconcile ALWAYS sends `shot disarm` even when shot_armed==False
            board63.executed_commands.clear()
            self.assertFalse(core.leases.shot_armed)
            rec = core.handle_request(self.web, {"op": "reconcile"})
            self.assertTrue(rec["ok"])
            self.assertIn("shot disarm", board63.executed_commands)

            # And refuses reconcile when `shot disarm` prints REFUSED
            board63.cli_overrides["shot disarm"] = "REFUSED: busy\n"
            rec_ref = core.handle_request(self.web, {"op": "reconcile"})
            self.assertFalse(rec_ref["ok"])
            self.assertEqual(rec_ref["error"], "RECONCILE_FAILED")
            board63.cli_overrides.pop("shot disarm", None)
            self.assertTrue(core.handle_request(self.web, {"op": "reconcile"})["ok"])

            # 3) arm_shot enforces cameras_ready, clears cameras_ready on owner disconnect,
            #    enforces TTL-bounded live attestation, and invalidates on any live-mutating CLI!
            cam1 = PeerIdentity(uid=1001, gid=1001, pid=2001, role=PeerRole.CAM, conn_id=10)
            self.assertTrue(core.handle_request(cam1, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])
            r_nocam = core.handle_request(cam1, {"op": "arm_shot", "params": {"strobe_live": False}})
            self.assertFalse(r_nocam["ok"])
            self.assertEqual(r_nocam["error"], "CAMERAS_NOT_READY")

            self.assertTrue(core.handle_request(cam1, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            other = PeerIdentity(uid=cam1.uid, gid=cam1.gid, pid=cam1.pid, role=cam1.role, conn_id=111)
            self.assertFalse(core.handle_request(other, {"op":"set_cameras_ready", "params":{"ready":False}})["ok"])
            self.assertFalse(core.handle_request(cam1, {"op":"arm_shot", "params":{"strobe_live":"false"}})["ok"])
            core.on_client_disconnect(cam1)
            self.assertFalse(core._cameras_ready)

            # Live attestation TTL expiry and invalidation on mutating CLI (e.g. strobe gate)
            board63.cli_overrides["strobe live"] = (
                "live     : *** ARMED *** for 5 s\n"
                "staircase: proven to level 436 (42.58 %)\n"
                "cap      : level 467 (45.61 %)\n"
                "may fire : yes\n"
            )
            cam2 = PeerIdentity(uid=1001, gid=1001, pid=2001, role=PeerRole.CAM, conn_id=11)
            self.assertTrue(core.handle_request(cam2, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(cam2, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])
            self.assertTrue(core.handle_request(self.web, {"op": "verify_live_readiness"})["data"]["attested"])

            # Advance clock beyond 5000 ms TTL -> live arm MUST fail closed!
            clock["ms"] += 6000
            r_exp = core.handle_request(cam2, {"op": "arm_shot", "params": {"strobe_live": True}})
            self.assertFalse(r_exp["ok"])
            self.assertEqual(r_exp["error"], "LIVE_NOT_ATTESTED")

            # Re-attest, then run a live-mutating CLI command (`strobe gate 12`) -> invalidates attestation!
            self.assertTrue(core.handle_request(self.web, {"op": "verify_live_readiness"})["data"]["attested"])
            l_cal = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertTrue(l_cal["ok"])
            self.assertFalse(core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "strobe gate 12"}})["ok"])
            self.assertTrue(core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "beam off"}})["ok"])
            self.assertFalse(core._fresh_live_attestation_valid)
            core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": l_cal["data"]["lease_id"]}})

            # 4) OTA_UPDATE fails closed when stop_lm_fn is missing even with NO SHOT_SESSION lease!
            core_nostop = BoardDaemonCore(
                link_factory=lambda: pl.Link(board63, timeout=0.02, tries=2),
                state_dir=pathlib.Path(td) / "nostop",
                stop_lm_fn=None,
            )
            core_nostop.connect_and_reconcile()
            r_ota_fail = core_nostop.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
            self.assertFalse(r_ota_fail["ok"])
            self.assertEqual(r_ota_fail["error"], "CAMERA_RELEASE_FAILED")

            # Verify production camera-release helper with mocked systemctl runner
            import subprocess
            self.assertTrue(
                _stop_lm_and_verify_camera_release(
                    lock_path=str(pathlib.Path(td) / "nonexistent.lock"),
                    runner=lambda cmd, **kw: subprocess.CompletedProcess(
                        cmd, 0 if cmd[1] == "stop" else 3, stdout="" if cmd[1] == "stop" else "inactive\n", stderr=""
                    ),
                )
            )
            self.assertFalse(
                _stop_lm_and_verify_camera_release(
                    lock_path=str(pathlib.Path(td) / "nonexistent.lock"),
                    runner=lambda cmd, **kw: subprocess.CompletedProcess(cmd, 0, stdout="active\n", stderr=""),
                )
            )

        # 5) Corrupt state JSON files boot fail-closed (quarantined, reconcile latched) instead of crashing
        with tempfile.TemporaryDirectory() as corrupt_td:
            cdir = pathlib.Path(corrupt_td)
            (cdir / "ticket_journal.json").write_text("{corrupt json", encoding="utf-8")
            (cdir / "ota_intent.json").write_text("not-json!!!", encoding="utf-8")
            core_c = BoardDaemonCore(
                link_factory=lambda: pl.Link(FakeBoardPort(), timeout=0.02, tries=2),
                state_dir=cdir,
            )
            self.assertTrue(core_c.journal.corrupt_on_load)
            self.assertTrue(core_c.ota.corrupt_on_load)
            self.assertTrue(core_c.leases.reconcile_required)
            restarted = BoardDaemonCore(link_factory=lambda: pl.Link(FakeBoardPort()), state_dir=cdir)
            self.assertEqual(restarted.ota.intent.state, "APPLY_UNCERTAIN")

        # 6) TicketJournal._records is pruned in RAM alongside disk
        with tempfile.TemporaryDirectory() as jtd:
            j = TicketJournal(pathlib.Path(jtd) / "journal.json", max_entries=5)
            for i in range(1, 20):
                j.record_issued_before_send(1, i, "test", "stat")
                j.mark_state(1, i, "COMPLETED")
            self.assertLessEqual(len(j._records), 5)

        # 7) Bounded IPC line reader rejects oversized frame and enforces timeout
        class _FakeSock:
            def __init__(self, chunks):
                self._chunks = list(chunks)
                self.timeouts = []

            def settimeout(self, t):
                self.timeouts.append(t)

            def recv(self, n):
                if not self._chunks:
                    return b""
                item = self._chunks.pop(0)
                if isinstance(item, Exception):
                    raise item
                return item[:n]

        line, err = _read_bounded_json_line(_FakeSock([b"x" * 200]), bytearray(), max_line_bytes=64)
        self.assertIsNone(line)
        self.assertEqual(err, "LINE_TOO_LARGE")

        import socket as _sock
        line2, err2 = _read_bounded_json_line(_FakeSock([b'{"op":', _sock.timeout("timed out")]), bytearray(), max_line_bytes=64)
        self.assertIsNone(line2)
        self.assertEqual(err2, "READ_TIMEOUT")

    @patch("pitrac_boardd.daemon._camera_lock_held", new=nullcontext)  # protocol-only fake
    def test_w2_4_ota_nothing_staged_no_abort_intent_mismatch_and_guarded_abort(self) -> None:
        img_new = build_fake_tbyb_image(1, 24)
        p_new = self.state_dir / "pitrac_1_24.bin"
        p_new.write_bytes(img_new)
        sha_new = hashlib.sha256(img_new).hexdigest()

        l_ota = self.core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
        self.assertTrue(l_ota["ok"])

        # 1) Refused UPD_BEGIN (nothing_staged=True) MUST NOT call link.abort()!
        self.board.upd_abort_calls = 0
        self.board.force_upd_begin_error = pl.ERRORS.index("STATE")
        r_ref = self.core.handle_request(
            self.web, {"op": "ota_apply", "params": {"image_path": str(p_new), "expected_sha256": sha_new}}
        )
        self.assertFalse(r_ref["ok"])
        self.assertEqual(r_ref["error"], "STAGE_FAILED")
        self.assertEqual(self.board.upd_abort_calls, 0)

        # 2) Intent-matched reconciliation: stale TRIAL_BOUGHT_OK on old version / unchanged partition / 0 boots
        #    MUST NOT certify TRIAL_BOUGHT_OK or mark RECONCILED!
        self.board.drop_next_apply_reply = True
        unc = self.core.handle_request(
            self.web, {"op": "ota_apply", "params": {"image_path": str(p_new), "expected_sha256": sha_new}}
        )
        self.assertFalse(unc["ok"])
        self.assertEqual(unc["error"], "APPLY_UNCERTAIN")

        # Stale UPD_STATUS from a previous update (still running 1.23 on partition A, boots delta = 0)
        self.board.upd_state = 0
        self.board.upd_result = 1
        self.board.upd_detail = 0
        self.board.upd_to = (1 << 16) | 23
        rec_mismatch = self.core.handle_request(self.web, {"op": "ota_reconcile"})
        self.assertTrue(rec_mismatch["ok"])
        self.assertEqual(rec_mismatch["data"]["classification"]["outcome"], "INTENT_MISMATCH")
        self.assertFalse(rec_mismatch["data"]["intent_verification"]["matched"])
        self.assertEqual(rec_mismatch["data"]["intent_state"], "RECONCILE_MISMATCH")

        for state in ("APPLYING", "ACCEPTED"):
            self.core.ota.intent.state = state
            blocked = self.core.handle_request(self.web, {"op": "ota_preflight", "params": {
                "image_path": str(p_new), "expected_sha256": sha_new}})
            self.assertEqual(blocked["error"], "APPLY_UNCERTAIN")
        self.board.upd_state = 2
        pending = self.core.handle_request(self.web, {"op": "ota_reconcile"})
        self.assertEqual(pending["data"]["classification"]["outcome"], "UPDATE_PENDING")

        # 3) Guarded ota_abort: requires literal confirm_abort=True AND confirmed STAGED (state=2)
        self.core.ota.intent.state = "STAGING"
        self.board.upd_state = 2
        self.board.upd_staged_ver = (1 << 16) | 24
        r_no_confirm = self.core.handle_request(self.web, {"op": "ota_abort", "params": {"confirm_abort": "true"}})
        self.assertFalse(r_no_confirm["ok"])
        self.assertEqual(r_no_confirm["error"], "CONFIRMATION_REQUIRED")

        self.board.upd_state = 3  # APPLYING must be refused
        r_applying = self.core.handle_request(self.web, {"op": "ota_abort", "params": {"confirm_abort": True}})
        self.assertFalse(r_applying["ok"])
        self.assertEqual(r_applying["error"], "NOT_STAGED")

        self.board.upd_state = 2  # STAGED -> succeeds and returns idle
        r_abort_ok = self.core.handle_request(self.web, {"op": "ota_abort", "params": {"confirm_abort": True}})
        self.assertTrue(r_abort_ok["ok"], r_abort_ok)
        self.assertTrue(r_abort_ok["data"]["aborted"])
        self.assertEqual(r_abort_ok["data"]["upd_state"], "idle")
        self.assertEqual(r_abort_ok["data"]["intent_state"], "ABORTED")

    def test_camera_handoff_allows_cooperative_lm_teardown_but_not_a_new_lease(self) -> None:
        from concurrent.futures import ThreadPoolExecutor
        from threading import Event

        for refuse_disarm in (False, True):
            with self.subTest(refuse_disarm=refuse_disarm):
                stopping, exited = Event(), Event()
                board = FakeBoardPort(proto=5, version=(1 << 16) | 63)

                def stop_lm():
                    # systemctl stop does not return until the LM exits. The LM
                    # calls back over its original IPC connection as it exits.
                    stopping.set()
                    return exited.wait(3)

                core = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2),
                                       self.state_dir / str(refuse_disarm), stop_lm_fn=stop_lm)
                core.connect_and_reconcile()
                owner = self.cam
                other = PeerIdentity(uid=owner.uid, gid=owner.gid, pid=owner.pid,
                                     role=owner.role, conn_id=owner.conn_id + 1)
                def rpc(peer, op, **params):
                    return core.handle_request(peer, {"op": op, "params": params})

                shot = rpc(owner, "acquire_lease", kind="SHOT_SESSION")["data"]["lease_id"]
                self.assertTrue(rpc(owner, "set_cameras_ready", ready=True)["ok"])
                with ThreadPoolExecutor(max_workers=1) as pool:
                    grant = pool.submit(rpc, self.web, "acquire_lease", kind="OTA_UPDATE")
                    try:
                        self.assertTrue(stopping.wait(3))
                        self.assertIn("shot disarm", board.executed_commands)
                        for peer, op, args in ((owner, "arm_shot", {}),
                                               (owner, "trigger_dry_test", {}),
                                               (other, "disarm_shot", {}),
                                               (self.web, "acquire_lease", {"kind": "SUPERVISED_CAL"})):
                            self.assertEqual(rpc(peer, op, **args).get("error"), "HANDOVER_IN_PROGRESS")
                        if refuse_disarm:
                            board.cli_overrides["shot disarm"] = "REFUSED: stop state unknown"
                        self.assertEqual(rpc(owner, "disarm_shot")["ok"], not refuse_disarm)
                        self.assertTrue(rpc(owner, "set_cameras_ready", ready=False)["ok"])
                        self.assertEqual(rpc(owner, "release_lease", lease_id=shot)["ok"], not refuse_disarm)
                        core.on_client_disconnect(owner)
                        # The old lease is now gone; the reservation must STILL exclude new owners.
                        self.assertEqual(rpc(other, "acquire_lease", kind="SHOT_SESSION").get("error"),
                                         "HANDOVER_IN_PROGRESS")
                    finally:
                        exited.set()
                    result = grant.result(timeout=3)
                self.assertEqual(result["ok"], not refuse_disarm, result)
                if refuse_disarm:
                    self.assertEqual(result["error"], "RECONCILE_REQUIRED")
                    self.assertTrue(core.leases.reconcile_required)
                    self.assertIsNone(core.leases.exclusive_lease)
                else:
                    self.assertEqual(result["data"]["kind"], "OTA_UPDATE")
                    self.assertTrue(core.leases.arm_blocked)

    def test_update_requires_camera_exclusion_at_operation_not_just_at_lease_grant(self) -> None:
        import os
        from types import SimpleNamespace
        from unittest.mock import Mock
        from pitrac_boardd import daemon

        core = self.core
        self.assertTrue(core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})["ok"])
        owner = None
        missing = False
        def open_lock(name, flags, *, dir_fd=None):
            if dir_fd is None:
                return 8  # opened parent
            self.assertEqual((name, dir_fd), ("camera.lock", 8))
            self.assertFalse(flags & (os.O_RDWR | os.O_WRONLY | os.O_CREAT))
            if missing:
                raise FileNotFoundError("sentinel missing after lease acquisition")
            return 9

        def flock(fd, flags):
            nonlocal owner
            self.assertEqual((fd, flags), (9, 6))
            if owner:
                raise BlockingIOError("camera now in use")
            owner = "boardd"

        def close(fd):
            nonlocal owner
            if fd == 9 and owner == "boardd":
                owner = None

        fake_os = Mock(wraps=os)
        fake_os.name = "posix"
        fake_os.path = os.path
        fake_os.environ = {"PITRAC_CAMERA_LOCK_PATH": "/run/pitrac-camera/camera.lock"}
        fake_os.O_RDONLY, fake_os.O_DIRECTORY, fake_os.O_NOFOLLOW, fake_os.O_NONBLOCK = 0, 65536, 131072, 2048
        fake_os.open.side_effect = open_lock
        fake_os.fstat.return_value = SimpleNamespace(st_mode=0o100640)
        fake_os.close.side_effect = close
        kernel = SimpleNamespace(LOCK_EX=2, LOCK_NB=4, flock=flock)
        def work(*args, **kwargs):
            self.assertEqual(owner, "boardd", "lock released before update operation")
            return {"mock": True}

        with patch.object(daemon, "os", fake_os), patch.dict(sys.modules, {"fcntl": kernel}):
            for op, method in (("ota_apply", "stage_and_apply"), ("ota_abort", "abort_staged")):
                with self.subTest(op=op), patch.object(core.ota, method, side_effect=work) as action:
                    req = {"op": op, "params": {"image_path": "mock.bin", "expected_sha256": "mock", "confirm_abort": True}}
                    owner = "camd"  # a preview began AFTER the free-lock probe
                    self.assertEqual(core.handle_request(self.web, req).get("error"), "CAMERA_RELEASE_FAILED")
                    self.assertEqual(owner, "camd")
                    owner, missing = None, True
                    self.assertEqual(core.handle_request(self.web, req).get("error"), "CAMERA_RELEASE_FAILED")
                    action.assert_not_called()
                    missing = False
                    self.assertTrue(core.handle_request(self.web, req)["ok"])
                    self.assertIsNone(owner)
                    action.side_effect = RuntimeError("mock updater failed")
                    self.assertEqual(core.handle_request(self.web, req).get("error"), "RuntimeError")
                    self.assertIsNone(owner, "update exception leaked the exclusion lock")

    def test_f1_camera_release_lock_inaccessible_held_released_and_ota_handoff(self) -> None:
        """F1: Inaccessible/held lock refuses OTA; released accessible lock & stopped LM permits handoff."""
        import errno
        import os
        import stat
        import subprocess
        import types
        from unittest import mock

        from pitrac_boardd import daemon as daemon_mod

        fake_fcntl = types.SimpleNamespace(LOCK_EX=2, LOCK_NB=4, LOCK_UN=8, flock=lambda _fd, _op: None)
        reg_stat = types.SimpleNamespace(st_mode=stat.S_IFREG | 0o640)
        fifo_stat = types.SimpleNamespace(st_mode=stat.S_IFIFO | 0o640)

        def _inactive_runner(cmd, **_kw):
            return subprocess.CompletedProcess(cmd, 3, stdout="inactive\n", stderr="")

        def _active_then_stopped_runner():
            stopped = {"done": False}
            calls: list[list[str]] = []

            def run(cmd, **_kw):
                calls.append(list(cmd))
                if cmd[1] == "is-active":
                    if stopped["done"]:
                        return subprocess.CompletedProcess(cmd, 3, stdout="inactive\n", stderr="")
                    return subprocess.CompletedProcess(cmd, 0, stdout="active\n", stderr="")
                if cmd[1] == "stop":
                    stopped["done"] = True
                    return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
                return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="unexpected")

            return run, calls

        # Construct BoardDaemonCore instances before patching os.name so Windows pathlib works cleanly
        stop_runner, calls = _active_then_stopped_runner()
        core_handoff = BoardDaemonCore(
            link_factory=lambda: pl.Link(FakeBoardPort(), timeout=0.02, tries=2),
            state_dir=self.state_dir / "f1_ok",
            stop_lm_fn=lambda: _stop_lm_and_verify_camera_release(
                lock_path="/run/pitrac-camera/camera.lock",
                runner=stop_runner,
                lock_wait_sec=0.0,
            ),
        )
        core_handoff.connect_and_reconcile()
        core_denied = BoardDaemonCore(
            link_factory=lambda: pl.Link(FakeBoardPort(), timeout=0.02, tries=2),
            state_dir=self.state_dir / "f1_eacces",
            stop_lm_fn=lambda: _stop_lm_and_verify_camera_release(
                lock_path="/run/pitrac-camera/camera.lock",
                runner=_inactive_runner,
                lock_wait_sec=0.0,
            ),
        )
        core_denied.connect_and_reconcile()

        with mock.patch.dict(sys.modules, {"fcntl": fake_fcntl}), mock.patch.object(daemon_mod.os, "name", "posix"):
            # 1) PermissionError (EACCES, e.g. 0750 pitrac-cam:pitrac-cam) MUST refuse OTA!
            with mock.patch.object(
                daemon_mod.os, "open", side_effect=PermissionError(errno.EACCES, "Permission denied")
            ):
                self.assertFalse(
                    _stop_lm_and_verify_camera_release(
                        lock_path="/run/pitrac-camera/camera.lock",
                        runner=_inactive_runner,
                        lock_wait_sec=0.0,
                    )
                )

            # 2) Held flock (BlockingIOError) MUST refuse OTA!
            closed_fds: list[int] = []
            fake_fcntl.flock = mock.Mock(side_effect=BlockingIOError(errno.EAGAIN, "Resource temporarily unavailable"))
            with (
                mock.patch.object(daemon_mod.os, "open", side_effect=[90, 42]),
                mock.patch.object(daemon_mod.os, "fstat", return_value=reg_stat),
                mock.patch.object(daemon_mod.os, "close", side_effect=closed_fds.append),
            ):
                self.assertFalse(
                    _stop_lm_and_verify_camera_release(
                        lock_path="/run/pitrac-camera/camera.lock",
                        runner=_inactive_runner,
                        lock_wait_sec=0.0,
                    )
                )
            self.assertEqual(closed_fds, [90, 42])

            # 3) Non-regular lock file (e.g. FIFO) MUST refuse OTA!
            closed_fds.clear()
            fake_fcntl.flock = mock.Mock()
            with (
                mock.patch.object(daemon_mod.os, "open", side_effect=[90, 43]),
                mock.patch.object(daemon_mod.os, "fstat", return_value=fifo_stat),
                mock.patch.object(daemon_mod.os, "close", side_effect=closed_fds.append),
            ):
                self.assertFalse(
                    _stop_lm_and_verify_camera_release(
                        lock_path="/run/pitrac-camera/camera.lock",
                        runner=_inactive_runner,
                        lock_wait_sec=0.0,
                    )
                )
            self.assertEqual(closed_fds, [90, 43])
            fake_fcntl.flock.assert_not_called()

            # 4) Missing parent directory MUST fail closed (FileNotFoundError on both file and parent)!
            with mock.patch.object(
                daemon_mod.os, "open", side_effect=FileNotFoundError(errno.ENOENT, "No such file or directory")
            ):
                self.assertFalse(
                    _stop_lm_and_verify_camera_release(
                        lock_path="/run/pitrac-camera/camera.lock",
                        runner=_inactive_runner,
                        lock_wait_sec=0.0,
                    )
                )

            # 4b) Absent lock file inside an existing traversable parent directory permits handoff!
            closed_fds.clear()

            def _open_absent_lock_ok_parent(path, _flags, *, dir_fd=None):
                if path.endswith("camera.lock"):
                    self.assertEqual(dir_fd, 55)
                    raise FileNotFoundError(errno.ENOENT, "No such file or directory")
                return 55

            with (
                mock.patch.object(daemon_mod.os, "open", side_effect=_open_absent_lock_ok_parent),
                mock.patch.object(daemon_mod.os, "close", side_effect=closed_fds.append),
            ):
                self.assertTrue(
                    _stop_lm_and_verify_camera_release(
                        lock_path="/run/pitrac-camera/camera.lock",
                        runner=_inactive_runner,
                        lock_wait_sec=0.0,
                    )
                )
            self.assertEqual(closed_fds, [55])

            # 5) Polkit denial on `systemctl stop pitrac-lm.service` MUST refuse OTA!
            def _polkit_denied(cmd, **_kw):
                if cmd[1] == "is-active":
                    return subprocess.CompletedProcess(cmd, 0, stdout="active\n", stderr="")
                return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="Interactive authentication required.")

            self.assertFalse(
                _stop_lm_and_verify_camera_release(
                    lock_path="/run/pitrac-camera/camera.lock",
                    runner=_polkit_denied,
                    lock_wait_sec=0.0,
                )
            )

            # 6) Active pitrac-lm stopped cleanly + released accessible regular lock permits OTA handoff!
            flock_ops: list[tuple[int, int]] = []
            fake_fcntl.flock = lambda fd, op: flock_ops.append((fd, op))
            closed_fds.clear()
            with (
                mock.patch.object(daemon_mod.os, "open", side_effect=[90, 77]),
                mock.patch.object(daemon_mod.os, "fstat", return_value=reg_stat),
                mock.patch.object(daemon_mod.os, "close", side_effect=closed_fds.append),
            ):
                l_ok = core_handoff.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
                self.assertTrue(l_ok["ok"], l_ok)
            self.assertEqual(
                calls,
                [
                    ["systemctl", "is-active", "pitrac-lm.service"],
                    ["systemctl", "stop", "pitrac-lm.service"],
                    ["systemctl", "is-active", "pitrac-lm.service"],
                ],
            )
            self.assertEqual(flock_ops, [(77, fake_fcntl.LOCK_EX | fake_fcntl.LOCK_NB)])
            self.assertEqual(closed_fds, [90, 77])

            # 7) Same core refuses OTA_UPDATE with CAMERA_RELEASE_FAILED when lock is inaccessible!
            with mock.patch.object(
                daemon_mod.os, "open", side_effect=PermissionError(errno.EACCES, "Permission denied")
            ):
                l_denied = core_denied.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})
                self.assertFalse(l_denied["ok"])
                self.assertEqual(l_denied["error"], "CAMERA_RELEASE_FAILED")

    def test_corrupt_recovery_write_failures_do_not_erase_the_original(self):
        from pitrac_boardd.ota import OtaOrchestrator

        for name, factory, writer in (
            ("ticket_journal.json", TicketJournal, "pitrac_boardd.ticket_journal.atomic_write_json"),
            ("ota_intent.json", OtaOrchestrator, "pitrac_boardd.ota.atomic_write_json"),
        ):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                path = pathlib.Path(td) / name
                path.write_bytes(b"{truncated")
                with patch(writer, side_effect=OSError("simulated full filesystem")):
                    with self.assertRaises(OSError):
                        factory(path)
                self.assertEqual(path.read_bytes(), b"{truncated")
                self.assertTrue(factory(path).corrupt_on_load)

    def test_invalid_ticket_state_is_not_treated_as_resolved(self):
        import json
        with tempfile.TemporaryDirectory() as td:
            path = pathlib.Path(td) / "ticket_journal.json"
            path.write_text(json.dumps({"version": 1, "tickets": [{"session": 1, "ticket": 2,
                                                                     "state": "UNRECOGNIZED"}]}))
            self.assertTrue(TicketJournal(path).corrupt_on_load)
            self.assertTrue(TicketJournal(path).corrupt_on_load)

    def test_f2_corrupt_ticket_journal_persists_reconcile_latch_across_restarts(self) -> None:
        """F2: Unresolved corrupt ticket journal must block every restart until verified reconcile."""
        with tempfile.TemporaryDirectory() as td:
            state_dir = pathlib.Path(td)
            journal_path = state_dir / "ticket_journal.json"
            journal_path.write_text('{"version": 1, "tickets": [{"session": 1', encoding="utf-8")

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            make_core = lambda: BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                stop_lm_fn=self._stop_lm,
            )

            # Boot #1: quarantines corrupt file and persists recovery marker
            core1 = make_core()
            self.assertTrue(core1.journal.corrupt_on_load)
            self.assertTrue(core1.leases.reconcile_required)
            self.assertTrue(core1.journal.recovery_marker_path.exists())
            r1 = core1.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r1["ok"])
            self.assertEqual(r1["error"], "RECONCILE_REQUIRED")

            # Boot #2 (without reconcile or UART call): MUST still latch reconcile_required and refuse SHOT_SESSION!
            core2 = make_core()
            self.assertTrue(core2.journal.corrupt_on_load)
            self.assertTrue(core2.leases.reconcile_required)
            r2 = core2.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r2["ok"])
            self.assertEqual(r2["error"], "RECONCILE_REQUIRED")

            # Failed reconcile (MCU refuses shot disarm) MUST keep recovery marker and keep blocking Boot #3!
            board.cli_overrides["shot disarm"] = "REFUSED: busy\n"
            rec_fail = core2.handle_request(self.web, {"op": "reconcile"})
            self.assertFalse(rec_fail["ok"])
            self.assertEqual(rec_fail["error"], "RECONCILE_FAILED")
            self.assertTrue(core2.journal.recovery_marker_path.exists())
            board.cli_overrides.pop("shot disarm", None)

            core3 = make_core()
            self.assertTrue(core3.journal.corrupt_on_load)
            self.assertTrue(core3.leases.reconcile_required)
            r3 = core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r3["ok"])
            self.assertEqual(r3["error"], "RECONCILE_REQUIRED")

            # A corrupt journal cannot establish that the last operation was dry.
            board.cli_overrides["strobe live"] = "live     : *** ARMED ***"
            self.assertFalse(core3.handle_request(self.web, {"op": "reconcile"})["ok"])
            self.assertTrue(core3.journal.recovery_marker_path.exists())
            board.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli"
            with patch.object(core3.journal, "clear_recovery_marker", side_effect=OSError("read-only marker")):
                self.assertFalse(core3.handle_request(self.web, {"op": "reconcile"})["ok"])
            self.assertTrue(core3.leases.reconcile_required)
            self.assertFalse(core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])

            core3.journal.record_issued_before_send(99, 123, "fixture", "stat")
            with patch.object(core3.journal, "reconcile_pending", return_value=[]):
                still_unknown = core3.handle_request(self.web, {"op": "reconcile"})
                self.assertEqual(still_unknown.get("error"), "RECONCILE_FAILED")
                self.assertTrue(core3.journal.recovery_marker_path.exists())
            core3.journal.mark_state(99, 123, "NOT_RUN", "mock confirmed terminal result")

            # Verified reconcile clears marker and latch; Boot #4 starts clean and grants SHOT_SESSION
            rec_ok = core3.handle_request(self.web, {"op": "reconcile"})
            self.assertTrue(rec_ok["ok"], rec_ok)
            self.assertFalse(core3.leases.reconcile_required)
            self.assertFalse(core3.journal.corrupt_on_load)
            self.assertFalse(core3.journal.recovery_marker_path.exists())
            r3_ok = core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertTrue(r3_ok["ok"], r3_ok)

            core4 = make_core()
            self.assertFalse(core4.journal.corrupt_on_load)
            self.assertFalse(core4.leases.reconcile_required)
            r4_ok = core4.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertTrue(r4_ok["ok"], r4_ok)

    def test_f3_corrupt_ota_intent_never_certifies_historical_idle_success(self) -> None:
        """F3: Corrupt ota_intent.json with old historical IDLE success must never certify TRIAL_BOUGHT_OK / RECONCILED."""
        import json

        with tempfile.TemporaryDirectory() as td:
            state_dir = pathlib.Path(td)
            ota_dir = state_dir / "ota_images"
            ota_dir.mkdir()
            img_new = build_fake_tbyb_image(1, 24)
            p_new = ota_dir / "v1.24.bin"
            p_new.write_bytes(img_new)
            sha_new = hashlib.sha256(img_new).hexdigest()

            (state_dir / "ota_intent.json").write_text("{corrupt json", encoding="utf-8")

            # Board is IDLE running 1.23, with an old historical UPD_STATUS result=1 detail=0 (TRIAL_BOUGHT_OK) to=1.22
            board = FakeBoardPort(proto=5, version=(1 << 16) | 23, partitioned=True)
            board.upd_state = 0
            board.upd_result = 1
            board.upd_detail = 0
            board.upd_to = (1 << 16) | 22
            board.upd_from = (1 << 16) | 21

            core = BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                allowed_ota_dirs=(ota_dir,),
                stop_lm_fn=self._stop_lm,
            )
            self.assertTrue(core.ota.corrupt_on_load)
            self.assertIsNotNone(core.ota.intent)
            self.assertEqual(core.ota.intent.state, "APPLY_UNCERTAIN")

            # Before reconcile, preflight is blocked by APPLY_UNCERTAIN
            pf_blocked = core.handle_request(
                self.web, {"op": "ota_preflight", "params": {"image_path": str(p_new), "expected_sha256": sha_new}}
            )
            self.assertFalse(pf_blocked["ok"])
            self.assertEqual(pf_blocked["error"], "APPLY_UNCERTAIN")

            # Reconcile inspects live board state WITHOUT certifying TRIAL_BOUGHT_OK or saving RECONCILED
            rec = core.handle_request(self.web, {"op": "ota_reconcile"})
            self.assertTrue(rec["ok"], rec)
            data = rec["data"]
            self.assertEqual(data["classification"]["outcome"], "CORRUPT_INTENT_UNVERIFIED")
            self.assertEqual(data["classification"]["raw_upd_outcome"], "TRIAL_BOUGHT_OK")
            self.assertEqual(data["intent_state"], "INSPECTED_UNVERIFIED")
            self.assertFalse(data["intent_verification"]["matched"])
            self.assertIsNone(data["hist_deltas"])
            saved = json.loads((state_dir / "ota_intent.json").read_text(encoding="utf-8"))
            self.assertEqual(saved["state"], "INSPECTED_UNVERIFIED")

            # Repeated reconcile & restart preserve INSPECTED_UNVERIFIED and never promote to TRIAL_BOUGHT_OK/RECONCILED
            restarted = BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                allowed_ota_dirs=(ota_dir,),
                stop_lm_fn=self._stop_lm,
            )
            self.assertFalse(restarted.ota.corrupt_on_load)
            self.assertEqual(restarted.ota.intent.state, "INSPECTED_UNVERIFIED")
            rec2 = restarted.handle_request(self.web, {"op": "ota_reconcile"})
            self.assertTrue(rec2["ok"], rec2)
            self.assertEqual(rec2["data"]["classification"]["outcome"], "CORRUPT_INTENT_UNVERIFIED")
            self.assertEqual(rec2["data"]["intent_state"], "INSPECTED_UNVERIFIED")
            self.assertFalse(rec2["data"]["intent_verification"]["matched"])

            # Inspecting IDLE is not a permanent clearance if cleanup later fails.
            board.upd_result, board.upd_detail = 3, pl.ERRORS.index("CLEANUP")
            direct_pf = restarted.handle_request(self.web, {"op": "ota_preflight", "params": {
                "image_path": str(p_new), "expected_sha256": sha_new}})
            self.assertEqual(direct_pf["error"], "CLEANUP_FAILED")
            self.assertEqual(restarted.handle_request(self.web, {"op": "ota_reconcile"})["data"]["intent_state"], "APPLY_UNCERTAIN")
            self.assertEqual(restarted.handle_request(self.web, {"op": "ota_preflight", "params": {
                "image_path": str(p_new), "expected_sha256": sha_new}})["error"], "APPLY_UNCERTAIN")

            # Old sentinels may have been recorded as RECONCILED or ABORTED.
            board.upd_result, board.upd_detail = 1, 0
            for label in ("RECONCILED", "ABORTED"):
                saved["state"] = label
                (state_dir / "ota_intent.json").write_text(json.dumps(saved))
                old = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), state_dir=state_dir)
                blocked = old.handle_request(self.web, {"op": "ota_preflight", "params": {
                    "image_path": str(p_new), "expected_sha256": sha_new}})
                self.assertEqual(blocked["error"], "APPLY_UNCERTAIN")
                rec_old = old.handle_request(self.web, {"op": "ota_reconcile"})["data"]
                self.assertEqual(rec_old["classification"]["outcome"], "CORRUPT_INTENT_UNVERIFIED")
                self.assertFalse(rec_old["intent_verification"]["matched"])
                self.assertEqual(rec_old["intent_state"], "INSPECTED_UNVERIFIED")

            # Valid JSON with no real partition identity is not evidence of a slot change.
            saved.update(target_version=board.version, prior_partition="unknown", expected_sha256=sha_new,
                         state="ACCEPTED", prior_hist_words=[0] * 16)
            (state_dir / "ota_intent.json").write_text(json.dumps(saved))
            broken = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), state_dir=state_dir)
            self.assertTrue(broken.ota.corrupt_on_load)
            self.assertEqual(broken.handle_request(self.web, {"op":"ota_reconcile"})["data"]["classification"]["outcome"],
                             "CORRUPT_INTENT_UNVERIFIED")

            # Corrupt intent + CLEANUP_FAILED (result=3, detail=CLEANUP) MUST keep APPLY_UNCERTAIN and auto_reset_forbidden=True
            (state_dir / "ota_intent.json").write_text("{corrupt again", encoding="utf-8")
            board.upd_result = 3
            board.upd_detail = pl.ERRORS.index("CLEANUP")
            core_cf = BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                allowed_ota_dirs=(ota_dir,),
                stop_lm_fn=self._stop_lm,
            )
            rec_cf = core_cf.handle_request(self.web, {"op": "ota_reconcile"})
            self.assertTrue(rec_cf["ok"], rec_cf)
            self.assertEqual(rec_cf["data"]["classification"]["outcome"], "CORRUPT_INTENT_CLEANUP_FAILED")
            self.assertTrue(rec_cf["data"]["classification"]["auto_reset_forbidden"])
            self.assertEqual(rec_cf["data"]["intent_state"], "APPLY_UNCERTAIN")
            pf_cf = core_cf.handle_request(
                self.web, {"op": "ota_preflight", "params": {"image_path": str(p_new), "expected_sha256": sha_new}}
            )
            self.assertFalse(pf_cf["ok"])
            self.assertEqual(pf_cf["error"], "APPLY_UNCERTAIN")

    def test_shot_idle_is_not_manual_off_and_restart_parks_owned_beam(self):
        for live in (False, True):
            with self.subTest(live=live), tempfile.TemporaryDirectory() as td:
                state_dir = pathlib.Path(td)
                board = FakeBoardPort(proto=5, version=(1 << 16) | 63)
                def make():
                    return BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), state_dir)
                def rpc(core, peer, op, **params):
                    return core.handle_request(peer, {"op": op, "params": params})
                core = make()
                core.connect_and_reconcile()
                self.assertTrue(rpc(core, self.cam, "acquire_lease", kind="SHOT_SESSION")["ok"])
                self.assertTrue(rpc(core, self.cam, "set_cameras_ready", ready=True)["ok"])
                if live:
                    board.cli_overrides["strobe live"] = ("live : *** ARMED *** for 2 s\n"
                        "staircase: proven to level 437\ncap : level 462\nmay fire : yes\n")
                    self.assertTrue(rpc(core, self.cam, "verify_live_readiness")["data"]["attested"])
                self.assertTrue(rpc(core, self.cam, "arm_shot", strobe_live=live, enable_beam_for_dry=not live)["ok"])
                marker = state_dir / "reconcile_required.json"
                if live:
                    # Multiple shots in one supervised live session need not turn off manual live.
                    self.assertTrue(rpc(core, self.cam, "disarm_shot")["ok"])
                self.assertTrue(marker.is_file())
                restarted = make()
                self.assertEqual(rpc(restarted, self.cam, "acquire_lease", kind="SHOT_SESSION")["error"], "RECONCILE_REQUIRED")
                if not live:
                    board.cli_overrides["beam off"] = "unverified"
                self.assertFalse(rpc(restarted, self.web, "reconcile")["ok"])
                self.assertTrue(marker.is_file())
                board.cli_overrides.update({"strobe live": "live : OFF", "beam off": "beam off"})
                board.cli_overrides["shot disarm"] = ""
                self.assertFalse(rpc(restarted, self.web, "reconcile")["ok"])
                self.assertTrue(marker.is_file())
                board.cli_overrides["shot disarm"] = "shot IDLE."
                board.executed_commands.clear()
                self.assertTrue(rpc(restarted, self.web, "reconcile")["ok"])
                for command in ("strobe live off", "strobe live", "shot disarm"):
                    self.assertIn(command, board.executed_commands)
                if not live:
                    self.assertIn("beam off", board.executed_commands)
                self.assertFalse(marker.exists())
                self.assertFalse(make().leases.reconcile_required)

    def test_recovery_requires_positive_manual_off_even_without_live_shot_capability(self):
        for proto, minor in ((4, 23), (5, 46)):
            with self.subTest(proto=proto), tempfile.TemporaryDirectory() as td:
                state = pathlib.Path(td)
                marker = state / "reconcile_required.json"
                marker.write_text('{"live_uncertain":true}', encoding="utf-8")  # older marker
                board = FakeBoardPort(proto=proto, version=(1 << 16) | minor)
                board.cli_overrides["strobe live"] = "live : *** ARMED ***"
                core = BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), state)
                self.assertFalse(core.handle_request(self.web, {"op": "reconcile"})["ok"])
                self.assertTrue(marker.exists())
                self.assertIn("strobe live", board.executed_commands)
                self.assertIn("beam off", board.executed_commands)
                self.assertEqual("shot disarm" in board.executed_commands, proto >= 5)
                board.cli_overrides["strobe live"] = "live : OFF"
                self.assertTrue(core.handle_request(self.web, {"op": "reconcile"})["ok"])
                self.assertFalse(marker.exists())

    def test_f8_valid_journal_supervised_disarm_failure_and_outage_survive_restarts(self) -> None:
        """F8: Failed supervised OFF or live-arm transport outage must persist across restarts with intact journal."""
        import json

        # Case A: Supervised owner disconnects and `strobe live off` is refused (valid ticket_journal.json)
        with tempfile.TemporaryDirectory() as td:
            state_dir = pathlib.Path(td)
            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            make_core = lambda: BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                stop_lm_fn=self._stop_lm,
            )

            core1 = make_core()
            core1.connect_and_reconcile()
            web1 = PeerIdentity(uid=1002, gid=1002, pid=3001, role=PeerRole.WEB, conn_id=50)
            self.assertTrue(core1.handle_request(web1, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"])
            board.cli_overrides["strobe live off"] = "REFUSED: busy\n"
            core1.on_client_disconnect(web1)
            self.assertTrue(core1.leases.reconcile_required)
            self.assertEqual(core1.journal.unresolved_records(), [])
            self.assertTrue((state_dir / "reconcile_required.json").exists())
            r_pre = core1.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r_pre["ok"])
            self.assertEqual(r_pre["error"], "RECONCILE_REQUIRED")

            # Restart against same state dir with intact journal -> MUST still refuse SHOT_SESSION!
            board.cli_overrides["strobe live off"] = "live OFF: gate 0, engine stopped, GPIO25 low. Watchdog now off.\n"
            core2 = make_core()
            core2.connect_and_reconcile()
            self.assertTrue(core2.leases.reconcile_required)
            self.assertFalse(core2.journal.corrupt_on_load)
            r_boot2 = core2.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r_boot2["ok"])
            self.assertEqual(r_boot2["error"], "RECONCILE_REQUIRED")

            # Explicit reconcile with failed `strobe live` OFF readback (still ARMED) MUST fail & keep latch!
            board.cli_overrides["strobe live"] = "live     : *** ARMED *** for 5 s\n"
            board.executed_commands.clear()
            rec_bad_rb = core2.handle_request(self.web, {"op": "reconcile"})
            self.assertFalse(rec_bad_rb["ok"])
            self.assertEqual(rec_bad_rb["error"], "RECONCILE_FAILED")
            self.assertIn("strobe live off", board.executed_commands)
            self.assertIn("strobe live", board.executed_commands)
            self.assertTrue((state_dir / "reconcile_required.json").exists())

            # Another restart MUST STILL refuse SHOT_SESSION!
            core3 = make_core()
            core3.connect_and_reconcile()
            self.assertTrue(core3.leases.reconcile_required)
            r_boot3 = core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r_boot3["ok"])
            self.assertEqual(r_boot3["error"], "RECONCILE_REQUIRED")

            # Verified two-stop reconcile (`strobe live off` + `strobe live` OFF + `shot disarm`) clears latch!
            board.cli_overrides["strobe live"] = "live     : OFF\n"
            board.executed_commands.clear()
            rec_ok = core3.handle_request(self.web, {"op": "reconcile"})
            self.assertTrue(rec_ok["ok"], rec_ok)
            self.assertIn("strobe live off", board.executed_commands)
            self.assertIn("strobe live", board.executed_commands)
            self.assertIn("shot disarm", board.executed_commands)
            self.assertFalse(core3.leases.reconcile_required)
            self.assertFalse((state_dir / "reconcile_required.json").exists())
            self.assertTrue(core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])

            # Next restart after clean reconcile starts clean and grants SHOT_SESSION
            core4 = make_core()
            core4.connect_and_reconcile()
            self.assertFalse(core4.leases.reconcile_required)
            self.assertTrue(core4.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])

        # Case B: Acknowledged `strobe live on confirm` + transport outage on disconnect -> survives restart
        with tempfile.TemporaryDirectory() as td:
            state_dir = pathlib.Path(td)
            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            board.cli_overrides["strobe live on confirm"] = "LIVE: ARMED. Gate 0;\n"
            board.cli_overrides["strobe live"] = "live     : OFF\n"
            make_core = lambda: BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                stop_lm_fn=self._stop_lm,
            )

            core1 = make_core()
            core1.connect_and_reconcile()
            web1 = PeerIdentity(uid=1002, gid=1002, pid=3002, role=PeerRole.WEB, conn_id=51)
            self.assertTrue(core1.handle_request(web1, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"])
            r_arm = core1.handle_request(
                web1, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}}
            )
            self.assertTrue(r_arm["ok"], r_arm)
            self.assertTrue((state_dir / "reconcile_required.json").exists())
            latch_data = json.loads((state_dir / "reconcile_required.json").read_text(encoding="utf-8"))
            self.assertTrue(latch_data["live_uncertain"])

            # Transport outage during disconnect leaves zero unresolved tickets & intact journal
            board.fail_io = True
            core1.on_client_disconnect(web1)
            self.assertTrue(core1.leases.reconcile_required)
            self.assertEqual(core1.journal.unresolved_records(), [])

            # Transport recovers and daemon restarts -> MUST still latch and run full two-stop reconcile!
            board.fail_io = False
            core2 = make_core()
            core2.connect_and_reconcile()
            self.assertTrue(core2.leases.reconcile_required)
            self.assertFalse(core2.journal.corrupt_on_load)
            r_ref = core2.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertFalse(r_ref["ok"])
            self.assertEqual(r_ref["error"], "RECONCILE_REQUIRED")

            board.executed_commands.clear()
            self.assertTrue(core2.handle_request(self.web, {"op": "reconcile"})["ok"])
            self.assertIn("strobe live off", board.executed_commands)
            self.assertIn("strobe live", board.executed_commands)
            self.assertIn("shot disarm", board.executed_commands)
            self.assertFalse((state_dir / "reconcile_required.json").exists())

            # Case C: Failed latch write BEFORE `strobe live on confirm` refuses arm before touching UART!
            board.executed_commands.clear()
            web2 = PeerIdentity(uid=1002, gid=1002, pid=3003, role=PeerRole.WEB, conn_id=52)
            self.assertTrue(core2.handle_request(web2, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"])
            with patch("pitrac_boardd.daemon.atomic_write_json", side_effect=OSError("ENOSPC")):
                r_enospc = core2.handle_request(
                    web2, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}}
                )
            self.assertFalse(r_enospc["ok"])
            self.assertNotIn("strobe live on confirm", board.executed_commands)

    @patch("pitrac_boardd.daemon._camera_lock_held", new=nullcontext)  # protocol-only fake
    def test_f16_ota_abort_reports_staged_version_and_aborted_reconcile_outcome(self) -> None:
        """F16: abort_staged decodes upd['version'] and ABORTED reconcile never reports historical TRIAL_BOUGHT_OK."""
        with tempfile.TemporaryDirectory() as td:
            state_dir = pathlib.Path(td)
            ota_dir = state_dir / "ota_images"
            ota_dir.mkdir()
            img_124 = build_fake_tbyb_image(1, 24)
            p_124 = ota_dir / "v1.24.bin"
            p_124.write_bytes(img_124)
            sha_124 = hashlib.sha256(img_124).hexdigest()

            # Running 1.23 with a prior historical MCU install note (1.22 -> 1.23 TRIAL_BOUGHT_OK)
            board = FakeBoardPort(proto=5, version=(1 << 16) | 23, partitioned=True)
            board.upd_state = 0
            board.upd_result = 1
            board.upd_detail = 0
            board.upd_from = (1 << 16) | 22
            board.upd_to = (1 << 16) | 23

            make_core = lambda: BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.02, tries=2),
                state_dir=state_dir,
                allowed_ota_dirs=(ota_dir,),
                stop_lm_fn=self._stop_lm,
            )

            # Sequence A: Refused UPD_BEGIN -> zero aborts sent, ABORTED intent, reconcile reports UPDATE_ABORTED
            core_a = make_core()
            core_a.connect_and_reconcile()
            self.assertTrue(core_a.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})["ok"])
            board.upd_abort_calls = 0
            board.force_upd_begin_error = pl.ERRORS.index("STATE")
            r_ref = core_a.handle_request(
                self.web, {"op": "ota_apply", "params": {"image_path": str(p_124), "expected_sha256": sha_124}}
            )
            self.assertFalse(r_ref["ok"])
            self.assertEqual(r_ref["error"], "STAGE_FAILED")
            self.assertEqual(board.upd_abort_calls, 0)

            for label, daemon_inst in (("immediate", core_a), ("restarted", make_core())):
                rec = daemon_inst.handle_request(self.web, {"op": "ota_reconcile"})
                self.assertTrue(rec["ok"], (label, rec))
                data = rec["data"]
                self.assertEqual(data["intent_state"], "ABORTED", label)
                self.assertEqual(data["classification"]["outcome"], "UPDATE_ABORTED", label)
                self.assertEqual(data["classification"]["raw_upd_outcome"], "TRIAL_BOUGHT_OK", label)
                self.assertEqual(data["classification"]["historical_upd_result"]["outcome"], "TRIAL_BOUGHT_OK", label)
                self.assertEqual(data["classification"]["historical_upd_result"]["to_version"], "1.23", label)
                self.assertIsNotNone(data["intent_verification"], label)
                self.assertFalse(data["intent_verification"]["matched"], label)
                self.assertTrue(data["intent_verification"]["aborted"], label)
                self.assertEqual(data["intent_verification"]["attempted_target_version"], "1.24", label)

            # Sequence B: Real framed transfer reaches STAGED (state=2, version=1.24), then exits before APPLY;
            # confirmed operator ota_abort must report prior_staged_version="1.24" and post-restart reconcile
            # must report UPDATE_ABORTED (never TRIAL_BOUGHT_OK).
            board.force_upd_begin_error = None
            link = pl.Link(board, timeout=0.02, tries=2)
            staged_ver = pl.send_image(link, img_124, out=lambda _msg: None)
            self.assertEqual(staged_ver, (1 << 16) | 24)
            st_staged = link.upd_status()
            self.assertEqual(st_staged["state"], 2)
            self.assertEqual(st_staged["version"], (1 << 16) | 24)

            core_b = make_core()
            core_b.connect_and_reconcile()
            self.assertTrue(core_b.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})["ok"])
            # While still STAGED, reconcile reports UPDATE_PENDING (not TRIAL_BOUGHT_OK or UPDATE_ABORTED)
            rec_pend = core_b.handle_request(self.web, {"op": "ota_reconcile"})
            self.assertEqual(rec_pend["data"]["classification"]["outcome"], "UPDATE_PENDING")

            r_ab = core_b.handle_request(self.web, {"op": "ota_abort", "params": {"confirm_abort": True}})
            self.assertTrue(r_ab["ok"], r_ab)
            self.assertTrue(r_ab["data"]["aborted"])
            self.assertEqual(r_ab["data"]["prior_staged_version"], "1.24")
            self.assertEqual(r_ab["data"]["upd_state"], "idle")
            self.assertEqual(r_ab["data"]["intent_state"], "ABORTED")

            # Restart after confirmed abort -> reconcile reports UPDATE_ABORTED + labeled historical note
            core_b2 = make_core()
            rec_b2 = core_b2.handle_request(self.web, {"op": "ota_reconcile"})
            self.assertTrue(rec_b2["ok"], rec_b2)
            self.assertEqual(rec_b2["data"]["classification"]["outcome"], "UPDATE_ABORTED")
            self.assertEqual(rec_b2["data"]["classification"]["raw_upd_outcome"], "TRIAL_BOUGHT_OK")
            self.assertEqual(rec_b2["data"]["intent_state"], "ABORTED")
            self.assertFalse(rec_b2["data"]["intent_verification"]["matched"])

            # CLEANUP_FAILED warning is still preserved even when host intent is ABORTED!
            board.upd_result = 3
            board.upd_detail = pl.ERRORS.index("CLEANUP")
            rec_cf = core_b2.handle_request(self.web, {"op": "ota_reconcile"})
            self.assertEqual(rec_cf["data"]["classification"]["outcome"], "CLEANUP_FAILED")
            self.assertTrue(rec_cf["data"]["classification"]["auto_reset_forbidden"])


    def test_observed_abort_survives_without_matching_upload_intent(self) -> None:
        from pitrac_boardd.ota import OtaError, OtaOrchestrator

        for prior_target in (None, 24):
            with self.subTest(prior_target=prior_target), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                def reopen():
                    return OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))

                board = FakeBoardPort()
                board.upd_result, board.upd_from, board.upd_to = 1, (1 << 16) | 22, board.version
                link = pl.Link(board, timeout=0.02, tries=2)
                ota = reopen()
                if prior_target is not None:
                    img = build_fake_tbyb_image(1, prior_target)
                    path = root / "first.bin"
                    path.write_bytes(img)
                    board.force_upd_begin_error = pl.ERRORS.index("STATE")
                    with self.assertRaises(OtaError) as refused:
                        ota.stage_and_apply(link, path, hashlib.sha256(img).hexdigest())
                    self.assertEqual(refused.exception.code, "STAGE_FAILED")
                    self.assertEqual(board.upd_abort_calls, 0)
                    board.force_upd_begin_error = None

                # Another transport staged 1.25; a prior 1.24 receipt (if any) is not its manifest.
                pl.send_image(link, build_fake_tbyb_image(1, 25), out=lambda _: None)
                self.assertEqual(ota.reconcile(link)["classification"]["outcome"], "UPDATE_PENDING")
                reply = ota.abort_staged(link, confirm_abort=True)
                self.assertEqual((reply["prior_staged_version"], reply["intent_state"]), ("1.25", "ABORTED"))
                self.assertEqual(board.upd_abort_calls, 1)
                for current in (ota, reopen()):
                    result = current.reconcile(link)
                    self.assertIsNone(result["hist_deltas"])  # Cannot borrow the other transfer's baseline.
                    self.assertFalse(result["intent_verification"]["matched"])
                    self.assertEqual(result["intent_verification"]["attempted_target_version"], "1.25")
                    self.assertEqual(result["classification"]["outcome"], "UPDATE_ABORTED")
                    history = result["classification"]["historical_upd_result"]
                    self.assertEqual((history["result_code"], history["outcome"], history["to_version"]),
                                     (1, "TRIAL_BOUGHT_OK", "1.23"))
                    self.assertEqual(history["human_detail"], pl.result_detail(1, 0))


    def test_aborting_other_stage_does_not_resolve_an_uncertain_apply(self) -> None:
        from pitrac_boardd.ota import OtaError, OtaOrchestrator

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            def reopen():
                return OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))

            board = FakeBoardPort()
            link = pl.Link(board, timeout=0.02, tries=2)
            image = build_fake_tbyb_image(1, 24)
            path = root / "a.bin"
            path.write_bytes(image)
            digest = hashlib.sha256(image).hexdigest()
            ota = reopen()
            board.drop_next_apply_reply = True
            with self.assertRaises(OtaError) as uncertain:
                ota.stage_and_apply(link, path, digest)
            self.assertEqual(uncertain.exception.code, "APPLY_UNCERTAIN")
            board.upd_state = 0  # Board returns without matching completion evidence for A.
            pl.send_image(link, build_fake_tbyb_image(1, 25), out=lambda _: None)
            cancelled = ota.abort_staged(link, confirm_abort=True)
            self.assertEqual((cancelled["prior_staged_version"], cancelled["intent_state"]), ("1.25", "APPLY_UNCERTAIN"))
            restarted = reopen()
            with self.assertRaises(OtaError) as blocked:
                restarted.preflight(link, path, digest)
            self.assertEqual(blocked.exception.code, "APPLY_UNCERTAIN")
            status = restarted.reconcile(link)
            self.assertEqual(status["classification"]["outcome"], "INTENT_MISMATCH")
            self.assertEqual(status["intent_verification"]["target_version"], "1.24")
            self.assertEqual(status["last_aborted_staged_version"], "1.25")
            self.assertFalse(status["intent_verification"]["matched"])

    def test_f16_same_version_different_sha_abort_never_settles_uncertain_apply(self) -> None:
        """F16 residual: Aborting same-version/same-size binary B must never settle APPLY_UNCERTAIN intent A."""
        from pitrac_boardd.ota import OtaError, OtaOrchestrator

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            def reopen():
                return OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))

            # Build two valid 1.66 / 4096-byte TBYB binaries with DIFFERENT SHA-256 digests
            img_a = bytearray(build_fake_tbyb_image(1, 66, size=4096))
            img_b = bytearray(build_fake_tbyb_image(1, 66, size=4096))
            img_a[-4:] = b"AAAA"
            img_b[-4:] = b"BBBB"
            bytes_a, bytes_b = bytes(img_a), bytes(img_b)
            sha_a = hashlib.sha256(bytes_a).hexdigest().upper()
            sha_b = hashlib.sha256(bytes_b).hexdigest().upper()
            self.assertNotEqual(sha_a, sha_b)
            path_a = root / "v1.66_a.bin"
            path_b = root / "v1.66_b.bin"
            path_a.write_bytes(bytes_a)
            path_b.write_bytes(bytes_b)

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            link = pl.Link(board, timeout=0.02, tries=2)
            ota = reopen()

            # 1) Apply A with lost reply -> APPLY_UNCERTAIN persisted with SHA-A
            board.drop_next_apply_reply = True
            with self.assertRaises(OtaError) as unc:
                ota.stage_and_apply(link, path_a, sha_a)
            self.assertEqual(unc.exception.code, "APPLY_UNCERTAIN")
            self.assertEqual(ota.intent.expected_sha256, sha_a)

            # 2) MCU boots A on partition B (running 1.66, 1.63 -> 1.66 TRIAL_BOUGHT_OK, boots +1)
            board.version = (1 << 16) | 66
            board.boot_partition = 1
            board.hist[0] += 1
            board.upd_state = 0
            board.upd_result = 1
            board.upd_detail = 0
            board.upd_from = (1 << 16) | 63
            board.upd_to = (1 << 16) | 66

            # 3) Independently stage same-version/same-size B and confirm operator abort
            pl.send_image(link, bytes_b, out=lambda _: None)
            self.assertEqual(hashlib.sha256(board.upd_buf).hexdigest().upper(), sha_b)
            board.upd_abort_calls = 0
            cancelled = ota.abort_staged(link, confirm_abort=True)
            self.assertEqual(board.upd_abort_calls, 1)
            self.assertTrue(cancelled["aborted"])
            self.assertTrue(cancelled["observed_abort_only"])
            self.assertEqual(cancelled["prior_staged_version"], "1.66")
            self.assertEqual(cancelled["intent_state"], "APPLY_UNCERTAIN")

            # 4) Reopen: A is STILL APPLY_UNCERTAIN with SHA-A and STILL blocks preflight!
            restarted = reopen()
            self.assertEqual(restarted.intent.expected_sha256, sha_a)
            self.assertEqual(restarted.intent.state, "APPLY_UNCERTAIN")
            with self.assertRaises(OtaError) as blocked:
                restarted.preflight(link, path_b, sha_b, allow_non_newer=True)
            self.assertEqual(blocked.exception.code, "APPLY_UNCERTAIN")

            # 5) Reconciling A against booted A still matches TRIAL_BOUGHT_OK (not lost as ABORTED)!
            rec = restarted.reconcile(link)
            self.assertEqual(rec["classification"]["outcome"], "TRIAL_BOUGHT_OK")
            self.assertTrue(rec["intent_verification"]["matched"])
            self.assertEqual(rec["intent_state"], "RECONCILED")
            self.assertEqual(rec["last_aborted_staged_version"], "1.66")

    def test_f18_interrupted_pre_apply_staging_neither_locks_out_nor_falsely_certifies(self) -> None:
        """F18: Pre-APPLY STAGING interruption must never write RECONCILE_MISMATCH lockout or false RECONCILED."""
        from pitrac_boardd.ota import OtaError, OtaIntent, OtaOrchestrator

        # Counterexample A: 240 B interrupted transfer -> power-cycled IDLE on 1.63 / A with 1.62->1.63 history
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            img_166 = build_fake_tbyb_image(1, 66, size=4096)
            path_166 = root / "v1.66.bin"
            path_166.write_bytes(img_166)
            sha_166 = hashlib.sha256(img_166).hexdigest().upper()

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            board.upd_state = 0
            board.upd_result = 1
            board.upd_detail = 0
            board.upd_from = (1 << 16) | 62
            board.upd_to = (1 << 16) | 63
            link = pl.Link(board, timeout=0.02, tries=2)
            ota = OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))

            # Simulate durable STAGING saved before a 240-byte partial transfer crash (0 APPLY calls)
            prior_hist = list(board.hist)
            ota._save_intent(
                OtaIntent(
                    target_version=(1 << 16) | 66,
                    target_version_str="1.66",
                    expected_sha256=sha_166,
                    prior_version=(1 << 16) | 63,
                    prior_version_str="1.63",
                    prior_partition="A",
                    prior_hist_words=prior_hist,
                    state="STAGING",
                    created_at="2026-12-05T00:00:00+00:00",
                    updated_at="2026-12-05T00:00:00+00:00",
                )
            )
            # While MCU is still RECEIVING (state=1, 240 B), reconcile reports UPDATE_PENDING & keeps STAGING
            board.upd_state = 1
            board.upd_buf = bytearray(img_166[:240])
            rec_recv = ota.reconcile(link)
            self.assertEqual(rec_recv["classification"]["outcome"], "UPDATE_PENDING")
            self.assertEqual(rec_recv["intent_state"], "STAGING")

            # Power restored on original 1.63 / A: MCU IDLE, empty volatile stage, 1 extra boot, old 1.62->1.63 note
            board.upd_state = 0
            board.upd_buf.clear()
            board.hist[0] += 1

            reopened = OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))
            rec_idle = reopened.reconcile(link)
            self.assertEqual(rec_idle["classification"]["outcome"], "STAGING_INTERRUPTED")
            self.assertEqual(rec_idle["classification"]["raw_upd_outcome"], "TRIAL_BOUGHT_OK")
            self.assertEqual(rec_idle["classification"]["historical_upd_result"]["to_version"], "1.63")
            self.assertFalse(rec_idle["intent_verification"]["matched"])
            self.assertTrue(rec_idle["intent_verification"]["pre_apply_interrupted"])
            self.assertTrue(rec_idle["intent_verification"]["apply_never_sent"])
            self.assertEqual(rec_idle["intent_state"], "ABORTED")

            # Restarted reconcile stays non-success ABORTED, and a fresh preflight succeeds (no lockout!)
            reopened2 = OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))
            rec_idle2 = reopened2.reconcile(link)
            self.assertEqual(rec_idle2["classification"]["outcome"], "UPDATE_ABORTED")
            self.assertEqual(rec_idle2["intent_state"], "ABORTED")
            pf = reopened2.preflight(link, path_166, sha_166)
            self.assertTrue(pf["ok"])

        # Counterexample B: Pre-existing 1.63->1.66 history + partner 1.66 boot MUST NEVER certify STAGING as RECONCILED!
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            img_166 = build_fake_tbyb_image(1, 66, size=4096)
            sha_166 = hashlib.sha256(img_166).hexdigest().upper()

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            prior_hist = list(board.hist)
            ota = OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))
            ota._save_intent(
                OtaIntent(
                    target_version=(1 << 16) | 66,
                    target_version_str="1.66",
                    expected_sha256=sha_166,
                    prior_version=(1 << 16) | 63,
                    prior_version_str="1.63",
                    prior_partition="A",
                    prior_hist_words=prior_hist,
                    state="STAGING",
                    created_at="2026-12-05T00:00:00+00:00",
                    updated_at="2026-12-05T00:00:00+00:00",
                )
            )
            # Board boots pre-existing 1.66 / B with pre-existing 1.63->1.66 TRIAL_BOUGHT_OK (0 APPLY calls!)
            board.version = (1 << 16) | 66
            board.boot_partition = 1
            board.hist[0] += 1
            board.upd_state = 0
            board.upd_result = 1
            board.upd_detail = 0
            board.upd_from = (1 << 16) | 63
            board.upd_to = (1 << 16) | 66
            link = pl.Link(board, timeout=0.02, tries=2)

            reopened = OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))
            rec = reopened.reconcile(link)
            self.assertEqual(rec["classification"]["outcome"], "STAGING_INTERRUPTED")
            self.assertEqual(rec["classification"]["raw_upd_outcome"], "TRIAL_BOUGHT_OK")
            self.assertFalse(rec["intent_verification"]["matched"])
            self.assertTrue(rec["intent_verification"]["apply_never_sent"])
            self.assertEqual(rec["intent_state"], "ABORTED")
            self.assertNotEqual(rec["intent_state"], "RECONCILED")

            # CLEANUP_FAILED warning still preserved when STAGING is interrupted
            ota2 = OtaOrchestrator(root / "ota_intent_cf.json", allowed_image_dirs=(root,))
            ota2._save_intent(
                OtaIntent(
                    target_version=(1 << 16) | 66,
                    target_version_str="1.66",
                    expected_sha256=sha_166,
                    prior_version=(1 << 16) | 63,
                    prior_version_str="1.63",
                    prior_partition="A",
                    prior_hist_words=prior_hist,
                    state="STAGING",
                    created_at="2026-12-05T00:00:00+00:00",
                    updated_at="2026-12-05T00:00:00+00:00",
                )
            )
            board.upd_result = 3
            board.upd_detail = pl.ERRORS.index("CLEANUP")
            rec_cf = ota2.reconcile(link)
            self.assertEqual(rec_cf["classification"]["outcome"], "CLEANUP_FAILED")
            self.assertTrue(rec_cf["classification"]["auto_reset_forbidden"])
            self.assertEqual(rec_cf["intent_state"], "STAGING")


    def test_failed_applying_write_keeps_live_and_reopened_staging_in_agreement(self):
        from pitrac_boardd.ota import OtaOrchestrator, atomic_write_json

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            state_path = root / "ota_intent.json"
            ota = OtaOrchestrator(state_path, allowed_image_dirs=(root,))
            image = build_fake_tbyb_image(1, 68)
            path = root / "candidate.bin"
            path.write_bytes(image)
            sha = hashlib.sha256(image).hexdigest()
            board = FakeBoardPort()
            link = pl.Link(board, timeout=0.02, tries=2)

            def write_intent(dest, payload):
                if payload["state"] == "APPLYING":
                    raise OSError("no space for APPLYING marker")
                atomic_write_json(dest, payload)

            with patch("pitrac_boardd.ota.atomic_write_json", side_effect=write_intent), \
                    patch.object(link, "apply", side_effect=AssertionError("APPLY must not be sent")) as apply:
                with self.assertRaisesRegex(OSError, "no space"):
                    ota.stage_and_apply(link, path, sha)
                apply.assert_not_called()
            self.assertEqual(link.upd_status()["state"], 2)
            reopened = OtaOrchestrator(state_path, allowed_image_dirs=(root,))
            self.assertEqual(ota.intent, reopened.intent)
            self.assertEqual(ota.intent.state, "STAGING")
            self.assertEqual(ota.reconcile(link)["classification"]["outcome"], "UPDATE_PENDING")
            self.assertEqual(ota.abort_staged(link, confirm_abort=True)["intent_state"], "ABORTED")
            self.assertFalse(ota.reconcile(link)["intent_verification"]["matched"])
            self.assertTrue(ota.preflight(link, path, sha)["ok"])

    def test_pre_apply_abort_retires_host_staging_without_claiming_payload_identity(self):
        from pitrac_boardd.ota import OtaOrchestrator

        class TransferInterrupted(BaseException):
            pass  # Model process exit without the ordinary exception cleanup.

        for external_minor in (68, 69):
            with self.subTest(external_minor=external_minor), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                def reopen():
                    return OtaOrchestrator(root / "ota_intent.json", allowed_image_dirs=(root,))

                image_a = build_fake_tbyb_image(1, 68)
                path = root / "a.bin"
                path.write_bytes(image_a)
                sha_a = hashlib.sha256(image_a).hexdigest()
                board = FakeBoardPort()
                link = pl.Link(board, timeout=0.02, tries=2)
                write_chunk = link.data
                def interrupt(*args, **kwargs):
                    write_chunk(*args, **kwargs)
                    raise TransferInterrupted

                with patch.object(link, "data", side_effect=interrupt):
                    with self.assertRaises(TransferInterrupted):
                        reopen().stage_and_apply(link, path, sha_a)
                self.assertEqual(reopen().intent.state, "STAGING")
                self.assertGreater(len(board.upd_buf), 0)
                image_b = bytearray(build_fake_tbyb_image(1, external_minor))
                image_b[-1] ^= 1
                pl.send_image(link, bytes(image_b), out=lambda _: None)
                self.assertEqual(board.upd_buf, image_b)
                self.assertNotEqual(hashlib.sha256(image_b).hexdigest(), sha_a)
                receipt = reopen().abort_staged(link, confirm_abort=True)
                self.assertTrue(receipt["observed_abort_only"])
                self.assertEqual(receipt["prior_staged_version"], f"1.{external_minor}")
                current = reopen()
                self.assertEqual(current.intent.expected_sha256.lower(), sha_a)
                reconciled = current.reconcile(link)
                self.assertTrue(reconciled["intent_verification"]["observed_abort_only"])
                self.assertFalse(reconciled["intent_verification"]["matched"])
                self.assertEqual(reconciled["intent_verification"]["target_version"], "1.68")
                self.assertEqual(reconciled["last_aborted_staged_version"], f"1.{external_minor}")
                self.assertEqual(reconciled["intent_state"], "ABORTED")
                self.assertTrue(current.preflight(link, path, sha_a)["ok"])

    def test_f19_same_boot_install_failed_recovery_and_negative_controls(self) -> None:
        """F19: Attributable same-boot ARM_TIMEOUT/FLASH after ACCEPTED allows recovery; stale/CLEANUP/APPLY_UNCERTAIN stay blocked."""
        from pitrac_boardd.ota import OtaError, OtaOrchestrator

        # (a) ARM_TIMEOUT (11) and (b) FLASH (13) after acknowledged ACCEPTED APPLY -> VERIFIED -> abort -> IDLE -> reconcile -> retry
        for err_name in ("ARM_TIMEOUT", "FLASH"):
            with self.subTest(err_name=err_name), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                state_path = root / "ota_intent.json"
                def reopen():
                    return OtaOrchestrator(state_path, allowed_image_dirs=(root,))

                img = build_fake_tbyb_image(1, 69, size=4096)
                path = root / "v1.69.bin"
                path.write_bytes(img)
                sha = hashlib.sha256(img).hexdigest().upper()

                board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
                board.upd_state = 0
                board.upd_result = 0
                board.upd_detail = 0
                board.upd_from = (1 << 16) | 63
                board.upd_to = (1 << 16) | 63
                link = pl.Link(board, timeout=0.02, tries=2)

                ota = reopen()
                applied = ota.stage_and_apply(link, path, sha, poweroff_fn=lambda: "recorded")
                self.assertEqual(applied["status"], "ACCEPTED")
                self.assertEqual(ota.intent.state, "ACCEPTED")

                # Firmware fails on the same boot (boots_delta == 0), writes terminal INSTALL_FAILED note,
                # and returns the volatile image to VERIFIED (state=2) on 1.63 / A.
                board.upd_state = 2
                board.upd_result = 3
                board.upd_detail = pl.ERRORS.index(err_name)
                board.upd_from = (1 << 16) | 63
                board.upd_to = (1 << 16) | 69

                # While still VERIFIED: UPDATE_PENDING and preflight blocked
                rec_pending = ota.reconcile(link)
                self.assertEqual(rec_pending["classification"]["outcome"], "UPDATE_PENDING")
                self.assertEqual(rec_pending["classification"]["raw_upd_outcome"], "INSTALL_FAILED")
                self.assertEqual(rec_pending["intent_state"], "ACCEPTED")

                # Guarded operator abort clears VERIFIED -> IDLE while keeping ACCEPTED intact
                board.upd_abort_calls = 0
                ab = ota.abort_staged(link, confirm_abort=True)
                self.assertEqual(board.upd_abort_calls, 1)
                self.assertEqual(ab["upd_state"], "idle")
                self.assertEqual(ab["intent_state"], "ACCEPTED")

                # Reconcile settles truthful INSTALL_FAILED (not installed, same_boot_failure=True)
                rec1 = ota.reconcile(link)
                self.assertEqual(rec1["classification"]["outcome"], "INSTALL_FAILED")
                self.assertFalse(rec1["classification"]["installed"])
                self.assertTrue(rec1["classification"]["same_boot_failure"])
                self.assertFalse(rec1["classification"]["auto_reset_forbidden"])
                self.assertTrue(rec1["intent_verification"]["matched"])
                self.assertFalse(rec1["intent_verification"]["installed"])
                self.assertTrue(rec1["intent_verification"]["same_boot_failure"])
                self.assertTrue(rec1["intent_verification"]["upd_note_changed"])
                self.assertEqual(rec1["intent_state"], "RECONCILED_FAILED")
                saved_bytes = state_path.read_bytes()

                # Persists cleanly across two consecutive daemon restarts without rewriting settled receipt
                for _ in range(2):
                    reopened = reopen()
                    self.assertEqual(reopened.intent.state, "RECONCILED_FAILED")
                    rec_r = reopened.reconcile(link)
                    self.assertEqual(rec_r["classification"]["outcome"], "INSTALL_FAILED")
                    self.assertFalse(rec_r["classification"]["installed"])
                    self.assertTrue(rec_r["intent_verification"]["matched"])
                    self.assertEqual(rec_r["intent_state"], "RECONCILED_FAILED")
                    self.assertEqual(state_path.read_bytes(), saved_bytes)

                # Explicit fresh preflight succeeds (not stranded in APPLY_UNCERTAIN!)
                pf_next = reopen().preflight(link, path, sha)
                self.assertTrue(pf_next["ok"])

        # (c) Negative control: CLEANUP_FAILED (15) MUST keep auto_reset_forbidden=True and block preflight
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            state_path = root / "ota_intent.json"
            img = build_fake_tbyb_image(1, 69, size=4096)
            path = root / "v1.69.bin"
            path.write_bytes(img)
            sha = hashlib.sha256(img).hexdigest().upper()

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            link = pl.Link(board, timeout=0.02, tries=2)
            ota = OtaOrchestrator(state_path, allowed_image_dirs=(root,))
            ota.stage_and_apply(link, path, sha, poweroff_fn=lambda: "recorded")
            board.upd_state = 2
            board.upd_result = 3
            board.upd_detail = pl.ERRORS.index("CLEANUP")
            board.upd_from = (1 << 16) | 63
            board.upd_to = (1 << 16) | 69
            ota.abort_staged(link, confirm_abort=True)
            rec_cf = ota.reconcile(link)
            self.assertEqual(rec_cf["classification"]["outcome"], "INTENT_MISMATCH")
            self.assertTrue(rec_cf["classification"]["auto_reset_forbidden"])
            self.assertEqual(rec_cf["intent_state"], "RECONCILE_MISMATCH")
            reopened_cf = OtaOrchestrator(state_path, allowed_image_dirs=(root,))
            with self.assertRaises(OtaError) as blocked_cf:
                reopened_cf.preflight(link, path, sha)
            self.assertIn(blocked_cf.exception.code, ("APPLY_UNCERTAIN", "CLEANUP_FAILED"))

        # (d) Negative control: Pre-existing stale look-alike INSTALL_FAILED (11) before stage_and_apply -> NOT attributable!
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            state_path = root / "ota_intent.json"
            img = build_fake_tbyb_image(1, 69, size=4096)
            path = root / "v1.69.bin"
            path.write_bytes(img)
            sha = hashlib.sha256(img).hexdigest().upper()

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            # Pre-existing stale look-alike already in MCU UPD_STATUS BEFORE this attempt starts!
            board.upd_state = 0
            board.upd_result = 3
            board.upd_detail = pl.ERRORS.index("ARM_TIMEOUT")
            board.upd_from = (1 << 16) | 63
            board.upd_to = (1 << 16) | 69
            link = pl.Link(board, timeout=0.02, tries=2)

            ota = OtaOrchestrator(state_path, allowed_image_dirs=(root,))
            ota.stage_and_apply(link, path, sha, poweroff_fn=lambda: "recorded")
            board.upd_state = 0  # Returned IDLE with unchanged stale note and boots_delta == 0
            rec_stale = ota.reconcile(link)
            self.assertEqual(rec_stale["classification"]["outcome"], "INTENT_MISMATCH")
            self.assertFalse(rec_stale["intent_verification"]["matched"])
            self.assertFalse(rec_stale["intent_verification"]["upd_note_changed"])
            self.assertEqual(rec_stale["intent_state"], "RECONCILE_MISMATCH")
            with self.assertRaises(OtaError) as blocked_stale:
                ota.preflight(link, path, sha)
            self.assertEqual(blocked_stale.exception.code, "APPLY_UNCERTAIN")

        # (e) Negative control: APPLY_UNCERTAIN with boots_delta == 0 and new INSTALL_FAILED MUST stay blocked!
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            state_path = root / "ota_intent.json"
            img = build_fake_tbyb_image(1, 69, size=4096)
            path = root / "v1.69.bin"
            path.write_bytes(img)
            sha = hashlib.sha256(img).hexdigest().upper()

            board = FakeBoardPort(proto=5, version=(1 << 16) | 63, partitioned=True)
            link = pl.Link(board, timeout=0.02, tries=2)
            ota = OtaOrchestrator(state_path, allowed_image_dirs=(root,))
            board.drop_next_apply_reply = True
            with self.assertRaises(OtaError) as unc:
                ota.stage_and_apply(link, path, sha)
            self.assertEqual(unc.exception.code, "APPLY_UNCERTAIN")
            board.upd_state = 0
            board.upd_result = 3
            board.upd_detail = pl.ERRORS.index("ARM_TIMEOUT")
            board.upd_from = (1 << 16) | 63
            board.upd_to = (1 << 16) | 69
            rec_unc = ota.reconcile(link)
            self.assertEqual(rec_unc["classification"]["outcome"], "INTENT_MISMATCH")
            self.assertEqual(rec_unc["intent_state"], "RECONCILE_MISMATCH")
            with self.assertRaises(OtaError) as blocked_unc:
                ota.preflight(link, path, sha)
            self.assertEqual(blocked_unc.exception.code, "APPLY_UNCERTAIN")


    def test_f19_identical_failure_requires_a_witnessed_post_ack_note_boundary(self):
        from pitrac_boardd.ota import OtaError, OtaOrchestrator, atomic_write_json

        for error, witness in (("ARM_TIMEOUT", "ack"), ("FLASH", "ack"), ("FLASH", "monitor"),
                               ("ARM_TIMEOUT", "unavailable"), ("FLASH", "other_target"), ("FLASH", "write_failure")):
            with self.subTest(error=error, witness=witness), tempfile.TemporaryDirectory() as td:
                root = pathlib.Path(td)
                receipt = root / "intent.json"
                def reopen():
                    return OtaOrchestrator(receipt, allowed_image_dirs=(root,))

                path = root / "retry.bin"
                path.write_bytes(build_fake_tbyb_image(1, 71))
                sha = hashlib.sha256(path.read_bytes()).hexdigest()
                board = FakeBoardPort(proto=5)
                target, detail = (1 << 16) | 71, pl.ERRORS.index(error)
                # A preceding attempt already left this exact terminal tuple on the original boot.
                board.upd_result, board.upd_detail = 3, detail
                board.upd_from, board.upd_to = board.version, target
                link = pl.Link(board, timeout=0.02, tries=2)
                apply, read = link.apply, link.upd_status

                def ack():
                    result = apply()
                    self.assertEqual(result, 0)
                    # Real fwu_apply replaces NOTE_DONE with NOTE_ARMED. fwu_status now returns no result.
                    board.upd_result = board.upd_detail = board.upd_from = board.upd_to = 0
                    return result

                def status():
                    if board.upd_state == 3:
                        if witness in ("monitor", "unavailable"):
                            raise pl.LinkError("active status unavailable")
                        if witness == "other_target":
                            return dict(read(), version=target + 1)
                    return read()

                def write(file, data):
                    if witness == "write_failure" and data.get("post_ack_note_cleared"):
                        raise OSError("optional witness not written")
                    atomic_write_json(file, data)

                with (patch.object(link, "apply", side_effect=ack) as sent,
                      patch.object(link, "upd_status", side_effect=status),
                      patch("pitrac_boardd.ota.atomic_write_json", side_effect=write)):
                    handoff = reopen().stage_and_apply(link, path, sha, poweroff_fn=lambda: "mock only")
                    self.assertEqual((handoff["status"], handoff["poweroff"]), ("ACCEPTED", "mock only"))
                    self.assertEqual(sent.call_count, 1)
                if witness == "monitor":
                    mid = reopen().reconcile(link)
                    self.assertEqual(mid["classification"]["outcome"], "UPDATE_PENDING")
                # Same failure as before. No reset, version change or slot change explains a new result.
                board.upd_state, board.upd_err = 2, detail
                board.upd_result, board.upd_detail, board.upd_from, board.upd_to = 3, detail, board.version, target
                reopen().abort_staged(link, confirm_abort=True)
                self.assertEqual(board.upd_abort_calls, 1)
                current = reopen()
                result = current.reconcile(link)
                verified = result["intent_verification"]
                self.assertFalse(verified["upd_note_changed"])  # Pre-attempt and final tuples are identical.
                if witness in ("ack", "monitor"):
                    self.assertEqual(result["intent_state"], "RECONCILED_FAILED")
                    self.assertEqual(result["classification"]["outcome"], "INSTALL_FAILED")
                    self.assertTrue(verified["matched"])
                    self.assertFalse(verified["installed"])
                    saved = receipt.read_bytes()
                    self.assertTrue(reopen().reconcile(link)["intent_verification"]["same_boot_failure"])
                    self.assertEqual(receipt.read_bytes(), saved)
                    self.assertTrue(reopen().preflight(link, path, sha)["ok"])
                else:
                    self.assertFalse(verified["matched"])
                    self.assertEqual(result["intent_state"], "RECONCILE_MISMATCH")
                    with self.assertRaises(OtaError) as blocked:
                        reopen().preflight(link, path, sha)
                    self.assertEqual(blocked.exception.code, "APPLY_UNCERTAIN")

    def test_beam_operating_duty_set_for_dry_and_before_live_arm(self) -> None:
        """Dry arm sets beam duty <= 25 % + settles before shot arm; live cal sets beam duty before live lock."""
        with tempfile.TemporaryDirectory() as td:
            board = FakeBoardPort(proto=5, version=(1 << 16) | 67)
            for bad in (0, 26, -5, True):
                with self.assertRaises(ValueError):
                    BoardDaemonCore(
                        link_factory=lambda: pl.Link(board, timeout=0.05, tries=2),
                        state_dir=pathlib.Path(td) / f"bad_{bad}",
                        beam_duty_pct=bad,  # type: ignore[arg-type]
                    )

            sleeps: list[float] = []
            core = BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.05, tries=2),
                state_dir=pathlib.Path(td) / "ok",
                stop_lm_fn=self._stop_lm,
                dry_beam_settle_s=0.75,
                sleep_fn=lambda s: sleeps.append(s),
            )
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            shot_lease = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertTrue(shot_lease["ok"])
            board.executed_commands.clear()
            arm_r = core.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}}
            )
            self.assertTrue(arm_r["ok"], arm_r)
            self.assertEqual(board.executed_commands, ["beam duty 25", "beam on", "shot arm"])
            self.assertEqual(sleeps, [0.75])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])
            self.assertTrue(
                core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": shot_lease["data"]["lease_id"]}})["ok"]
            )

            # Supervised live arm sets beam duty 25 BEFORE `strobe live on confirm` locks out `beam` CLI.
            self.assertTrue(core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["ok"])
            board.executed_commands.clear()
            live_r = core.handle_request(
                self.web, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}}
            )
            self.assertTrue(live_r["ok"], live_r)
            self.assertEqual(board.executed_commands, ["beam duty 25", "strobe live on confirm"])

    def test_system_ready_pin_detects_silent_mcu_disarm_while_honoring_live_settling(self) -> None:
        """BCM27 SYSTEM_READY LOW reports shot_armed=False on dry disarm or post-settle live drop."""
        with tempfile.TemporaryDirectory() as td:
            now = [10_000]
            pin = [True]
            board = FakeBoardPort(proto=5, version=(1 << 16) | 67)
            core = BoardDaemonCore(
                link_factory=lambda: pl.Link(board, timeout=0.05, tries=2),
                state_dir=pathlib.Path(td),
                clock_ms=lambda: now[0],
                stop_lm_fn=self._stop_lm,
                dry_beam_settle_s=0.0,
                read_system_ready_fn=lambda: pin[0],
            )
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["ok"])
            self.assertTrue(
                core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}})["ok"]
            )
            self.assertTrue(core.handle_request(self.cam, {"op": "get_status"})["data"]["shot_armed"])
            # Silent MCU disarm (e.g. 1.67 DSHOT_ADC_DRIFT_FAULT) drops BCM27 -> shot_armed becomes False!
            pin[0] = False
            self.assertFalse(core.handle_request(self.cam, {"op": "get_status"})["data"]["shot_armed"])
            # Lease obligation stays tracked so explicit disarm still cleans up MCU + owned beam.
            self.assertTrue(core.leases.shot_armed)
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])
            self.assertEqual(board.executed_commands[-2:], ["shot disarm", "beam off"])

            # Live mode: BCM27 starts LOW during SHOT_SETTLING (<= 10.5 s for FW 1.70 10.0 s cap),
            # stays armed past 5.5 s while still settling, then goes HIGH, then drops.
            board.cli_overrides["strobe live"] = (
                "live : *** ARMED *** for 2 s\n"
                "staircase: proven to level 437\n"
                "cap : level 462\n"
                "may fire : yes\n"
            )
            self.assertTrue(core.handle_request(self.cam, {"op": "verify_live_readiness"})["data"]["attested"])
            pin[0] = False
            self.assertTrue(core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True}})["ok"])
            now[0] += 6200
            self.assertTrue(core.handle_request(self.cam, {"op": "get_status"})["data"]["shot_armed"])
            pin[0] = True
            now[0] += 500
            self.assertTrue(core.handle_request(self.cam, {"op": "get_status"})["data"]["shot_armed"])
            pin[0] = False
            now[0] += 100
            self.assertFalse(core.handle_request(self.cam, {"op": "get_status"})["data"]["shot_armed"])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])

            # True SETTLE_TIMEOUT (> 10.5 s with BCM27 never HIGH) MUST still report shot_armed=False.
            pin[0] = False
            self.assertTrue(core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True}})["ok"])
            now[0] += 10600
            self.assertFalse(core.handle_request(self.cam, {"op": "get_status"})["data"]["shot_armed"])

    def test_v172_mic_telemetry_tap_seq_and_v171_fallback(self) -> None:
        """1.72 exposes mic_tap_seq, probe/mic_backup flags, and seq-matched LINK_SHOT_MIC; 1.71 degrades cleanly."""
        with tempfile.TemporaryDirectory() as td:
            # 1) Firmware 1.71: shot_mic_telemetry=False, get_shot_mic returns CAPABILITY_UNAVAILABLE, mic_tap_seq=0
            b171 = FakeBoardPort(proto=5, version=(1 << 16) | 71, partitioned=True)
            c171 = BoardDaemonCore(lambda: pl.Link(b171, timeout=0.02, tries=2), pathlib.Path(td) / "v171")
            c171.connect_and_reconcile()
            st71 = c171.handle_request(self.web, {"op": "get_status"})["data"]
            self.assertFalse(st71["capabilities"]["shot_mic_telemetry"])
            self.assertEqual(st71["mic_tap_seq"], 0)
            self.assertEqual(c171.handle_request(self.web, {"op": "get_shot_mic"})["error"], "CAPABILITY_UNAVAILABLE")

            # 2) Firmware 1.72: exposes mic_tap_seq/last_tap_ms, mic_backup/probe flags, and seq-matched LINK_SHOT_MIC
            b172 = FakeBoardPort(proto=5, version=(1 << 16) | 72, partitioned=True)
            b172.mic_tap_seq = 7
            b172.last_tap_ms = 42310
            # Build a live mic_backup shot report (seq=12, flags = LIVE | FALLBACK | MIC_BACKUP = 0x4C, n_pulses=1)
            b172.shot_report_payload = struct.pack(
                pl.SHOT_HDR,
                0, 12, 99000,
                pl.SHOT_F_LIVE | pl.SHOT_F_FALLBACK | pl.SHOT_F_MIC_BACKUP,
                1, 0, 0, 0, 0x0040, 0, 0, 0, 0, 0, 0, 1850000,
                pl.SHOT_NO_LUT_BIN, 0, 0, 0, 1,
            ) + struct.pack(pl.SHOT_PULSE, 0, 10, 9000)
            b172.shot_mic_payload = struct.pack(
                pl.SHOT_MIC_FMT,
                0, 12,
                pl.MIC_F_VALID | pl.MIC_F_ONSET_VALID | pl.MIC_F_BACKUP,
                0,  # driver
                2048, 910, 16 * 12, 350, 1820,
            )
            c172 = BoardDaemonCore(lambda: pl.Link(b172, timeout=0.02, tries=2), pathlib.Path(td) / "v172")
            c172.connect_and_reconcile()
            st72 = c172.handle_request(self.web, {"op": "get_status"})["data"]
            self.assertTrue(st72["capabilities"]["shot_mic_telemetry"])
            self.assertEqual(st72["mic_tap_seq"], 7)
            self.assertEqual(st72["last_tap_ms"], 42310)

            rep = c172.handle_request(self.cam, {"op": "get_shot_report"})["data"]
            self.assertTrue(rep["mic_backup"])
            self.assertFalse(rep["probe"])
            self.assertEqual(rep["mic"]["seq"], 12)
            self.assertEqual(rep["mic"]["backup_pat"], "driver")
            self.assertEqual(rep["mic"]["peak_dev"], 910)
            self.assertEqual(rep["mic"]["mic_onset_lead_us"], 1820)

            # Sequence mismatch in LINK_SHOT_MIC must NEVER attach stale mic data to a newer shot!
            b172.shot_mic_payload = struct.pack(pl.SHOT_MIC_FMT, 0, 11, pl.MIC_F_VALID, 0, 2048, 500, 160, 350, 1200)
            rep_mm = c172.handle_request(self.cam, {"op": "get_shot_report"})["data"]
            self.assertNotIn("mic", rep_mm)

            # Dedicated get_shot_mic RPC works directly on 1.72+ and decodes 1.73 custom pattern ID 6
            b172.shot_mic_payload = struct.pack(
                pl.SHOT_MIC_FMT, 0, 13,
                pl.MIC_F_VALID | pl.MIC_F_ONSET_VALID | pl.MIC_F_BACKUP,
                6,  # 1.73 SHOT_MIC_PAT_CUSTOM
                2048, 620, 16 * 10, 120, 4500,
            )
            mic_rpc = c172.handle_request(self.web, {"op": "get_shot_mic"})
            self.assertTrue(mic_rpc["ok"], mic_rpc)
            self.assertEqual(mic_rpc["data"]["seq"], 13)
            self.assertEqual(mic_rpc["data"]["backup_pat"], "custom")

            # Unknown future pattern IDs remain fail-closed as '?'
            b172.shot_mic_payload = struct.pack(pl.SHOT_MIC_FMT, 0, 14, pl.MIC_F_VALID, 99, 2048, 500, 160, 120, 1200)
            mic_unk = c172.handle_request(self.web, {"op": "get_shot_mic"})
            self.assertTrue(mic_unk["ok"], mic_unk)
            self.assertEqual(mic_unk["data"]["backup_pat"], "?")

    def test_phase_b_beam_duty_sleep_disarm_and_idle_poweroff(self) -> None:
        """Phase B + Findings 05 & 15: beam_duty_pct LIVE verification, deadlock-free LM stop, and honest poweroff."""
        import threading

        with tempfile.TemporaryDirectory() as td:
            board = FakeBoardPort(proto=5, version=(1 << 16) | 73, partitioned=True)
            stopped_lm = []
            powered_off = []
            poweroff_reply = ["requested (`systemctl poweroff`)"]
            stop_lm_cb = [lambda: (stopped_lm.append(True) or True)]
            core = BoardDaemonCore(
                lambda: pl.Link(board, timeout=0.02, tries=2),
                pathlib.Path(td) / "phaseb",
                dry_beam_settle_s=0.0,
                stop_lm_fn=lambda: stop_lm_cb[0](),
                poweroff_fn=lambda: (powered_off.append(True) or poweroff_reply[0]),
            )
            core.connect_and_reconcile()

            # 1. set_beam_duty validates strict 2..25% bounds (CR-12 safety ceiling never raised!)
            self.assertEqual(core.handle_request(self.web, {"op": "get_status"})["data"]["beam_duty_pct"], 25)
            bad_hi = core.handle_request(self.web, {"op": "set_beam_duty", "params": {"beam_duty_pct": 26}})
            self.assertFalse(bad_hi["ok"])
            self.assertEqual(bad_hi["error"], "INVALID_PARAMS")
            bad_bool = core.handle_request(self.web, {"op": "set_beam_duty", "params": {"beam_duty_pct": True}})
            self.assertFalse(bad_bool["ok"])
            ok_15 = core.handle_request(self.web, {"op": "set_beam_duty", "params": {"beam_duty_pct": 15}})
            self.assertTrue(ok_15["ok"], ok_15)
            self.assertEqual(ok_15["data"]["beam_duty_pct"], 15)
            self.assertEqual(core.handle_request(self.web, {"op": "get_status"})["data"]["beam_duty_pct"], 15)

            # 1b. Finding 05: LIVE arm MUST refuse mismatched/unverified beam_duty_pct and only attest after supervised live arm
            cal_lease = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            r_live_on = core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})
            self.assertTrue(r_live_on["ok"], r_live_on)
            self.assertIn("beam duty 15", board.executed_commands)
            self.assertEqual(core.handle_request(self.web, {"op": "get_status"})["data"]["live_applied_beam_duty_pct"], 15)
            core._supervised_live_dirty = False  # Simulate bench handover keeping verified live state
            core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": cal_lease}})

            board.cli_overrides["strobe live"] = (
                "live     : *** ARMED *** for 12 s; idle exit in 288 s\n"
                "staircase: proven to level 436 (42.58 %); may raise to 467 (45.61 %, TP3 4.56 V)\n"
                "cap      : level 467 (45.61 %, TP3 4.56 V), from 'strobe cal': solved\n"
                "may fire : yes\n"
            )
            att = core.handle_request(self.web, {"op": "verify_live_readiness"})
            self.assertTrue(att["ok"] and att["data"]["attested"], att)

            lease_id = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            # Requesting 10% LIVE while MCU was armed at 15% MUST fail closed!
            bad_live_duty = core.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 10}}
            )
            self.assertFalse(bad_live_duty["ok"])
            self.assertEqual(bad_live_duty["error"], "BEAM_DUTY_MISMATCH")
            # Changing daemon target to 10% while LIVE was armed at 15% flags live_rearm_required and blocks implicit LIVE arm!
            r_10 = core.handle_request(self.web, {"op": "set_beam_duty", "params": {"beam_duty_pct": 10}})
            self.assertTrue(r_10["ok"] and r_10["data"]["live_rearm_required"])
            bad_implicit = core.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True}})
            self.assertFalse(bad_implicit["ok"])
            self.assertEqual(bad_implicit["error"], "BEAM_DUTY_MISMATCH")
            # Restoring 15% matches live_applied_beam_duty_pct=15 -> verified LIVE arm succeeds!
            self.assertTrue(core.handle_request(self.web, {"op": "set_beam_duty", "params": {"beam_duty_pct": 15}})["ok"])
            good_live = core.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 15}}
            )
            self.assertTrue(good_live["ok"], good_live)
            self.assertEqual(good_live["data"]["beam_duty_pct"], 15)
            self.assertTrue(good_live["data"]["beam_duty_verified"])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])

            # 2. arm_shot accepts per-call beam_duty_pct=5 (standby wake) without changing active 15%
            arm5 = core.handle_request(
                self.cam,
                {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True, "beam_duty_pct": 5}},
            )
            self.assertTrue(arm5["ok"], arm5)
            self.assertEqual(arm5["data"]["beam_duty_pct"], 5)
            self.assertTrue(arm5["data"]["beam_duty_verified"])
            self.assertIn("beam duty 5", board.executed_commands)
            self.assertEqual(core.handle_request(self.web, {"op": "get_status"})["data"]["beam_duty_pct"], 15)

            # 3. disarm_live_for_sleep verifies strobe live off + shot disarm + beam off and clears live_applied_beam_duty_pct
            board.cli_overrides["strobe live"] = "live     : OFF -- last ended: cli\n"
            slp = core.handle_request(self.cam, {"op": "disarm_live_for_sleep"})
            self.assertTrue(slp["ok"], slp)
            self.assertTrue(slp["data"]["live_off"])
            self.assertIsNone(core.handle_request(self.web, {"op": "get_status"})["data"]["live_applied_beam_duty_pct"])
            self.assertIn("strobe live off", board.executed_commands)
            self.assertIn("shot disarm", board.executed_commands)
            self.assertIn("beam off", board.executed_commands)
            core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": lease_id}})

            # 4. Finding 15: request_idle_poweroff releases _uart_lock during stop_lm so active SHOT_SESSION can disarm cleanly without deadlock!
            shot_id = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            still_owned = core.handle_request(self.web, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": True}})
            self.assertFalse(still_owned["ok"])
            self.assertEqual(still_owned["error"], "LEASE_BUSY")
            self.assertEqual(powered_off, [])
            teardown_results = []

            def _stop_lm_concurrent_teardown() -> bool:
                stopped_lm.append(True)
                err_box = []
                def _lm_exit():
                    try:
                        r1 = core.handle_request(self.cam, {"op": "disarm_shot"})
                        r2 = core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": False}})
                        r3 = core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": shot_id}})
                        teardown_results.extend([r1["ok"], r2["ok"], r3["ok"]])
                    except Exception as exc:
                        err_box.append(exc)
                t = threading.Thread(target=_lm_exit)
                t.start()
                t.join(timeout=2.0)
                return (not t.is_alive()) and (not err_box) and teardown_results == [True, True, True]

            stop_lm_cb[0] = _stop_lm_concurrent_teardown
            stopped_lm.clear()
            powered_off.clear()
            ok_pw = core.handle_request(self.web, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": True}})
            self.assertTrue(ok_pw["ok"], ok_pw)
            self.assertEqual(ok_pw["data"]["poweroff_status"], "requested")
            self.assertTrue(ok_pw["data"]["poweroff_requested"])
            self.assertEqual(teardown_results, [True, True, True])
            self.assertEqual(len(stopped_lm), 1)
            self.assertEqual(len(powered_off), 1)

            # 5. Finding 15: failed poweroff text MUST fail closed (ok=False), uncertain must report poweroff_requested=False
            stop_lm_cb[0] = lambda: True
            poweroff_reply[0] = "`systemctl poweroff` failed (exit 1): Access denied"
            fail_pw = core.handle_request(self.web, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": True}})
            self.assertFalse(fail_pw["ok"])
            self.assertEqual(fail_pw["error"], "POWEROFF_FAILED")

            poweroff_reply[0] = "`systemctl poweroff` was started; it had not finished after 1.5 s"
            unc_pw = core.handle_request(self.web, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": True}})
            self.assertTrue(unc_pw["ok"], unc_pw)
            self.assertEqual(unc_pw["data"]["poweroff_status"], "uncertain")
            self.assertFalse(unc_pw["data"]["poweroff_requested"])

            # 6. Role/confirmation/OTA lease guards still enforced
            self.assertFalse(core.handle_request(self.cam, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": True}})["ok"])
            self.assertFalse(core.handle_request(self.web, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": False}})["ok"])
            ota_id = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "OTA_UPDATE"}})["data"]["lease_id"]
            busy_pw = core.handle_request(self.web, {"op": "request_idle_poweroff", "params": {"confirm_poweroff": True}})
            self.assertFalse(busy_pw["ok"])
            self.assertEqual(busy_pw["error"], "LEASE_BUSY")
            core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": ota_id}})


class _ReopeningSingleShotPortFactory:
    """Port factory tracking each opened serial port instance for R3 fault/reopen tests."""

    def __init__(self, ports: list[SingleShotPort | Exception]) -> None:
        self._ports = list(ports)
        self.opened: list[SingleShotPort] = []

    def __call__(self) -> pl.Link:
        if not self._ports:
            raise OSError(errno.ENOENT, "serial device absent")
        nxt = self._ports.pop(0)
        if isinstance(nxt, BaseException):
            raise nxt
        self.opened.append(nxt)
        return pl.Link(nxt, timeout=0.02, tries=2)


class TestLiveOnceR3FailClosedStopRecovery(unittest.TestCase):
    """R3 regressions for R2-F1 (paths W, X, Y, Z, V, U, T), R2-N4, and R2-N2."""

    def _new_core_with_ports(
        self, ports: list[SingleShotPort | Exception], tmp_dir: str, *, poweroff_fn=None
    ) -> tuple[BoardDaemonCore, _ReopeningSingleShotPortFactory, PeerIdentity, PeerIdentity]:
        factory = _ReopeningSingleShotPortFactory(ports)
        core = BoardDaemonCore(
            factory,
            pathlib.Path(tmp_dir),
            beam_duty_pct=15,
            dry_beam_settle_s=0.0,
            poweroff_fn=poweroff_fn or (lambda: "requested (mock systemctl poweroff)"),
        )
        core.connect_and_reconcile()
        cam = PeerIdentity(101, 101, 201, PeerRole.CAM, conn_id=8)
        web = PeerIdentity(102, 102, 202, PeerRole.WEB, conn_id=9)
        return core, factory, cam, web

    def _arm_live_once(self, core: BoardDaemonCore, cam: PeerIdentity, web: PeerIdentity) -> tuple[str, str]:
        cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
        self.assertTrue(core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
        self.assertTrue(
            core.handle_request(cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}})["ok"]
        )
        tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
        cal_lid = core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}})["data"]["lease_id"]
        for cmd in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
            r = core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": cmd}})
            self.assertTrue(r["ok"], (cmd, r))
        self.assertTrue(core.handle_request(web, {"op": "handover_live_once", "params": {"lease_id": cal_lid}})["ok"])
        confirm_tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
        self.assertTrue(
            core.handle_request(web, {"op": "confirm_live_once", "params": {"request_id": confirm_tok, "confirm_one_shot": True}})["ok"]
        )
        att = core.handle_request(cam, {"op": "verify_live_readiness"})
        self.assertTrue(att["ok"] and att["data"]["attested"], att)
        arm = core.handle_request(cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 15}})
        self.assertTrue(arm["ok"], arm)
        return cam_lid, cal_lid

    def test_path_w_raw_serial_eio_drops_dead_port_and_retries_stops_on_reopened_port(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1, p2 = SingleShotPort(), SingleShotPort()
            core, factory, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}})["ok"])
            tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}})
            self.assertTrue(core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})["ok"])

            # Simulate dead ttyACM/ttyAMA fd raising raw OSError(EIO) in read() before CLI send.
            orig_read = p1.read
            def fail_read(timeout: float) -> bytes:
                raise OSError(errno.EIO, "Input/output error")
            p1.read = fail_read  # type: ignore[method-assign]
            try:
                res = core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": "strobe gate 0"}})
                self.assertFalse(res["ok"])
            finally:
                p1.read = orig_read  # type: ignore[method-assign]

            self.assertEqual(len(factory.opened), 2, "Dead port #1 must be dropped and healthy port #2 opened")
            self.assertIn("strobe live off", p2.executed_commands)
            self.assertIn("shot disarm", p2.executed_commands)
            self.assertTrue(core.leases.reconcile_required)
            core.on_client_disconnect(web)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

    def test_path_x_and_y_unknown_outcome_and_dead_port_retry_both_stops(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1, p2 = SingleShotPort(), SingleShotPort()
            core, factory, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid, _ = self._arm_live_once(core, cam, web)

            # Port #1 dies right after write during `strobe live off` -> Link.cli() returns outcome='unknown'.
            orig_handle = p1._handle
            def drop_on_live_off(f) -> None:
                if f.type == pl.CLI and f.payload[8:] == b"strobe live off":
                    p1.fail_io = True
                    raise OSError(errno.EIO, "Input/output error during reply")
                orig_handle(f)
            p1._handle = drop_on_live_off  # type: ignore[method-assign]

            resp = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertFalse(resp["ok"])
            self.assertEqual(resp["error"], "DISARM_VERIFY_FAILED")
            # Dead port #1 must be dropped and reopened on port #2, which MUST execute BOTH stops!
            self.assertEqual(len(factory.opened), 2)
            self.assertIn("strobe live off", p2.executed_commands)
            self.assertIn("strobe live", p2.executed_commands)
            self.assertIn("shot disarm", p2.executed_commands)
            self.assertFalse(p2.live)
            self.assertFalse(p2.armed)
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

    def test_path_z_failure_in_second_stop_retries_shot_disarm_and_beam_off(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1, p2 = SingleShotPort(), SingleShotPort()
            core, factory, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(
                core.handle_request(cam, {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}})["ok"]
            )
            p1.executed_commands.clear()

            # Let `shot disarm` die inside read() after ticket write -> outcome='unknown' on p1.
            orig_handle = p1._handle
            def drop_on_disarm(f) -> None:
                if f.type == pl.CLI and f.payload[8:] == b"shot disarm":
                    p1.fail_io = True
                    raise OSError(errno.EIO, "Input/output error on shot disarm")
                orig_handle(f)
            p1._handle = drop_on_disarm  # type: ignore[method-assign]

            resp = core.handle_request(cam, {"op": "disarm_shot"})
            self.assertFalse(resp["ok"])
            self.assertEqual(resp["error"], "DISARM_VERIFY_FAILED")
            self.assertEqual(len(factory.opened), 2, "Must reopen port #2 when second stop fails on p1")
            self.assertIn("shot disarm", p2.executed_commands)
            self.assertIn("beam off", p2.executed_commands)
            self.assertFalse(p2.armed)
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

    def test_path_v_ended_run_after_persistent_outage_retries_stops_on_recovered_port(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1 = SingleShotPort()
            p3 = SingleShotPort()
            outage = OSError(errno.ENXIO, "port temporarily absent")
            core, factory, cam, web = self._new_core_with_ports([p1, outage, p3], td)
            cam_lid, _ = self._arm_live_once(core, cam, web)

            # Kill port #1 completely AND next reopen fails (outage). Timer/disarm ends run dirty.
            p1.fail_io = True
            r_fail = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertFalse(r_fail["ok"])
            self.assertEqual(core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["phase"], "ended")
            self.assertTrue(core.leases.reconcile_required)
            self.assertTrue(core._supervised_live_dirty)

            # Now port #3 recovers! Explicit disarm / release / disconnect must NOT short-circuit on phase=='ended'.
            core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertEqual(len(factory.opened), 2)
            self.assertIn("strobe live off", p3.executed_commands)
            self.assertIn("shot disarm", p3.executed_commands)
            self.assertFalse(p3.live)
            self.assertFalse(p3.armed)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

    def test_path_u_and_t_non_oneshot_and_cached_receipt_after_newer_fault(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            # 1) Path T / R2-N4: after clean live-once end, a newer fault must invalidate any cached OFF receipt.
            p1 = SingleShotPort()
            core, _, cam, web = self._new_core_with_ports([p1], td)
            cam_lid, _ = self._arm_live_once(core, cam, web)
            ok_sleep = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertTrue(ok_sleep["ok"] and ok_sleep["data"]["verified"])

            # Now inject a hardware fault / session reset while run.phase == "ended"!
            p1.fault = 3  # e.g. newer board fault
            resp_after_fault = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertFalse(resp_after_fault["ok"], "Ended one-shot MUST NOT return cached verified OFF after newer board fault")
            self.assertEqual(resp_after_fault["error"], "DISARM_VERIFY_FAILED")
            p1.fault = 0
            self.assertTrue(core.handle_request(web, {"op": "reconcile"})["ok"])
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

            # 2) Path U: non-one-shot run_supervised_cli("strobe live off") on dead port must not claim ok=True falsely.
            p2 = SingleShotPort()
            p3 = SingleShotPort()
            core2, f2, cam2, web2 = self._new_core_with_ports([p2, p3], td)
            cal2 = core2.handle_request(web2, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            self.assertTrue(core2.handle_request(web2, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})["ok"])
            orig_h = p2._handle
            def die_on_off(f) -> None:
                if f.type == pl.CLI and f.payload[8:] == b"strobe live off":
                    p2.fail_io = True
                    raise OSError(errno.EIO, "dead fd on manual strobe live off")
                orig_h(f)
            p2._handle = die_on_off  # type: ignore[method-assign]
            off_res = core2.handle_request(web2, {"op": "run_supervised_cli", "params": {"command": "strobe live off"}})
            self.assertFalse(off_res["ok"])
            self.assertEqual(len(f2.opened), 2)
            self.assertIn("strobe live off", p3.executed_commands)
            self.assertIn("shot disarm", p3.executed_commands)
            self.assertTrue(core2.leases.reconcile_required)
            core2.handle_request(web2, {"op": "release_lease", "params": {"lease_id": cal2}})

    def test_r2_n2_gpio25_sio_pad0_required_in_once_evidence(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1 = SingleShotPort()
            core, _, cam, web = self._new_core_with_ports([p1], td)
            core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})
            core.handle_request(cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}})
            tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}})
            for cmd in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": cmd}})["ok"])
            evidence = core._run_ticketed_cli_locked("strobe live", "fixture_r2n2")
            p1.cli_overrides["strobe"] = p1.cli_overrides["strobe"].replace("GPIO25 SIO, pad 0", "GPIO25 PIO0, pad 1")
            self.assertFalse(core._once_evidence_locked(core._live_once, evidence))
            core.on_client_disconnect(web)
            core.on_client_disconnect(cam)

    def test_verbatim_r2_report_scenarios_w_x_y_v_u_t_shared_mcu(self) -> None:
        """Exact reproductions of SCENARIO_W, X, Y, V, U, T from R2_REPORT.txt against a shared MCU state."""

        class _ProxyPort:
            def __init__(self, mcu: SingleShotPort, *, write_fn=None, read_fn=None) -> None:
                self.mcu = mcu
                self.cmds: list[str] = []
                self._write_fn = write_fn
                self._read_fn = read_fn

            def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
                before = len(self.mcu.executed_commands)
                try:
                    if self._write_fn is not None:
                        return self._write_fn(self.mcu, data, timeout, stop)
                    return self.mcu.write(data, timeout, stop)
                finally:
                    self.cmds.extend(self.mcu.executed_commands[before:])

            def read(self, timeout: float) -> bytes:
                if self._read_fn is not None:
                    return self._read_fn(self.mcu, timeout)
                return self.mcu.read(timeout)

            def close(self) -> None:
                return None

        # SCENARIO_W: get_status serial OSError(EIO) in approved phase -> opens port #2, both stops reach MCU
        with tempfile.TemporaryDirectory() as td:
            mcu = SingleShotPort()
            p1_dead = [False]
            p1 = _ProxyPort(
                mcu,
                read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "dead fd")) if p1_dead[0] else m.read(t),
            )
            p2 = _ProxyPort(mcu)
            core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}})["ok"])
            tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            cal_lid = core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}})["data"]["lease_id"]
            for cmd in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": cmd}})["ok"])
            self.assertTrue(core.handle_request(web, {"op": "handover_live_once", "params": {"lease_id": cal_lid}})["ok"])
            ctok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            self.assertTrue(core.handle_request(web, {"op": "confirm_live_once", "params": {"request_id": ctok, "confirm_one_shot": True}})["ok"])
            self.assertTrue(mcu.live)
            p1_dead[0] = True
            st = core.handle_request(cam, {"op": "get_status", "params": {"fresh": True}})
            self.assertTrue(st["ok"] and st["data"]["stale"] and not st["data"]["reachable"])
            self.assertEqual(len(fac.opened), 2)
            self.assertIn("strobe live off", p2.cmds)
            self.assertIn("shot disarm", p2.cmds)
            self.assertFalse(mcu.live)
            self.assertFalse(mcu.armed)
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

        # SCENARIO_X: arm_shot transmits shot arm live, then EIO on read -> outcome='unknown' -> opens port #2, both stops
        with tempfile.TemporaryDirectory() as td:
            mcu = SingleShotPort()
            drop_arm = [False]
            def p1_write_x(m, data, timeout, stop):
                n = m.write(data, timeout, stop)
                if m.executed_commands and m.executed_commands[-1] == "shot arm live":
                    drop_arm[0] = True
                return n
            p1 = _ProxyPort(
                mcu,
                write_fn=p1_write_x,
                read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "read EIO after arm")) if drop_arm[0] else m.read(t),
            )
            p2 = _ProxyPort(mcu)
            core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}})["ok"])
            tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            cal_lid = core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}})["data"]["lease_id"]
            for cmd in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": cmd}})["ok"])
            self.assertTrue(core.handle_request(web, {"op": "handover_live_once", "params": {"lease_id": cal_lid}})["ok"])
            ctok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            self.assertTrue(core.handle_request(web, {"op": "confirm_live_once", "params": {"request_id": ctok, "confirm_one_shot": True}})["ok"])
            self.assertTrue(core.handle_request(cam, {"op": "verify_live_readiness"})["data"]["attested"])
            arm_r = core.handle_request(cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 15}})
            self.assertFalse(arm_r["ok"])
            self.assertEqual(len(fac.opened), 2)
            self.assertIn("strobe live off", p2.cmds)
            self.assertIn("shot disarm", p2.cmds)
            self.assertFalse(mcu.live)
            self.assertFalse(mcu.armed)
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

        # SCENARIO_Y: safety timer fires with stale port #1 -> opens port #2, both stops reach MCU
        with tempfile.TemporaryDirectory() as td:
            mcu = SingleShotPort()
            stale_p1 = [False]
            p1 = _ProxyPort(
                mcu,
                read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "stale fd")) if stale_p1[0] else m.read(t),
            )
            p2 = _ProxyPort(mcu)
            core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid, _ = self._arm_live_once(core, cam, web)
            stale_p1[0] = True
            core._live_once.timer.function()
            self.assertEqual(len(fac.opened), 2)
            self.assertIn("strobe live off", p2.cmds)
            self.assertIn("shot disarm", p2.cmds)
            self.assertFalse(mcu.live)
            self.assertFalse(mcu.armed)
            self.assertEqual(core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["phase"], "ended")
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

        # SCENARIO_V: partial WriteFailure(taken=3) on `strobe live off` -> opens port #2, both stops reach MCU
        with tempfile.TemporaryDirectory() as td:
            mcu = SingleShotPort()
            def p1_write_v(m, data, timeout, stop):
                if b"strobe live off" in data:
                    raise pl.WriteFailure(3, len(data), OSError(errno.EIO, "short write"))
                return m.write(data, timeout, stop)
            p1 = _ProxyPort(mcu, write_fn=p1_write_v)
            p2 = _ProxyPort(mcu)
            core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid, _ = self._arm_live_once(core, cam, web)
            d_r = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertFalse(d_r["ok"])
            self.assertEqual(d_r["error"], "DISARM_VERIFY_FAILED")
            self.assertEqual(len(fac.opened), 2)
            self.assertIn("strobe live off", p2.cmds)
            self.assertIn("shot disarm", p2.cmds)
            self.assertFalse(mcu.live)
            self.assertFalse(mcu.armed)
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

        # SCENARIO_U: handover_live_once hits EIO reading `strobe live` -> opens port #2, both stops reach MCU
        with tempfile.TemporaryDirectory() as td:
            mcu = SingleShotPort()
            in_ho = [False]
            drop_sl = [False]
            def p1_write_u(m, data, timeout, stop):
                n = m.write(data, timeout, stop)
                if in_ho[0] and m.executed_commands and m.executed_commands[-1] == "strobe live":
                    drop_sl[0] = True
                return n
            p1 = _ProxyPort(
                mcu,
                write_fn=p1_write_u,
                read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "read EIO on strobe live")) if drop_sl[0] else m.read(t),
            )
            p2 = _ProxyPort(mcu)
            core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
            cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}})["ok"])
            tok = core.handle_request(cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            cal_lid = core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}})["data"]["lease_id"]
            for cmd in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": cmd}})["ok"])
            in_ho[0] = True
            ho = core.handle_request(web, {"op": "handover_live_once", "params": {"lease_id": cal_lid}})
            self.assertFalse(ho["ok"])
            self.assertEqual(len(fac.opened), 2)
            self.assertIn("strobe live off", p2.cmds)
            self.assertIn("shot disarm", p2.cmds)
            self.assertFalse(mcu.live)
            self.assertTrue(core.leases.reconcile_required)
            core.on_client_disconnect(web)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

        # SCENARIO_T: ordinary non-live_once disarm_live_for_sleep on stale port #1 -> opens port #2, both stops reach MCU
        with tempfile.TemporaryDirectory() as td:
            mcu = SingleShotPort()
            stale_t = [False]
            p1 = _ProxyPort(
                mcu,
                read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "stale fd")) if stale_t[0] else m.read(t),
            )
            p2 = _ProxyPort(mcu)
            core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
            cal_lid = core.handle_request(web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(web, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})["ok"])
            core._supervised_live_dirty = False
            core.handle_request(web, {"op": "release_lease", "params": {"lease_id": cal_lid}})
            cam_lid = core.handle_request(cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            stale_t[0] = True
            d_t = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
            self.assertFalse(d_t["ok"])
            self.assertEqual(d_t["error"], "DISARM_VERIFY_FAILED")
            self.assertEqual(len(fac.opened), 2)
            self.assertIn("strobe live off", p2.cmds)
            self.assertIn("shot disarm", p2.cmds)
            self.assertFalse(mcu.live)
            self.assertFalse(mcu.armed)
            self.assertTrue(core.leases.reconcile_required)
            core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})

    def test_r3_f1_combined_enospc_and_serial_eio_still_reopens_and_stops_mcu(self) -> None:
        """R3-F1: Persistent ENOSPC on latch/journal must NEVER mask serial EIO during emergency teardown."""
        class _ProxyPort:
            def __init__(self, mcu: SingleShotPort, *, read_fn=None) -> None:
                self.mcu = mcu
                self.cmds: list[str] = []
                self._read_fn = read_fn

            def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
                before = len(self.mcu.executed_commands)
                try:
                    return self.mcu.write(data, timeout, stop)
                finally:
                    self.cmds.extend(self.mcu.executed_commands[before:])

            def read(self, timeout: float) -> bytes:
                if self._read_fn is not None:
                    return self._read_fn(self.mcu, timeout)
                return self.mcu.read(timeout)

            def close(self) -> None:
                return None

        for trigger in ("disconnect", "timer", "disarm_live_for_sleep", "disarm_shot"):
            with self.subTest(trigger=trigger), tempfile.TemporaryDirectory() as td:
                mcu = SingleShotPort()
                p1_dead = [False]
                p1 = _ProxyPort(
                    mcu,
                    read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "serial read EIO"))
                    if p1_dead[0]
                    else m.read(t),
                )
                p2 = _ProxyPort(mcu)
                core, fac, cam, web = self._new_core_with_ports([p1, p2], td)
                cam_lid, _ = self._arm_live_once(core, cam, web)
                self.assertTrue(mcu.live)
                self.assertTrue(mcu.armed)

                p1_dead[0] = True
                with patch.object(
                    daemon_mod,
                    "atomic_write_json",
                    side_effect=OSError(errno.ENOSPC, "No space left on device"),
                ):
                    if trigger == "disconnect":
                        core.on_client_disconnect(cam)
                    elif trigger == "timer":
                        core._live_once.timer.function()
                    elif trigger == "disarm_live_for_sleep":
                        res = core.handle_request(cam, {"op": "disarm_live_for_sleep"})
                        self.assertFalse(res["ok"])
                    elif trigger == "disarm_shot":
                        res = core.handle_request(cam, {"op": "disarm_shot"})
                        self.assertFalse(res["ok"])

                self.assertEqual(len(fac.opened), 2, f"{trigger}: expected port #2 reopen under ENOSPC+EIO")
                self.assertIn("strobe live off", p2.cmds, f"{trigger}: missing strobe live off on port #2")
                self.assertIn("shot disarm", p2.cmds, f"{trigger}: missing shot disarm on port #2")
                self.assertFalse(mcu.live, f"{trigger}: MCU manual LIVE stayed ARMED")
                self.assertFalse(mcu.armed, f"{trigger}: MCU sequencer stayed ARMED")
                self.assertTrue(core.leases.reconcile_required)
                if trigger != "disconnect":
                    core.handle_request(cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})


class V174FakeBoardPort(FakeBoardPort):
    """Fake RP2354B board speaking Firmware 1.74 additive opcodes 0x07..0x0A."""

    def __init__(
        self,
        *,
        boot_session_id: int = 0x5A17C001,
        cap_flags: int = 0x3F,
        ext_version: int = 1,
        cancel_delay_polls: int = 0,
        cancel_never_safe_off: bool = False,
        version: int = (1 << 16) | 74,
    ) -> None:
        super().__init__(proto=5, version=version, partitioned=True)
        self.shot_frames_payload: Optional[bytes] = None
        self.boot_session_id = boot_session_id
        self.cap_flags = cap_flags
        self.ext_version = ext_version
        self.cancel_delay_polls = cancel_delay_polls
        self.cancel_never_safe_off = cancel_never_safe_off
        self.cancel_polls_seen = 0
        self.sup_cancel_calls: list[tuple[int, int]] = []
        self.sup_heartbeat_calls: int = 0

        self.sup_session_id = 0
        self.attempt_gen = 0
        self.sup_state = 0  # IDLE
        self.sup_kind = 0
        self.req_trigger_mode = 0xFF
        self.terminal_reason = 0
        self.auth_flags = 0x80  # SAFE_OFF_PROVEN initially
        self.hw_state_flags = 0x07
        self.beam_cfg_duty_pm = 150
        self.beam_applied_duty_pm = 0
        self.uptime_ms = 100_000
        self.lease_rem_ms = 0xFFFFFFFF
        self.phase_rem_ms = 0xFFFFFFFF
        self.ttl_rem_ms = 0xFFFFFFFF
        self.bound_shot_seq = 0
        self.auth_nonce = 0
        self.used_nonces: set[int] = set()
        self.shot_ext_payload: bytes | None = None
        self.beam_on = False
        self.beam_duty_pct = 25
        self.pattern_mode = "lut"
        self.short_count = 5
        self.short_w = 10
        self.short_spacing_mm = 0.0
        self.piv_period_us = 11500
        self.supports_outdoor_shutter = False
        self.exposure_mode = "indoor"
        self.outdoor_hold_us = 120
        self.outdoor_max_hold0_us = 1500
        self.probe_rate_limit_wait_ms: Optional[int] = None
        self.clip_mode = "lut"
        self.detect_path_mm = 39.90
        self.mic_mode = "off"
        self.mic_pat = "driver"
        self.custom_rises: list[int] = []
        self.custom_widths: list[int] = []
        self.gaps_mm = [54.0, 60.0, 96.0, 58.0, 82.0, 64.0, 90.0, 56.0, 76.0]
        self.live_armed = False
        self.solved_level = 437
        self.last_cal_target_a: Optional[float] = None
        self.last_cal_confirm_ok: bool = False
        self.cli_overrides.update(
            {
                "strobe live": "live     : OFF -- last ended: none\n",
                "shot": "shot state : IDLE (dry)\n",
                "beam duty 15": "duty <- 15.00 %  (level 216 of 1440, on the pin)\n",
                "strobe cal 9.0": (
                    "SOLVED: level 437 (42.68 %, TP3 nominal 5.29 V) for 9.00 A.\n"
                    "  confirmation mean 8.999 A (-0.0 %) over 3 pulses: every pulse within 5 % -- PASS\n"
                    "  Gate left at level 437. RAM only -- nothing is saved.\n"
                    "  Session cap: level 462 (45.12 %, TP3 nominal 5.60 V).\n"
                ),
                "adc 0 4096": "ch0 = 14  (0.0113 V at pin, n=4096)\n",
                "strobe pulse 20": "  pulse  1: 0.25 A plateau   peak 0.29 A\n",
            }
        )

    def _custom_summary(self) -> str:
        if not self.custom_widths:
            return "custom   : empty\n"
        span = (self.custom_rises[-1] + self.custom_widths[-1]) if self.custom_rises else 0
        charge = sum(self.custom_widths) * 0.009
        pairs = ",".join(f"{r}({w})" for r, w in zip(self.custom_rises, self.custom_widths))
        return f"custom   : count={len(self.custom_widths)} span={span} us charge={charge:.3f} mC  t_rise={pairs} us\n"

    def _mic_field(self) -> str:
        if self.mic_mode == "only":
            return f"only({self.mic_pat},beam=off)"
        return self.mic_mode

    def _sync_dynamic_cli_overrides(self) -> None:
        self.cli_overrides["beam"] = (
            f"beam     : {'ON' if self.beam_on else 'off'}\n"
            f"duty     : {self.beam_duty_pct:.2f} %\n"
        )
        self.cli_overrides["shot pat custom"] = self._custom_summary()
        if self.supports_outdoor_shutter:
            self.cli_overrides["shot pat piv"] = (
                f"piv      : on (gap=100 period={self.piv_period_us} bg=1 fov=340 max=12 w=10 pair2=0 "
                f"exp={self.exposure_mode} out_hold={self.outdoor_hold_us} out_h0={self.outdoor_max_hold0_us})\n"
            )
        else:
            self.cli_overrides["shot pat piv"] = (
                f"piv      : on (gap=100 period={self.piv_period_us} bg=1 fov=340 max=12 w=10)\n"
            )
        self.cli_overrides["shot mic"] = f"mic mode   : {self._mic_field()}\n"
        self.cli_overrides["shot cfg"] = (
            f"shot cfg : hand=RH mode={self.pattern_mode} xref=45.00 mm hpf=track clip={self.clip_mode} "
            f"mic={self._mic_field()} path={self.detect_path_mm:.2f} mm\n"
        )

    def _encode_sup_status_body(self) -> bytes:
        return struct.pack(
            "<BIIIBBBBBHBBBBBHHHHIIIIII",
            1,
            self.boot_session_id,
            self.sup_session_id,
            self.attempt_gen,
            self.sup_state,
            self.sup_kind,
            self.req_trigger_mode,
            self.terminal_reason,
            self.auth_flags,
            self.hw_state_flags,
            self.power_state,
            self.fault,
            0,  # shot_state
            0,  # shot_disarm_reason
            1 if self.sup_state == 4 else 0,  # strobe_live_exit
            self.solved_level if self.live_armed else 0,  # strobe_gate_cmd
            self.solved_level if self.live_armed else 0,  # strobe_gate_hw
            self.beam_cfg_duty_pm,
            self.beam_applied_duty_pm,
            self.uptime_ms,
            self.lease_rem_ms,
            self.phase_rem_ms,
            self.ttl_rem_ms,
            self.bound_shot_seq,
            self.auth_nonce,
        )

    def _handle(self, f: pl.Frame) -> None:
        if f.type == pl.CLI:
            s, t = struct.unpack_from("<II", f.payload, 0)
            line = f.payload[8:].decode("ascii")
            if line not in self.cli_overrides or line in (
                "beam on",
                "beam off",
                "shot arm",
                "shot arm live",
                "shot disarm",
                "shot cfg",
                "shot mic",
                "shot pat custom",
                "shot pat piv",
                "shot cfg clip hybrid",
                "shot cfg mode short",
                "shot cfg mode lut",
                "shot mic off",
                "shot mic log",
                "shot pat gaps default",
                "strobe live on confirm",
                "strobe live off",
            ) or line.startswith((
                "beam duty ",
                "detect path ",
                "shot pat custom ",
                "shot pat gaps ",
                "shot pat short_count ",
                "shot pat short_w ",
                "shot pat short_spacing_mm ",
                "shot pat piv_period_us ",
                "shot pat piv_exposure_mode ",
                "shot pat piv_outdoor_hold_us ",
                "shot pat piv_outdoor_max_hold0_us ",
                "shot probe ",
                "shot mic only ",
                "shot mic thresh ",
                "strobe cal ",
            )):
                self._sync_dynamic_cli_overrides()
                if line == "beam on":
                    self.beam_on = True
                elif line == "beam off":
                    self.beam_on = False
                elif line.startswith("beam duty "):
                    self.beam_duty_pct = int(line.split()[-1])
                    self.beam_cfg_duty_pm = self.beam_duty_pct * 10
                    self.cli_overrides[line] = f"duty <- {self.beam_duty_pct}.00 %  (level 216 of 1440, on the pin)\n"
                elif line.startswith("strobe cal "):
                    cal_a = float(line.split()[-1])
                    if line not in self.cli_overrides:
                        mean_a = round(cal_a - 0.001, 3)
                        self.cli_overrides[line] = (
                            f"SOLVED: level {self.solved_level} (42.68 %, TP3 nominal 5.29 V) for {cal_a:.2f} A.\n"
                            f"  confirmation mean {mean_a:.3f} A (-0.0 %) over 3 pulses: every pulse within 5 % -- PASS\n"
                            f"  Gate left at level {self.solved_level}. RAM only -- nothing is saved.\n"
                            f"  Session cap: level 462 (45.12 %, TP3 nominal 5.60 V).\n"
                        )
                    cal_txt = self.cli_overrides[line]
                    if "SOLVED:" in cal_txt and "within 5 % -- PASS" in cal_txt and "CAL FAILED" not in cal_txt:
                        m_mean = re.search(r"confirmation mean ([0-9]+(?:\.[0-9]+)?) A", cal_txt)
                        mean_disp = float(m_mean.group(1)) if m_mean else round(cal_a - 0.001, 3)
                        self.last_cal_target_a = cal_a
                        self.last_cal_confirm_ok = True
                        if self.live_armed:
                            self.cli_overrides["strobe live"] = (
                                f"live     : *** ARMED *** for 12 s; idle exit in 288 s\n"
                                f"watchdog : off: not armed with a Pi powered (a reset would cut its power)\n"
                                f"staircase: proven to level {self.solved_level} (42.68 %); may raise to 462\n"
                                f"cap      : level 462 (45.12 %), from 'strobe cal': where the\n"
                                f"may fire : yes\n"
                                f"cal      : {cal_a:.2f} A -> level {self.solved_level} (42.68 %), confirmation mean {mean_disp:.3f} A, within 5 %.\n"
                            )
                elif line == "strobe live on confirm":
                    self.live_armed = True
                    cal_a_disp = self.last_cal_target_a if self.last_cal_target_a is not None else 9.0
                    live_status = (
                        f"live     : *** ARMED *** for 12 s; idle exit in 288 s\n"
                        f"watchdog : off: not armed with a Pi powered (a reset would cut its power)\n"
                        f"staircase: proven to level {self.solved_level} (42.68 %); may raise to 462\n"
                        f"cap      : level 462 (45.12 %), from 'strobe cal': where the\n"
                        f"may fire : yes\n"
                        f"cal      : {cal_a_disp:.2f} A -> level {self.solved_level} (42.68 %), confirmation mean {cal_a_disp - 0.001:.3f} A, within 5 %.\n"
                    )
                    self.cli_overrides["strobe live"] = live_status
                    self.cli_overrides["strobe"] = (
                        "strobe   : *** LIVE *** -- pulses fire WITH the gate setpoint\n"
                        "rail     : up (state RUNNING)   fault none   pi PRESENT\n"
                        "GPIO27   : SIO output, driven 0, pad 0  -> U5 pulse limiter armed\n"
                        "A7       : GPIO12 ready LED on SIO (on/off); slice 6 belongs to the gate DAC\n"
                        f"gate DAC : level {self.solved_level} of 1024 (42.68 %)   hw compare {self.solved_level}   GPIO28 PWM\n"
                        "engine   : idle   PIO0 SM1 @ 1 MHz, offset 0, DMA ch 1   GPIO25 SIO, pad 0\n"
                        + live_status
                    )
                elif line == "strobe live off":
                    self.live_armed = False
                    off_status = "live     : OFF -- last ended: cli\n"
                    if self.last_cal_target_a is not None:
                        verdict = "within 5 %" if self.last_cal_confirm_ok else "*** NOT within 5 % ***"
                        off_status += (
                            f"cal      : {self.last_cal_target_a:.2f} A -> level {self.solved_level} (42.68 %), "
                            f"confirmation mean {self.last_cal_target_a:.3f} A, {verdict}.\n"
                        )
                    self.cli_overrides["strobe live"] = off_status
                    self.cli_overrides["strobe"] = "strobe   : DRY -- live off\n"
                    self.cli_overrides[line] = "live OFF: gate 0, engine stopped, GPIO25 low. Watchdog now off.\n"
                elif line == "shot cfg clip hybrid":
                    self.clip_mode = "hybrid"
                    self.cli_overrides[line] = "shot cfg updated (runtime-only; not persisted in flash).\n"
                elif line in ("shot cfg mode short", "shot cfg mode lut"):
                    self.pattern_mode = line.split()[-1]
                    self.cli_overrides[line] = "shot cfg updated (use 'cfg save' when quiet to persist).\n"
                elif line.startswith("shot pat short_count "):
                    self.short_count = int(line.split()[-1])
                    self.cli_overrides[line] = f"shot param updated (runtime-only): short_count={self.short_count}\n"
                elif line.startswith("shot pat short_w "):
                    self.short_w = int(line.split()[-1])
                    self.cli_overrides[line] = f"shot param updated (runtime-only): short_w={self.short_w}\n"
                elif line.startswith("shot pat short_spacing_mm "):
                    self.short_spacing_mm = float(line.split()[-1])
                    self.cli_overrides[line] = f"shot param updated (runtime-only): short_spacing_mm={self.short_spacing_mm:.2f}\n"
                elif line.startswith("shot pat piv_period_us "):
                    self.piv_period_us = int(line.split()[-1])
                    self.cli_overrides[line] = f"shot param updated (runtime-only): piv_period_us={self.piv_period_us}\n"
                elif line.startswith("shot pat piv_exposure_mode "):
                    if not self.supports_outdoor_shutter:
                        self.cli_overrides[line] = "ERR: unknown piv param 'piv_exposure_mode'.\n"
                    else:
                        self.exposure_mode = line.split()[-1]
                        self.cli_overrides[line] = f"shot param updated (runtime-only): piv_exposure_mode={self.exposure_mode}\n"
                elif line.startswith("shot pat piv_outdoor_hold_us "):
                    if not self.supports_outdoor_shutter:
                        self.cli_overrides[line] = "ERR: unknown piv param 'piv_outdoor_hold_us'.\n"
                    else:
                        new_hold = int(line.split()[-1])
                        if new_hold > self.outdoor_max_hold0_us:
                            self.cli_overrides[line] = (
                                "REFUSED: piv_outdoor_hold_us exceeds piv_outdoor_max_hold0_us.\n"
                            )
                        else:
                            self.outdoor_hold_us = new_hold
                            self.cli_overrides[line] = (
                                f"shot param updated (runtime-only): piv_outdoor_hold_us={self.outdoor_hold_us}\n"
                            )
                elif line.startswith("shot pat piv_outdoor_max_hold0_us "):
                    if not self.supports_outdoor_shutter:
                        self.cli_overrides[line] = "ERR: unknown piv param 'piv_outdoor_max_hold0_us'.\n"
                    else:
                        new_h0 = int(line.split()[-1])
                        if new_h0 < self.outdoor_hold_us:
                            self.cli_overrides[line] = (
                                "REFUSED: piv_outdoor_max_hold0_us below piv_outdoor_hold_us.\n"
                            )
                        else:
                            self.outdoor_max_hold0_us = new_h0
                            self.cli_overrides[line] = (
                                f"shot param updated (runtime-only): piv_outdoor_max_hold0_us={self.outdoor_max_hold0_us}\n"
                            )
                elif line.startswith("shot probe "):
                    if self.probe_rate_limit_wait_ms is not None:
                        self.cli_overrides[line] = (
                            "REFUSED: probe rate-limited (min 1500 ms interval) "
                            f"(wait {self.probe_rate_limit_wait_ms} ms).\n"
                        )
                    else:
                        self.cli_overrides[line] = "shot probe accepted; poll shot-last for the result.\n"
                elif line == "shot mic off":
                    self.mic_mode = "off"
                    self.cli_overrides[line] = "shot mic updated (runtime-only): off\n"
                elif line == "shot mic log":
                    self.mic_mode = "log"
                    self.cli_overrides[line] = "shot mic updated (runtime-only): log  thresh=120/3x/1500us\n"
                elif line.startswith("shot mic only "):
                    pat = line.split()[-1]
                    if pat == "custom" and not self.custom_widths:
                        self.cli_overrides[line] = "REFUSED: custom profile empty/invalid; set 'shot pat custom ...' first.\n"
                    else:
                        self.mic_mode = "only"
                        self.mic_pat = pat
                        self.cli_overrides[line] = f"shot mic updated (runtime-only): only({pat},beam=off)  thresh=120/6x/4000us\n"
                elif line.startswith("shot mic thresh "):
                    self.cli_overrides[line] = f"shot mic updated (runtime-only): {self._mic_field()}\n"
                elif line.startswith("detect path "):
                    self.detect_path_mm = float(line.split()[-1])
                    self.cli_overrides[line] = f"beam path <- {self.detect_path_mm:.2f} mm\n"
                elif line.startswith("shot pat gaps "):
                    if line == "shot pat gaps default":
                        self.gaps_mm = [54.0, 60.0, 96.0, 58.0, 82.0, 64.0, 90.0, 56.0, 76.0]
                    else:
                        self.gaps_mm = [float(tok) for tok in line.split()[3:]]
                    self.cli_overrides[line] = "gaps(%d)  : %s mm\n" % (
                        len(self.gaps_mm),
                        " ".join(f"{g:.1f}" for g in self.gaps_mm),
                    )
                elif line.startswith("shot pat custom "):
                    toks = line.split()[3:]
                    if toks == ["clear"]:
                        self.custom_rises.clear()
                        self.custom_widths.clear()
                        self.cli_overrides[line] = "custom profile cleared.\n"
                    elif toks and toks[0] == "add":
                        vals = [int(x) for x in toks[1:]]
                        for i in range(0, len(vals), 2):
                            gap, w = vals[i], vals[i + 1]
                            next_r = self.custom_rises[-1] + self.custom_widths[-1] + gap
                            self.custom_rises.append(next_r)
                            self.custom_widths.append(w)
                        self.cli_overrides[line] = self._custom_summary()
                    else:
                        vals = [int(x) for x in toks]
                        self.custom_rises = [0]
                        self.custom_widths = [vals[0]]
                        for i in range(1, len(vals), 2):
                            gap, w = vals[i], vals[i + 1]
                            next_r = self.custom_rises[-1] + self.custom_widths[-1] + gap
                            self.custom_rises.append(next_r)
                            self.custom_widths.append(w)
                        self.cli_overrides[line] = self._custom_summary()
                elif line == "shot arm":
                    if self.mic_mode == "only" and self.beam_on:
                        self.cli_overrides[line] = "REFUSED: cannot arm dry shot (beam=1).\n"
                    elif self.mic_mode == "only":
                        self.cli_overrides[line] = "shot SETTLING (dry only, mic warmup, detection beam OFF).\n"
                    else:
                        self.cli_overrides[line] = "shot ARMED (dry only, hand RH, mode lut).\n"
                elif line == "shot arm live":
                    if self.mic_mode == "only":
                        if self.beam_on:
                            self.cli_overrides[line] = "REFUSED: cannot arm live shot (beam=1).\n"
                        else:
                            self.cli_overrides[line] = "shot SETTLING (LIVE, mic warmup, detection beam OFF).\n"
                    else:
                        self.cli_overrides[line] = (
                            f"shot SETTLING (LIVE, 500 ms HPF_TRACK settle -> armed track, gate level {self.solved_level}, hand RH, mode lut).\n"
                        )
                self._sync_dynamic_cli_overrides()
        if f.type == pl.CAPS:
            self._reply(
                f.type,
                f.seq,
                struct.pack(
                    pl.CAPS_FMT,
                    0,
                    self.ext_version,
                    self.cap_flags,
                    self.boot_session_id,
                    self.version,
                    16,
                    1000,
                    15000,
                    20000,
                    30000,
                    60000,
                ),
            )
            return
        if f.type == pl.SUP_STATUS:
            self.uptime_ms += 25
            if self.sup_state == 4 and not (self.auth_flags & 0x80) and not self.cancel_never_safe_off:
                self.cancel_polls_seen += 1
                if self.cancel_polls_seen >= self.cancel_delay_polls:
                    self.auth_flags |= 0x80
                    self.hw_state_flags &= ~0x0098
                    self.beam_applied_duty_pm = 0
            self._reply(f.type, f.seq, struct.pack("<B", 0) + self._encode_sup_status_body())
            return
        if f.type == pl.SUP_CTL:
            subop = f.payload[0]
            ext_ver = f.payload[1]
            self.uptime_ms += 5
            if ext_ver != 1:
                self._reply(f.type, f.seq, struct.pack("<BB", 0x81, 2) + self._encode_sup_status_body())
                return
            if subop == pl.SUP_OP_BEGIN:
                _, _, skind, tmode, _mpat, _rflags, boot_id, lease_ms, cal_ms, confirm_ms, ttl_ms = struct.unpack_from(
                    pl.SUP_BEGIN_FMT, f.payload
                )
                if boot_id != self.boot_session_id:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x84, 2) + self._encode_sup_status_body())
                    return
                if tmode > 3 or (tmode == 3 and not (self.cap_flags & 0x08)):
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x82, 2) + self._encode_sup_status_body())
                    return
                if self.sup_state in (1, 2, 3):
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x83, 2) + self._encode_sup_status_body())
                    return
                self.attempt_gen += 1
                self.sup_session_id = 100 + self.attempt_gen
                self.sup_kind = skind
                self.req_trigger_mode = tmode
                self.terminal_reason = 0
                self.lease_rem_ms = lease_ms
                self.ttl_rem_ms = ttl_ms
                if skind == 1:  # DRY_ONCE -> WAIT_CONFIRM
                    self.sup_state = 2
                    self.phase_rem_ms = confirm_ms
                    self.auth_nonce = 0xCAFE1000 + self.attempt_gen
                    self.auth_flags = 0x80 | 0x02  # CONFIRM_PENDING + SAFE_OFF_PROVEN
                else:  # LIVE_ONCE -> CALIBRATING
                    self.sup_state = 1
                    self.phase_rem_ms = cal_ms
                    self.auth_nonce = 0
                    self.auth_flags = 0x80
                self._reply(f.type, f.seq, struct.pack("<BB", 0, 0) + self._encode_sup_status_body())
                return
            if subop == pl.SUP_OP_CAL_DONE:
                _, _, boot_id, sup_id = struct.unpack_from(pl.SUP_SIMPLE_FMT, f.payload)
                if boot_id != self.boot_session_id:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x84, 2) + self._encode_sup_status_body())
                    return
                if sup_id != self.sup_session_id or self.sup_state != 1:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x8D, 2) + self._encode_sup_status_body())
                    return
                self.sup_state = 2  # WAIT_CONFIRM
                self.auth_nonce = 0xCAFE2000 + self.attempt_gen
                self.auth_flags = 0x80 | 0x01 | 0x02  # CAL_PROVEN | CONFIRM_PENDING | SAFE_OFF_PROVEN
                self.hw_state_flags |= 0x0008  # manual LIVE calibrated
                self.auth_flags &= ~0x80
                self._reply(f.type, f.seq, struct.pack("<BB", 0, 0) + self._encode_sup_status_body())
                return
            if subop == pl.SUP_OP_CONFIRM:
                _, _, tmode, rlive, boot_id, sup_id, nonce, exp_duty_pm, _pm, _mp = struct.unpack_from(
                    pl.SUP_CONFIRM_FMT, f.payload
                )
                if boot_id != self.boot_session_id:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x84, 2) + self._encode_sup_status_body())
                    return
                if sup_id != self.sup_session_id or self.sup_state != 2:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x8D, 2) + self._encode_sup_status_body())
                    return
                if nonce in self.used_nonces or nonce != self.auth_nonce:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x88, 2) + self._encode_sup_status_body())
                    return
                if tmode == 3 and exp_duty_pm != 0:
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x89, 2) + self._encode_sup_status_body())
                    return
                self.used_nonces.add(nonce)
                self.auth_nonce = 0
                self.sup_state = 3  # AUTHORIZED
                self.auth_flags = 0x01 | 0x04 | 0x08  # CAL_PROVEN | AUTH_ACTIVE | AUTH_CONSUMED
                if rlive:
                    self.hw_state_flags |= 0x0008
                self._reply(f.type, f.seq, struct.pack("<BB", 0, 0) + self._encode_sup_status_body())
                return
            if subop == pl.SUP_OP_HEARTBEAT:
                _, _, boot_id, sup_id = struct.unpack_from(pl.SUP_SIMPLE_FMT, f.payload)
                if boot_id != self.boot_session_id or sup_id != self.sup_session_id or self.sup_state not in (1, 2, 3):
                    self._reply(f.type, f.seq, struct.pack("<BB", 0x8D, 2) + self._encode_sup_status_body())
                    return
                self.sup_heartbeat_calls += 1
                self.lease_rem_ms = 5000
                self._reply(f.type, f.seq, struct.pack("<BB", 0, 0) + self._encode_sup_status_body())
                return
            if subop == pl.SUP_OP_CANCEL:
                _, _, boot_id, sup_id = struct.unpack_from(pl.SUP_SIMPLE_FMT, f.payload)
                self.sup_cancel_calls.append((boot_id, sup_id))
                was_active = self.sup_state in (1, 2, 3)
                self.sup_state = 4  # TERMINAL
                self.terminal_reason = 5  # CANCELLED_BY_OWNER
                self.lease_rem_ms = 0
                self.phase_rem_ms = 0
                self.ttl_rem_ms = 0
                self.auth_nonce = 0
                self.cancel_polls_seen = 0
                if self.cancel_never_safe_off or self.cancel_delay_polls > 0:
                    self.auth_flags &= ~0x80
                else:
                    self.auth_flags = 0x81
                    self.hw_state_flags &= ~0x0098
                    self.beam_applied_duty_pm = 0
                outcome = 0 if was_active else 1  # ACCEPTED vs COMPLETED_IDEMPOTENT
                self._reply(f.type, f.seq, struct.pack("<BB", 0, outcome) + self._encode_sup_status_body())
                return
            self._reply(f.type, f.seq, struct.pack("<BB", 0x82, 2) + self._encode_sup_status_body())
            return
        if f.type == pl.SHOT_EXT:
            if self.shot_ext_payload is not None:
                self._reply(f.type, f.seq, self.shot_ext_payload)
            else:
                self._reply(
                    f.type,
                    f.seq,
                    struct.pack(
                        pl.SHOT_EXT_FMT,
                        0, 1, self.boot_session_id, self.sup_session_id, self.attempt_gen,
                        0, 0, 0xFF, 0, 0, 0, 0xFFFF, 0xFF, 0, 0, 0, 0,
                        0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFFFFFF,
                        0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
                        0, 0, 0, 0, 0, 0xFF, 0, 0,
                    ),
                )
            return
        if f.type == pl.SHOT_FRAMES:
            if not (self.cap_flags & pl.CAP_F_MULTI_FRAME):
                self._reply(f.type, f.seq, bytes([pl.E_LINK_UNKNOWN]))
                return
            if self.shot_frames_payload is not None:
                self._reply(f.type, f.seq, self.shot_frames_payload)
            else:
                self._reply(
                    f.type,
                    f.seq,
                    struct.pack(
                        pl.SHOT_FRAMES_FMT,
                        0, 1, self.boot_session_id, 0, 0, 0, 0, 0,
                        0, 0, b"\x00" * 8, 0, 0, pl.SHOT_FRAMES_NO_BG,
                        0, 0, 0, 0, 0, 0,
                    ),
                )
            return
        super()._handle(f)


class TestFirmwareV174AdditiveOpcodes(unittest.TestCase):
    """Step 3: Firmware 1.74 (0x07..0x0A) discovery, provenance join, supervised control & 1.73 backward compat."""

    def setUp(self) -> None:
        self.cam = PeerIdentity(101, 101, 201, PeerRole.CAM, conn_id=31)
        self.web = PeerIdentity(102, 102, 202, PeerRole.WEB, conn_id=32)

    def test_v174_embedded_and_disk_golden_fixtures_decode_exact(self) -> None:
        import json

        class _PayloadPort:
            def __init__(self, expected_type: int, payload: bytes) -> None:
                self.expected_type = expected_type
                self.payload = payload
                self.rx = bytearray()

            def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
                dec = pl.Decoder()
                for b in data:
                    fr = dec.push(b, 0.0)
                    if fr is not None:
                        assert fr.type == self.expected_type
                        self.rx.extend(pl.encode(fr.type | pl.RESPONSE, fr.seq, self.payload))
                return len(data)

            def read(self, timeout: float) -> bytes:
                out = bytes(self.rx)
                self.rx.clear()
                return out

            def close(self) -> None:
                pass

        # 1) Embedded golden vectors verbatim from Hardware/firmware/pi/tests/fixtures/golden_fixtures_v1.74.json
        caps_hex = "0001003f00000001c0175a4a00010010e803983a204e00003075000060ea0000"
        c = pl.Link(_PayloadPort(pl.CAPS, bytes.fromhex(caps_hex))).caps()
        self.assertEqual((c["ext_version"], c["cap_flags"], c["boot_session_id"], pl.vstr(c["fw_version"])),
                         (1, 0x3F, 0x5A17C001, "1.74"))

        # Fixture 03: genuine beam-off MIC_ONLY T1-A 13-pulse CUSTOM
        f3_rep_hex = (
            "000300000030370200080105000480000000000000000000000000000000000000000000ff00e9000000000000000d00"
            "0000000a003423340300000a0034235e0600000a003423820a00000a003423320f00000a0034230c1700000a003423ee"
            "2000000a0034230a2800000a003423383100000a003423584300000a003423b45000000a003423e46b00000a0034232c"
            "8800000a00ffff"
        )
        f3_mic_hex = "000300000013060108c80526007800d2000000"
        f3_ext_hex = "000101c0175a67000000030000000300000030370200030306ffffff0c060002e809fa00000000008c000c37020012000000d2000000cd0000007a000000ff0f00100d0c01000400"
        sr3 = pl.Link(_PayloadPort(pl.SHOT_REPORT, bytes.fromhex(f3_rep_hex))).shot_report()
        self.assertEqual(len(sr3["pulses"]), 13)
        self.assertEqual(sr3["pulses"][-1]["t_rise_us"], 34860)
        self.assertEqual(sr3["pulses"][-1]["peak_ma"], pl.SHOT_PEAK_UNWATCHED)
        self.assertFalse(sr3["mic_backup"])
        sm3 = pl.Link(_PayloadPort(pl.SHOT_MIC, bytes.fromhex(f3_mic_hex))).shot_mic()
        self.assertEqual(sm3["backup_pat"], "custom")
        self.assertTrue(sm3["mic_only"])
        self.assertFalse(sm3["mic_backup"])
        se3 = pl.Link(_PayloadPort(pl.SHOT_EXT, bytes.fromhex(f3_ext_hex))).shot_ext()
        self.assertEqual(se3["trigger_source_name"], "mic_only")
        self.assertIsNone(se3["sat_samples_truthful"])
        self.assertEqual((se3["arm_beam_cfg_duty_pm"], se3["arm_beam_applied_duty_pm"], se3["trig_beam_applied_duty_pm"]), (250, 0, 0))
        self.assertEqual((se3["watched_pulse_mask"], se3["unwatched_pulse_mask"]), (0x0FFF, 0x1000))

        # Fixture 05a & 05b: missing sat sentinel is None (NOT 0!) vs observed_clipped=1159
        f5a_ext = "000101c0175a680000000400000005000000d078020000010100ffff00040601c709fa00fa00fa00ffffffffffff280a000058000000dc000000ffffffffff000000080800000000"
        f5b_ext = "000101c0175a69000000050000000600000098ab020000010102870400040501c70dfa00fa00fa00ffffffffffff320a000048000000d7000000ffffffffff000000080800000000"
        se5a = pl.Link(_PayloadPort(pl.SHOT_EXT, bytes.fromhex(f5a_ext))).shot_ext()
        se5b = pl.Link(_PayloadPort(pl.SHOT_EXT, bytes.fromhex(f5b_ext))).shot_ext()
        self.assertEqual(se5a["sat_history_name"], "unknown")
        self.assertIsNone(se5a["sat_samples_truthful"])
        self.assertEqual(se5b["sat_history_name"], "observed_clipped")
        self.assertEqual(se5b["sat_samples_truthful"], 1159)

        # Fixture 06a & 08a & 10
        f6a_1 = "00000101c0175a6a0000000600000004020305890700030000010100000000fa000000a8d202000000000000000000000000000000000000000000"
        f6a_2 = "00010101c0175a6a0000000600000004020305890700030000010100000000fa000000bcd202000000000000000000000000000000000000000000"
        f8a = "88020101c0175a670000000300000004020301990700030000000100000000fa000000943702000000000000000000000000000300000000000000"
        f10 = "000101c0175a670000000300000004020301990700030000000100000000fa0000005c3802000000000000000000000000000300000000000000"
        c6_1 = pl.Link(_PayloadPort(pl.SUP_CTL, bytes.fromhex(f6a_1))).sup_cancel(0x5A17C001, 106)
        c6_2 = pl.Link(_PayloadPort(pl.SUP_CTL, bytes.fromhex(f6a_2))).sup_cancel(0x5A17C001, 106)
        r8 = pl.Link(_PayloadPort(pl.SUP_CTL, bytes.fromhex(f8a))).sup_confirm(3, 1, 0x5A17C001, 103, 0xCAFE1003, 0, 0xFF, 6)
        s10 = pl.Link(_PayloadPort(pl.SUP_STATUS, bytes.fromhex(f10))).sup_status()
        self.assertEqual((c6_1["action_outcome_name"], c6_1["safe_off_proven"]), ("ACCEPTED", True))
        self.assertEqual((c6_2["action_outcome_name"], c6_2["safe_off_proven"]), ("COMPLETED_IDEMPOTENT", True))
        self.assertEqual((r8["status_name"], r8["action_outcome_name"]), ("SUP_E_DUPLICATE_AUTH", "REFUSED"))
        self.assertEqual((s10["sup_state_name"], s10["safe_off_proven"]), ("TERMINAL", True))

        # 2) Full 42-frame disk golden walk when Firmware checkout is present
        repo_root = pathlib.Path(__file__).resolve().parents[4]
        golden = repo_root / "Hardware" / "firmware" / "pi" / "tests" / "fixtures" / "golden_fixtures_v1.74.json"
        if golden.is_file():
            doc = json.loads(golden.read_text(encoding="utf-8"))
            seen_frames = 0

            def _walk(node):
                nonlocal seen_frames
                if isinstance(node, dict):
                    if "frame_hex" in node and "payload_hex" in node:
                        seen_frames += 1
                        dec = pl.Decoder()
                        fr = None
                        for b in bytes.fromhex(node["frame_hex"]):
                            fr = dec.push(b, 0.0)
                        self.assertIsNotNone(fr)
                        self.assertEqual(fr.payload, bytes.fromhex(node["payload_hex"]))
                    for v in node.values():
                        _walk(v)
                elif isinstance(node, list):
                    for v in node:
                        _walk(v)

            _walk(doc)
            self.assertEqual(seen_frames, 42)

    def test_pre174_firmware_173_fails_closed_for_0x07_0x0a(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            b173 = SingleShotPort()
            core = BoardDaemonCore(lambda: pl.Link(b173, timeout=0.02, tries=2), pathlib.Path(td) / "v173")
            conn = core.connect_and_reconcile()
            caps = conn["capabilities"]
            self.assertEqual(caps["fw_version_str"], "1.73")
            self.assertFalse(caps["caps_discovered"])
            self.assertFalse(caps["supervised_oneshot_v174"])
            self.assertFalse(caps["mic_only_beam_off"])
            self.assertFalse(caps["shot_ext_evidence"])
            st = core.handle_request(self.web, {"op": "get_status"})["data"]
            self.assertIsNone(st["sup_status"])

            # Every 1.74-only RPC fails closed with CAPABILITY_UNAVAILABLE on 1.73
            self.assertEqual(core.handle_request(self.web, {"op": "get_sup_status"})["error"], "CAPABILITY_UNAVAILABLE")
            self.assertEqual(core.handle_request(self.web, {"op": "get_shot_ext"})["error"], "CAPABILITY_UNAVAILABLE")
            self.assertEqual(core.handle_request(self.web, {"op": "sup_cancel"})["error"], "CAPABILITY_UNAVAILABLE")

            lid = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            sb = core.handle_request(
                self.cam,
                {"op": "sup_begin", "params": {"sup_kind": 2, "req_trigger_mode": 3}},
            )
            self.assertFalse(sb["ok"])
            self.assertEqual(sb["error"], "CAPABILITY_UNAVAILABLE")
            self.assertEqual(b173.executed_commands, [])  # NEVER silently sent `shot mic backup`!
            self.assertTrue(core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": lid}})["ok"])

    def test_v174_discovery_stale_status_and_shot_ext_join_checks(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            b174 = V174FakeBoardPort()
            b174.shot_report_payload = bytes.fromhex(
                "000300000030370200080105000480000000000000000000000000000000000000000000ff00e9000000000000000d00"
                "0000000a003423340300000a0034235e0600000a003423820a00000a003423320f00000a0034230c1700000a003423ee"
                "2000000a0034230a2800000a003423383100000a003423584300000a003423b45000000a003423e46b00000a0034232c"
                "8800000a00ffff"
            )
            b174.shot_mic_payload = bytes.fromhex("000300000013060108c80526007800d2000000")
            b174.shot_ext_payload = bytes.fromhex(
                "000101c0175a67000000030000000300000030370200030306ffffff0c060002e809fa00000000008c000c37020012000000d2000000cd0000007a000000ff0f00100d0c01000400"
            )
            core = BoardDaemonCore(lambda: pl.Link(b174, timeout=0.02, tries=2), pathlib.Path(td) / "v174")
            conn = core.connect_and_reconcile()
            caps = conn["capabilities"]
            self.assertTrue(caps["caps_discovered"])
            self.assertEqual(caps["cap_flags"], 0x3F)
            self.assertEqual(caps["boot_session_id"], 0x5A17C001)
            self.assertTrue(caps["supervised_oneshot_v174"])
            self.assertTrue(caps["mic_only_beam_off"])
            self.assertTrue(caps["shot_ext_evidence"])

            fresh_st = core.handle_request(self.web, {"op": "get_status", "params": {"fresh": True}})["data"]
            self.assertIsNotNone(fresh_st["sup_status"])
            stale_st = core.handle_request(self.web, {"op": "get_status", "params": {"fresh": False}})["data"]
            self.assertIsNone(stale_st["sup_status"])

            # Correlation match attaches shot_ext + mic
            rep_ok = core.handle_request(self.cam, {"op": "get_shot_report"})["data"]
            self.assertIn("shot_ext", rep_ok)
            self.assertIn("mic", rep_ok)
            self.assertEqual(rep_ok["shot_ext"]["profile_executed"], 6)
            self.assertEqual(rep_ok["mic"]["backup_pat"], "custom")
            self.assertTrue(rep_ok["mic"]["mic_only"])

            # Correlation mismatch omits shot_ext and records shot_ext_join_error (seq/t_ms/boot/n_pulses)
            b174.shot_ext_payload = bytes.fromhex(
                "000101c0175a680000000400000005000000d078020000010100ffff00040601c709fa00fa00fa00ffffffffffff280a000058000000dc000000ffffffffff000000080800000000"
            )
            rep_mm = core.handle_request(self.cam, {"op": "get_shot_report"})["data"]
            self.assertNotIn("shot_ext", rep_mm)
            self.assertIn("shot_ext_join_error", rep_mm)

    def test_v174_supervised_lifecycle_mic_only_and_cancel_postconditions(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            # 1) LIVE_ONCE MIC_ONLY full handshake + single-use nonce + delayed SAFE_OFF_PROVEN polling
            b174 = V174FakeBoardPort(cancel_delay_polls=2)
            sleeps: list[float] = []
            core = BoardDaemonCore(
                lambda: pl.Link(b174, timeout=0.02, tries=2),
                pathlib.Path(td) / "life",
                sleep_fn=sleeps.append,
            )
            core.connect_and_reconcile()
            lid = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]

            beg = core.handle_request(
                self.cam,
                {
                    "op": "sup_begin",
                    "params": {
                        "sup_kind": 2,
                        "req_trigger_mode": 3,
                        "req_mic_pat": 6,
                        "owner_lease_ms": 5000,
                        "cal_timeout_ms": 15000,
                        "confirm_timeout_ms": 15000,
                        "session_ttl_ms": 45000,
                    },
                },
            )
            self.assertTrue(beg["ok"], beg)
            sup_id = beg["data"]["sup_session_id"]

            # Heartbeat works only during active session
            hb = core.handle_request(self.cam, {"op": "sup_heartbeat", "params": {"sup_session_id": sup_id}})
            self.assertTrue(hb["ok"], hb)
            self.assertEqual(b174.sup_heartbeat_calls, 1)

            cd = core.handle_request(self.cam, {"op": "sup_cal_done", "params": {"sup_session_id": sup_id}})
            self.assertTrue(cd["ok"], cd)
            nonce = cd["data"]["auth_nonce"]
            self.assertGreater(nonce, 0)

            # MIC_ONLY rejects nonzero expected_beam_duty_pm fail-closed
            bad_duty = core.handle_request(
                self.cam,
                {
                    "op": "sup_confirm",
                    "params": {
                        "sup_session_id": sup_id,
                        "req_trigger_mode": 3,
                        "req_live": 1,
                        "auth_nonce": nonce,
                        "expected_beam_duty_pm": 150,
                        "confirm_one_shot": True,
                    },
                },
            )
            self.assertFalse(bad_duty["ok"])
            self.assertEqual(bad_duty["error"], "INVALID_PARAMS")

            cf = core.handle_request(
                self.cam,
                {
                    "op": "sup_confirm",
                    "params": {
                        "sup_session_id": sup_id,
                        "req_trigger_mode": 3,
                        "req_live": 1,
                        "auth_nonce": nonce,
                        "expected_beam_duty_pm": 0,
                        "req_mic_pat": 6,
                        "confirm_one_shot": True,
                    },
                },
            )
            self.assertTrue(cf["ok"], cf)
            self.assertEqual(cf["data"]["sup_state_name"], "AUTHORIZED")

            # Nonce replay refuses fail-closed
            replay = core.handle_request(
                self.cam,
                {
                    "op": "sup_confirm",
                    "params": {
                        "sup_session_id": sup_id,
                        "req_trigger_mode": 3,
                        "req_live": 1,
                        "auth_nonce": nonce,
                        "expected_beam_duty_pm": 0,
                        "req_mic_pat": 6,
                        "confirm_one_shot": True,
                    },
                },
            )
            self.assertFalse(replay["ok"])

            # sup_cancel polls across DAC_SETTLE_MS until SAFE_OFF_PROVEN == True
            can = core.handle_request(self.web, {"op": "sup_cancel"})
            self.assertTrue(can["ok"], can)
            self.assertTrue(can["data"]["safe_off_verified"])
            self.assertTrue(can["data"]["final_status"]["safe_off_proven"])
            self.assertGreaterEqual(len(sleeps), 2)
            self.assertFalse(core.leases.reconcile_required)
            self.assertTrue(core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": lid}})["ok"])

        # 2) COMPLETED_IDEMPOTENT / TERMINAL with safe_off_proven=False MUST fail closed!
        with tempfile.TemporaryDirectory() as td2:
            bad_port = V174FakeBoardPort(cancel_never_safe_off=True)
            core2 = BoardDaemonCore(
                lambda: pl.Link(bad_port, timeout=0.02, tries=2),
                pathlib.Path(td2) / "unsafe",
                sleep_fn=lambda _s: None,
            )
            core2.connect_and_reconcile()
            can_bad = core2.handle_request(self.web, {"op": "sup_cancel"})
            self.assertFalse(can_bad["ok"])
            self.assertEqual(can_bad["error"], "SAFE_OFF_UNVERIFIED")
            self.assertEqual(can_bad["data"]["action_outcome_name"], "COMPLETED_IDEMPOTENT")
            self.assertTrue(core2.leases.reconcile_required)

        # 3) Missing CAP_F_MIC_ONLY_BEAM_OFF refuses MIC_ONLY without falling back
        with tempfile.TemporaryDirectory() as td3:
            no_mic = V174FakeBoardPort(cap_flags=0x17)  # omits b3 MIC_ONLY_BEAM_OFF
            core3 = BoardDaemonCore(lambda: pl.Link(no_mic, timeout=0.02, tries=2), pathlib.Path(td3) / "nomic")
            core3.connect_and_reconcile()
            core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            ref = core3.handle_request(self.cam, {"op": "sup_begin", "params": {"sup_kind": 1, "req_trigger_mode": 3}})
            self.assertFalse(ref["ok"])
            self.assertEqual(ref["error"], "CAPABILITY_UNAVAILABLE")

    def test_v174_combined_enospc_and_eio_tears_down_active_sup_session(self) -> None:
        class _ProxyPort:
            def __init__(self, mcu: V174FakeBoardPort, *, read_fn=None) -> None:
                self.mcu = mcu
                self._read_fn = read_fn

            def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
                return self.mcu.write(data, timeout, stop)

            def read(self, timeout: float) -> bytes:
                if self._read_fn is not None:
                    return self._read_fn(self.mcu, timeout)
                return self.mcu.read(timeout)

            def close(self) -> None:
                return None

        with tempfile.TemporaryDirectory() as td:
            mcu = V174FakeBoardPort()
            p1_dead = [False]
            p1 = _ProxyPort(
                mcu,
                read_fn=lambda m, t: (_ for _ in ()).throw(OSError(errno.EIO, "serial EIO")) if p1_dead[0] else m.read(t),
            )
            p2 = _ProxyPort(mcu)
            ports = [p1, p2]
            opened = [0]

            def fac():
                opened[0] += 1
                return pl.Link(ports.pop(0), timeout=0.02, tries=2)

            core = BoardDaemonCore(fac, pathlib.Path(td) / "eio", sleep_fn=lambda _s: None)
            core.connect_and_reconcile()
            core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            beg = core.handle_request(self.cam, {"op": "sup_begin", "params": {"sup_kind": 1, "req_trigger_mode": 3}})
            self.assertTrue(beg["ok"], beg)
            self.assertEqual(mcu.sup_state, 2)  # WAIT_CONFIRM

            p1_dead[0] = True
            with patch.object(
                daemon_mod,
                "atomic_write_json",
                side_effect=OSError(errno.ENOSPC, "No space left on device"),
            ):
                core.on_client_disconnect(self.cam)

            self.assertEqual(opened[0], 2)
            self.assertTrue(mcu.sup_cancel_calls)
            self.assertEqual(mcu.sup_state, 4)  # TERMINAL
            self.assertTrue(bool(mcu.auth_flags & 0x80))

    def test_v174_configure_mic_only_t1a_and_beam_off_arming(self) -> None:
        # 1) Pre-1.74 refuses configure_mic_only fail-closed with CAPABILITY_UNAVAILABLE.
        with tempfile.TemporaryDirectory() as td0:
            port73 = FakeBoardPort(proto=5, version=(1 << 16) | 73, partitioned=True)
            port73.cli_overrides.update(
                {"strobe live": "live     : OFF\n", "shot": "shot state : IDLE (dry)\n", "beam": "beam     : off\n"}
            )
            core73 = BoardDaemonCore(lambda: pl.Link(port73, timeout=0.02, tries=2), pathlib.Path(td0) / "73")
            core73.connect_and_reconcile()
            lid73 = core73.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})[
                "data"
            ]["lease_id"]
            ref = core73.handle_request(
                self.web,
                {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "t1_a"}},
            )
            self.assertFalse(ref["ok"])
            self.assertEqual(ref["error"], "CAPABILITY_UNAVAILABLE")
            core73.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": lid73}})

        # 2) Firmware 1.74 loads exact T1-A custom profile, keeps DRY beam OFF, and accepts LIVE_ONCE MIC_ONLY ack.
        with tempfile.TemporaryDirectory() as td1:
            b174 = V174FakeBoardPort()
            core = BoardDaemonCore(
                lambda: pl.Link(b174, timeout=0.02, tries=2),
                pathlib.Path(td1) / "174",
                beam_duty_pct=15,
            )
            core.connect_and_reconcile()

            sup_lid = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})[
                "data"
            ]["lease_id"]
            bad_preset = core.handle_request(
                self.web,
                {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "unknown"}},
            )
            self.assertFalse(bad_preset["ok"])
            self.assertEqual(bad_preset["error"], "INVALID_PARAMS")

            bad_order = core.handle_request(
                self.web,
                {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "t1_a", "mic_snr_mult": 6}},
            )
            self.assertFalse(bad_order["ok"])
            self.assertEqual(bad_order["error"], "INVALID_PARAMS")

            res_mic = core.handle_request(
                self.web,
                {
                    "op": "configure_mic_only",
                    "params": {"confirm_mic_only": True, "preset": "t1_a", "mic_min_dev": 90, "mic_snr_mult": 6},
                },
            )
            self.assertTrue(res_mic["ok"], res_mic)
            self.assertTrue(res_mic["data"]["beam_off"])
            self.assertEqual(res_mic["data"]["pattern"], "custom")
            self.assertEqual(len(b174.custom_widths), 13)
            self.assertEqual(b174.custom_rises[-1], 34860)
            self.assertIn("shot pat custom 10 810 10 800 10 1050 10 1190 10 2000 10", b174.executed_commands)
            self.assertIn("shot pat custom add 2520 10 1810 10 2340 10 4630 10", b174.executed_commands)
            self.assertIn("shot pat custom add 3410 10 6950 10 7230 10", b174.executed_commands)
            self.assertIn("shot mic only custom", b174.executed_commands)
            self.assertIn("shot mic thresh 90 6", b174.executed_commands)

            # SW-4: Verify t1_a_20us (13 x 20 us, identical rise times, span=34880 us, all CLI lines < 96 chars)
            b174.executed_commands.clear()
            res_mic20 = core.handle_request(
                self.web,
                {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "t1_a_20us"}},
            )
            self.assertTrue(res_mic20["ok"], res_mic20)
            self.assertTrue(res_mic20["data"]["beam_off"])
            self.assertEqual(res_mic20["data"]["preset"], "t1_a_20us")
            self.assertEqual(res_mic20["data"]["pattern"], "custom")
            self.assertEqual(len(b174.custom_widths), 13)
            self.assertTrue(all(w == 20 for w in b174.custom_widths), b174.custom_widths)
            self.assertEqual(
                b174.custom_rises,
                [0, 820, 1630, 2690, 3890, 5900, 8430, 10250, 12600, 17240, 20660, 27620, 34860],
            )
            expected_20us_cmds = (
                "shot pat custom 20 800 20 790 20 1040 20 1180 20 1990 20",
                "shot pat custom add 2510 20 1800 20 2330 20 4620 20",
                "shot pat custom add 3400 20 6940 20 7220 20",
            )
            for cmd in expected_20us_cmds:
                self.assertLess(len(cmd), 96)
                self.assertIn(cmd, b174.executed_commands)
            self.assertIn("count=13 span=34880 us", res_mic20["data"]["custom_output"])
            self.assertIn("34860(20)", res_mic20["data"]["custom_output"])
            # Same count, span and last pulse, wrong interior pulse: not the requested pattern.
            original_summary = b174._custom_summary
            b174._custom_summary = lambda: original_summary().replace("8430(20)", "8440(20)")
            try:
                bad_readback = core.handle_request(
                    self.web,
                    {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "t1_a_20us"}},
                )
                self.assertEqual(bad_readback.get("error"), "PILOT_UNVERIFIED")
            finally:
                b174._custom_summary = original_summary

            # SW-4: Verify pitrac_link.show_shot_last prints '>28 ms' (not stale '>30 ms') for unwatched pulses.
            import io
            from types import SimpleNamespace
            from unittest.mock import patch as _patch

            fake_report = {
                "seq": 5, "test": False, "probe": False, "mic_backup": False, "end_name": "FIRED",
                "t_ms": 1000, "cmp_transit_us": 500, "adc_transit_ns": 500000, "adc_peak": 3000,
                "adc_baseline": 50, "adc_sat_samples": 0, "quality": 0, "speed_mps": 35.0,
                "speed_valid": True, "hand": "RH", "pattern_mode": "short", "lut_bin": None,
                "lut_flags": 0, "used_fallback": False, "interval_uncertain": False,
                "first_delay_us": 0, "late": False, "t_cam_ns": 100000, "live": True,
                "pulses": [
                    {"t_rise_us": 0, "width_us": 20, "peak_ma": 9000},
                    {"t_rise_us": 34860, "width_us": 20, "peak_ma": pl.SHOT_PEAK_UNWATCHED},
                ],
            }
            fake_link = SimpleNamespace(shot_report=lambda stop=None: fake_report)
            buf = io.StringIO()
            with _patch.object(pl, "decide", lambda code: None), _patch.object(pl, "_out", lambda s: buf.write(s + "\n")):
                pl.show_shot_last(fake_link, SimpleNamespace(json=False))
            rendered = buf.getvalue()
            self.assertIn("peak=unwatched (>28 ms)", rendered)
            self.assertNotIn(">30 ms", rendered)

            # Configure optical pilot with T1-OPT gaps preset as well
            res_opt = core.handle_request(
                self.web,
                {
                    "op": "configure_optical_pilot",
                    "params": {"confirm_optical_pilot": True, "path_hundredths_mm": 4079, "gaps_preset": "t1_opt"},
                },
            )
            self.assertTrue(res_opt["ok"], res_opt)
            self.assertEqual(b174.gaps_mm, [40.0, 58.0, 58.0, 58.0])

            # Switch back to T1-A MIC_ONLY before testing DRY + LIVE_ONCE arming
            res_mic2 = core.handle_request(
                self.web,
                {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "t1_a"}},
            )
            self.assertTrue(res_mic2["ok"], res_mic2)
            self.assertTrue(core.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": sup_lid}})["ok"])

            # Idle readbacks for shot_mic and shot_pat_custom
            r_mic = core.handle_request(self.web, {"op": "read_idle_diagnostic", "params": {"diagnostic": "shot_mic"}})
            self.assertTrue(r_mic["ok"], r_mic)
            self.assertIn("only(custom,beam=off)", r_mic["data"]["output"])
            r_cust = core.handle_request(
                self.web, {"op": "read_idle_diagnostic", "params": {"diagnostic": "shot_pat_custom"}}
            )
            self.assertTrue(r_cust["ok"], r_cust)
            self.assertIn("count=13 span=34870 us", r_cust["data"]["output"])

            # DRY arm_shot with enable_beam_for_dry=True MUST keep beam OFF in MIC_ONLY
            core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})
            cmds_before_dry = len(b174.executed_commands)
            arm_dry = core.handle_request(
                self.cam,
                {"op": "arm_shot", "params": {"strobe_live": False, "enable_beam_for_dry": True}},
            )
            self.assertTrue(arm_dry["ok"], arm_dry)
            self.assertTrue(arm_dry["data"]["mic_only_beam_off"])
            self.assertEqual(arm_dry["data"]["beam_duty_pct"], 0)
            self.assertNotIn("beam on", b174.executed_commands[cmds_before_dry:])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])

            # LIVE_ONCE in MIC_ONLY accepts "shot SETTLING (LIVE, mic warmup, detection beam OFF)."
            self.assertTrue(
                core.handle_request(
                    self.cam,
                    {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}},
                )["ok"]
            )
            tok = core.handle_request(self.cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            cal_lid = core.handle_request(
                self.web,
                {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}},
            )["data"]["lease_id"]
            # configure_mic_only is blocked while live_once is active
            busy_mic = core.handle_request(
                self.web,
                {"op": "configure_mic_only", "params": {"confirm_mic_only": True, "preset": "t1_a"}},
            )
            self.assertFalse(busy_mic["ok"])
            self.assertEqual(busy_mic["error"], "LEASE_BUSY")

            for c in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(
                    core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": c}})["ok"], c
                )
            self.assertTrue(core.handle_request(self.web, {"op": "handover_live_once", "params": {"lease_id": cal_lid}})["ok"])
            tok2 = core.handle_request(self.cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            self.assertTrue(
                core.handle_request(
                    self.web,
                    {"op": "confirm_live_once", "params": {"request_id": tok2, "confirm_one_shot": True}},
                )["ok"]
            )
            self.assertTrue(core.handle_request(self.cam, {"op": "verify_live_readiness"})["data"]["attested"])
            arm_live = core.handle_request(
                self.cam,
                {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 15}},
            )
            self.assertTrue(arm_live["ok"], arm_live)
            self.assertTrue(arm_live["data"]["mic_only_beam_off"])
            self.assertEqual(arm_live["data"]["beam_duty_pct"], 0)
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_live_for_sleep"})["ok"])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])

    def test_handover_live_session_auto_rearm_timeout_and_teardown(self) -> None:
        import time

        # 1) Calibrate -> handover_live_session -> SHOT_SESSION arms multiple shots -> disconnect verifies OFF
        with tempfile.TemporaryDirectory() as td:
            port = V174FakeBoardPort()
            core = BoardDaemonCore(
                lambda: pl.Link(port, timeout=0.02, tries=2),
                pathlib.Path(td) / "live_sess",
                beam_duty_pct=15,
                live_session_start_timeout_s=5.0,
            )
            core.connect_and_reconcile()

            sup = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})[
                "data"
            ]["lease_id"]
            for c in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(
                    core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": c}})["ok"], c
                )

            # Reject without explicit confirm_continuous_live=True
            no_conf = core.handle_request(self.web, {"op": "handover_live_session", "params": {"lease_id": sup}})
            self.assertFalse(no_conf["ok"])
            self.assertEqual(no_conf["error"], "CONFIRMATION_REQUIRED")

            ho = core.handle_request(
                self.web,
                {"op": "handover_live_session", "params": {"lease_id": sup, "confirm_continuous_live": True}},
            )
            self.assertTrue(ho["ok"], ho)
            self.assertTrue(ho["data"]["live_session_armed"])
            self.assertEqual(ho["data"]["beam_duty_pct"], 15)
            self.assertIsNone(core.leases.exclusive_lease)
            self.assertTrue(port.live_armed)

            # SHOT_SESSION acquires lease cleanly, verifies live readiness, and auto-rearms twice!
            cam_lid = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})[
                "data"
            ]["lease_id"]
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            for _shot_idx in (1, 2):
                vr = core.handle_request(self.cam, {"op": "verify_live_readiness"})
                self.assertTrue(vr["ok"] and vr["data"]["attested"], vr)
                arm = core.handle_request(
                    self.cam,
                    {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 15}},
                )
                self.assertTrue(arm["ok"], arm)
                self.assertEqual(arm["data"]["beam_duty_pct"], 15)
                self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["ok"])
                self.assertTrue(port.live_armed)

            # Disconnecting camera session guarantees `strobe live off` teardown!
            core.on_client_disconnect(self.cam)
            self.assertFalse(port.live_armed)
            self.assertIsNone(core.leases.exclusive_lease)
            self.assertFalse(core.leases.reconcile_required)
            core._cancel_live_session_timer_locked()

        # 2) Unclaimed pending live session auto-disarms on start watchdog timeout AND explicit disarm_live_session
        with tempfile.TemporaryDirectory() as td2:
            port2 = V174FakeBoardPort()
            core2 = BoardDaemonCore(
                lambda: pl.Link(port2, timeout=0.02, tries=2),
                pathlib.Path(td2) / "timeout",
                beam_duty_pct=15,
                live_session_start_timeout_s=0.08,
            )
            core2.connect_and_reconcile()
            sup2 = core2.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})[
                "data"
            ]["lease_id"]
            for c in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(
                    core2.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": c}})["ok"], c
                )
            self.assertTrue(
                core2.handle_request(
                    self.web,
                    {"op": "handover_live_session", "params": {"lease_id": sup2, "confirm_continuous_live": True}},
                )["ok"]
            )
            self.assertTrue(port2.live_armed)
            time.sleep(0.25)
            self.assertFalse(port2.live_armed)
            self.assertFalse(core2.leases.reconcile_required)

            # Explicit disarm_live_session also works idempotently when already idle or pending
            dis_idle = core2.handle_request(self.web, {"op": "disarm_live_session"})
            self.assertTrue(dis_idle["ok"] and dis_idle["data"]["already_idle"])

        # 3) handover_live_session refused while live_once is active
        with tempfile.TemporaryDirectory() as td3:
            port3 = V174FakeBoardPort()
            core3 = BoardDaemonCore(
                lambda: pl.Link(port3, timeout=0.02, tries=2),
                pathlib.Path(td3) / "once_conflict",
                beam_duty_pct=15,
            )
            core3.connect_and_reconcile()
            core3.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            core3.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})
            core3.handle_request(
                self.cam, {"op": "register_live_once", "params": {"beam_duty_pct": 15, "require_ready_ball": False}}
            )
            tok = core3.handle_request(self.cam, {"op": "get_status"})["data"]["live_once"]["request_id"]
            sup3 = core3.handle_request(
                self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL", "live_once_id": tok}}
            )["data"]["lease_id"]
            refused = core3.handle_request(
                self.web,
                {"op": "handover_live_session", "params": {"lease_id": sup3, "confirm_continuous_live": True}},
            )
            self.assertFalse(refused["ok"])
            self.assertEqual(refused["error"], "LEASE_BUSY")
            core3.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": sup3}})
            core3.on_client_disconnect(self.cam)


def _pack_shot_frames(
    *,
    status: int = 0,
    frames_version: int = 1,
    boot_session_id: int = 0x5A17C080,
    seq: int = 1,
    frame_count: int = 1,
    strobe_frames: int = 1,
    flags: int = 0,
    pulse_frame_indices: Sequence[int] = (),
    frame_gap_us: int = 0,
    frame_period_us: int = 0,
    hold0_us: int = 0,
    hold_rest_us: int = 0,
    bg_frame_index: Optional[int] = None,
    refine_reject_mask: int = 0,
    mic_stalta_q8: int = 0,
    mic_200ms_peak_dev: int = 0,
    mic_200ms_lead_us: int = 0,
    mic_200ms_flags: int = 0,
    reject_peak_dev: int = 0,
) -> bytes:
    nib = bytearray(8)
    for k, fi in enumerate(pulse_frame_indices):
        nib[k >> 1] |= (fi & 0x0F) << ((k & 1) * 4)
    bg_raw = pl.SHOT_FRAMES_NO_BG if bg_frame_index is None else bg_frame_index
    payload = struct.pack(
        pl.SHOT_FRAMES_FMT,
        status,
        frames_version,
        boot_session_id,
        seq,
        frame_count,
        strobe_frames,
        flags,
        len(pulse_frame_indices),
        frame_gap_us,
        frame_period_us,
        bytes(nib),
        hold0_us,
        hold_rest_us,
        bg_raw,
        refine_reject_mask,
        mic_stalta_q8,
        mic_200ms_peak_dev,
        mic_200ms_lead_us,
        mic_200ms_flags,
        reject_peak_dev,
    )
    assert len(payload) == 48
    return payload


class TestFirmwareV180MultiFrameShotFrames(unittest.TestCase):
    """FW v1.80 LINK_SHOT_FRAMES (0x0B) 48 B codec, fail-closed join, RPC & legacy backward compat."""

    def setUp(self) -> None:
        self.cam = PeerIdentity(101, 101, 201, PeerRole.CAM, conn_id=41)
        self.web = PeerIdentity(102, 102, 202, PeerRole.WEB, conn_id=42)
        self.unknown = PeerIdentity(999, 999, 999, PeerRole.UNKNOWN, conn_id=43)

    @staticmethod
    def _make_shot_report_payload(seq: int, pulses: Sequence[Tuple[int, int, int]], t_ms: int = 50000) -> bytes:
        hdr = struct.pack(
            pl.SHOT_HDR,
            0, seq, t_ms,
            pl.SHOT_F_SPEED_VALID | pl.SHOT_F_LIVE,
            1, 6, 0, 0, 0,
            1000, 990000, 3000, 230, 0, 0, 35000, 20, 0, 200, 150, len(pulses),
        )
        return hdr + b"".join(struct.pack(pl.SHOT_PULSE, *p) for p in pulses)

    def test_shot_frames_48b_decode_1frame_3frame_piv_and_12frame_movie(self) -> None:
        class _OneShotPort:
            def __init__(self, payload: bytes) -> None:
                self.payload = payload
                self.rx = bytearray()

            def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
                dec = pl.Decoder()
                for b in data:
                    fr = dec.push(b, 0.0)
                    if fr is not None:
                        assert fr.type == pl.LINK_SHOT_FRAMES
                        self.rx.extend(pl.encode(fr.type | pl.RESPONSE, fr.seq, self.payload))
                return len(data)

            def read(self, timeout: float) -> bytes:
                out = bytes(self.rx)
                self.rx.clear()
                return out

            def close(self) -> None:
                pass

        self.assertEqual(pl.LINK_SHOT_FRAMES, 0x0B)
        self.assertEqual(pl.CAP_F_MULTI_FRAME, 0x40)
        self.assertEqual(pl.SHOT_FRAMES_BYTES, 48)

        # 1) 1-frame shot (no BG)
        p1 = _pack_shot_frames(
            seq=4, frame_count=1, strobe_frames=1, flags=0,
            pulse_frame_indices=[0, 0, 0, 0, 0], hold0_us=8500, hold_rest_us=0, bg_frame_index=None,
        )
        d1 = pl.Link(_OneShotPort(p1)).shot_frames()
        self.assertEqual(d1["frame_count"], 1)
        self.assertEqual(d1["strobe_frames"], 1)
        self.assertIsNone(d1["bg_frame_index"])
        self.assertFalse(d1["has_bg_frame"])
        self.assertEqual(d1["pulse_frame_idx"], [0, 0, 0, 0, 0])
        self.assertEqual(d1["hold0_us"], 8500)

        # 2) 3-frame PIV straddle + BG (F0: P0,P1; F1: P2,P3,P4; F2: BG)
        p3 = _pack_shot_frames(
            seq=5, frame_count=3, strobe_frames=2,
            flags=pl.SHOT_FRAMES_F_HAS_BG | pl.SHOT_FRAMES_F_PIV_STRADDLE,
            pulse_frame_indices=[0, 0, 1, 1, 1],
            frame_gap_us=350, frame_period_us=11500,
            hold0_us=2500, hold_rest_us=11000, bg_frame_index=2,
        )
        d3 = pl.Link(_OneShotPort(p3)).shot_frames()
        self.assertEqual(d3["frame_count"], 3)
        self.assertEqual(d3["strobe_frames"], 2)
        self.assertEqual(d3["bg_frame_index"], 2)
        self.assertTrue(d3["has_bg_frame"])
        self.assertTrue(d3["piv_straddle"])
        self.assertFalse(d3["movie_mode"])
        self.assertEqual(d3["frame_gap_us"], 350)
        self.assertEqual(d3["frame_period_us"], 11500)
        self.assertEqual(d3["hold0_us"], 2500)
        self.assertEqual(d3["hold_rest_us"], 11000)
        self.assertEqual(d3["pulse_frame_idx"], [0, 0, 1, 1, 1])

        # 3) 12-frame 87 fps movie (11 strobe frames + 1 BG at F11; exercises both low/high nibbles >= 10)
        p12 = _pack_shot_frames(
            seq=6, frame_count=12, strobe_frames=11,
            flags=pl.SHOT_FRAMES_F_HAS_BG | pl.SHOT_FRAMES_F_MOVIE_MODE,
            pulse_frame_indices=list(range(11)),
            frame_gap_us=400, frame_period_us=11494,
            hold0_us=11000, hold_rest_us=11000, bg_frame_index=11,
        )
        d12 = pl.Link(_OneShotPort(p12)).shot_frames()
        self.assertEqual(d12["frame_count"], 12)
        self.assertEqual(d12["strobe_frames"], 11)
        self.assertEqual(d12["bg_frame_index"], 11)
        self.assertTrue(d12["movie_mode"])
        self.assertEqual(d12["pulse_frame_idx"], list(range(11)))

        # Independent wire bytes: all 16 nibbles including index 15.
        full = bytes.fromhex(
            "00 01 efcdab89 78563412 10 10 04 10 6400 ec2c "
            "1032547698badcfe 32000000 882c0000 ff"
        ) + bytes(13)
        d16 = pl.Link(_OneShotPort(full)).shot_frames()
        self.assertEqual(d16["pulse_frame_idx"], list(range(16)))
        self.assertEqual((d16["boot_session_id"], d16["seq"]), (0x89ABCDEF, 0x12345678))
        self.assertEqual((d16["frame_period_us"], d16["hold_rest_us"]), (11500, 11400))

        # 4) Fail-closed decode guards: wrong length, bad version, HAS_BG without index, out-of-range nibble
        with self.assertRaises(pl.LinkError):
            pl.Link(_OneShotPort(p1[:47])).shot_frames()
        with self.assertRaises(pl.LinkError):
            pl.Link(_OneShotPort(_pack_shot_frames(frames_version=2))).shot_frames()
        with self.assertRaises(pl.LinkError):
            pl.Link(_OneShotPort(_pack_shot_frames(frame_count=3, flags=pl.SHOT_FRAMES_F_HAS_BG, bg_frame_index=None))).shot_frames()
        with self.assertRaises(pl.LinkError):
            pl.Link(_OneShotPort(_pack_shot_frames(frame_count=3, bg_frame_index=3))).shot_frames()
        with self.assertRaises(pl.LinkError):
            pl.Link(_OneShotPort(_pack_shot_frames(frame_count=2, strobe_frames=2, pulse_frame_indices=[0, 2]))).shot_frames()

    def test_daemon_shot_frames_join_mismatch_fail_closed_and_legacy_compat(self) -> None:
        pulses_5 = [
            (0, 20, 9000),
            (1800, 20, 9000),
            (2200, 20, 9000),
            (4000, 20, 9000),
            (5800, 20, 9000),
        ]

        # 1) v1.80 board with CAP_F_MULTI_FRAME: clean join + get_shot_frames RPC + mismatch fail-closed
        with tempfile.TemporaryDirectory() as td:
            b180 = V174FakeBoardPort(
                boot_session_id=0x5A17C080,
                cap_flags=0x3F | pl.CAP_F_MULTI_FRAME,
                version=(1 << 16) | 80,
            )
            b180.shot_report_payload = self._make_shot_report_payload(seq=9, pulses=pulses_5)
            b180.shot_frames_payload = _pack_shot_frames(
                boot_session_id=0x5A17C080,
                seq=9,
                frame_count=3,
                strobe_frames=2,
                flags=pl.SHOT_FRAMES_F_HAS_BG | pl.SHOT_FRAMES_F_PIV_STRADDLE,
                pulse_frame_indices=[0, 0, 1, 1, 1],
                frame_gap_us=300,
                frame_period_us=11500,
                hold0_us=2400,
                hold_rest_us=11000,
                bg_frame_index=2,
            )
            core = BoardDaemonCore(lambda: pl.Link(b180, timeout=0.02, tries=2), pathlib.Path(td) / "v180")
            conn = core.connect_and_reconcile()
            self.assertTrue(conn["capabilities"]["multi_frame_shots"])

            # Direct get_shot_frames RPC works for CAM/WEB and rejects UNKNOWN
            rpc_ok = core.handle_request(self.cam, {"op": "get_shot_frames"})
            self.assertTrue(rpc_ok["ok"], rpc_ok)
            self.assertEqual(rpc_ok["data"]["frame_count"], 3)
            self.assertEqual(rpc_ok["data"]["bg_frame_index"], 2)
            self.assertEqual(core.handle_request(self.unknown, {"op": "get_shot_frames"})["error"], "PERMISSION_DENIED")

            # Clean correlated join attaches shot_frames & per-pulse frame_index
            rep_ok = core.handle_request(self.cam, {"op": "get_shot_report"})["data"]
            self.assertIn("shot_frames", rep_ok)
            self.assertNotIn("shot_frames_join_error", rep_ok)
            self.assertEqual(rep_ok["frame_count"], 3)
            self.assertEqual(rep_ok["strobe_frames"], 2)
            self.assertEqual(rep_ok["bg_frame_index"], 2)
            self.assertEqual([p["frame_index"] for p in rep_ok["pulses"]], [0, 0, 1, 1, 1])

            # Mismatch on boot_session_id, seq, or n_pulses MUST fail closed (omit shot_frames + set join_error)
            for label, bad_payload in (
                ("boot_mismatch", _pack_shot_frames(boot_session_id=0xDEADBEEF, seq=9, frame_count=3, strobe_frames=2, pulse_frame_indices=[0, 0, 1, 1, 1], bg_frame_index=2, flags=1)),
                ("seq_mismatch", _pack_shot_frames(boot_session_id=0x5A17C080, seq=10, frame_count=3, strobe_frames=2, pulse_frame_indices=[0, 0, 1, 1, 1], bg_frame_index=2, flags=1)),
                ("n_pulses_mismatch", _pack_shot_frames(boot_session_id=0x5A17C080, seq=9, frame_count=3, strobe_frames=2, pulse_frame_indices=[0, 0, 1, 1], bg_frame_index=2, flags=1)),
                ("pulse_on_bg", _pack_shot_frames(seq=9, frame_count=3, strobe_frames=2, pulse_frame_indices=[0, 0, 1, 1, 2], bg_frame_index=2, flags=1)),
                ("bg_flag_missing", _pack_shot_frames(seq=9, frame_count=3, strobe_frames=2, pulse_frame_indices=[0, 0, 1, 1, 1], bg_frame_index=2, flags=0)),
                ("reversed", _pack_shot_frames(seq=9, frame_count=3, strobe_frames=2, pulse_frame_indices=[0, 1, 0, 1, 1], bg_frame_index=2, flags=1)),
            ):
                with self.subTest(case=label):
                    b180.shot_frames_payload = bad_payload
                    rep_bad = core.handle_request(self.cam, {"op": "get_shot_report"})["data"]
                    self.assertNotIn("shot_frames", rep_bad)
                    self.assertIn("shot_frames_join_error", rep_bad)

        # 2) Legacy FW 1.74..1.79 (CAP_F_MULTI_FRAME == 0): clean 1-frame defaults + RPC CAPABILITY_UNAVAILABLE
        with tempfile.TemporaryDirectory() as td2:
            b179 = V174FakeBoardPort(boot_session_id=0x5A17C079, cap_flags=0x3F, version=(1 << 16) | 79)
            b179.shot_report_payload = self._make_shot_report_payload(seq=11, pulses=pulses_5)
            core79 = BoardDaemonCore(lambda: pl.Link(b179, timeout=0.02, tries=2), pathlib.Path(td2) / "v179")
            conn79 = core79.connect_and_reconcile()
            self.assertFalse(conn79["capabilities"]["multi_frame_shots"])
            self.assertEqual(core79.handle_request(self.cam, {"op": "get_shot_frames"})["error"], "CAPABILITY_UNAVAILABLE")

            rep79 = core79.handle_request(self.cam, {"op": "get_shot_report"})["data"]
            self.assertNotIn("shot_frames", rep79)
            self.assertNotIn("shot_frames_join_error", rep79)
            self.assertEqual(rep79["frame_count"], 1)
            self.assertEqual(rep79["strobe_frames"], 1)
            self.assertIsNone(rep79["bg_frame_index"])
            self.assertEqual([p["frame_index"] for p in rep79["pulses"]], [0, 0, 0, 0, 0])

    def test_v183_shot_frames_telemetry_unpack_and_daemon_forwarding(self) -> None:
        """FW v1.83 LINK_SHOT_FRAMES [35..47] HHHiBH decode, signed lead_us, daemon forward & v1.82 zero compat."""
        class _OneShotPort:
            def __init__(self, payload: bytes) -> None:
                self.payload = payload
                self.rx = bytearray()

            def write(self, data: bytes, timeout: float = 1.0, stop=None) -> int:
                dec = pl.Decoder()
                for b in data:
                    fr = dec.push(b, 0.0)
                    if fr is not None:
                        assert fr.type == pl.LINK_SHOT_FRAMES
                        self.rx.extend(pl.encode(fr.type | pl.RESPONSE, fr.seq, self.payload))
                return len(data)

            def read(self, timeout: float) -> bytes:
                out = bytes(self.rx)
                self.rx.clear()
                return out

            def close(self) -> None:
                pass

        self.assertEqual(pl.SHOT_FRAMES_BYTES, 48)
        self.assertEqual(pl.SHOT_FRAMES_VERSION, 1)

        # 1) Independent raw hex wire bytes for [35..47] little-endian HHHiBH:
        #    [35..36] refine_reject_mask = 0x0123 (23 01)
        #    [37..38] mic_stalta_q8      = 0x0456 (56 04)
        #    [39..40] mic_200ms_peak_dev = 0x0789 (89 07)
        #    [41..44] mic_200ms_lead_us  = -123456 = 0xFFFE1DC0 (c0 1d fe ff)
        #    [45]     mic_200ms_flags    = 0x07   (07)
        #    [46..47] reject_peak_dev    = 0x0ABC (bc 0a)
        hdr35 = bytes.fromhex(
            "00 01 80c0175a 0c000000 03 02 03 05 2c01 ec2c "
            "0011010000000000 60090000 f82a0000 02"
        )
        self.assertEqual(len(hdr35), 35)
        raw_v183_neg = hdr35 + bytes.fromhex("2301 5604 8907 c01dfeff 07 bc0a")
        self.assertEqual(len(raw_v183_neg), 48)

        d_neg = pl.Link(_OneShotPort(raw_v183_neg)).shot_frames()
        self.assertEqual(d_neg["refine_reject_mask"], 0x0123)
        self.assertEqual(d_neg["mic_stalta_q8"], 0x0456)
        self.assertEqual(d_neg["mic_200ms_peak_dev"], 0x0789)
        self.assertEqual(d_neg["mic_200ms_lead_us"], -123456)
        self.assertEqual(d_neg["mic_200ms_flags"], 0x07)
        self.assertEqual(d_neg["reject_peak_dev"], 0x0ABC)

        # 2) Positive lead_us + extreme signed/unsigned boundaries
        raw_bounds = _pack_shot_frames(
            seq=13, frame_count=1, strobe_frames=1, pulse_frame_indices=[0],
            refine_reject_mask=0xFFFF,
            mic_stalta_q8=0xFFFF,
            mic_200ms_peak_dev=0xFFFF,
            mic_200ms_lead_us=2147483647,
            mic_200ms_flags=0xFF,
            reject_peak_dev=0xFFFF,
        )
        d_max = pl.Link(_OneShotPort(raw_bounds)).shot_frames()
        self.assertEqual(d_max["refine_reject_mask"], 65535)
        self.assertEqual(d_max["mic_stalta_q8"], 65535)
        self.assertEqual(d_max["mic_200ms_peak_dev"], 65535)
        self.assertEqual(d_max["mic_200ms_lead_us"], 2147483647)
        self.assertEqual(d_max["mic_200ms_flags"], 255)
        self.assertEqual(d_max["reject_peak_dev"], 65535)

        raw_min_lead = _pack_shot_frames(
            seq=14, frame_count=1, strobe_frames=1, pulse_frame_indices=[0],
            mic_200ms_lead_us=-2147483648,
        )
        self.assertEqual(pl.Link(_OneShotPort(raw_min_lead)).shot_frames()["mic_200ms_lead_us"], -2147483648)

        # 3) Legacy v1.80-v1.82 all-zero [35..47] backward compatibility
        raw_v182_zero = hdr35 + (b"\x00" * 13)
        d_zero = pl.Link(_OneShotPort(raw_v182_zero)).shot_frames()
        for key in (
            "refine_reject_mask",
            "mic_stalta_q8",
            "mic_200ms_peak_dev",
            "mic_200ms_lead_us",
            "mic_200ms_flags",
            "reject_peak_dev",
        ):
            self.assertEqual(d_zero[key], 0)
            self.assertIs(type(d_zero[key]), int)

        # 4) daemon.get_shot_report & daemon.get_shot_frames forward all 6 keys verbatim
        pulses_5 = [
            (0, 20, 9000),
            (1800, 20, 9000),
            (2200, 20, 9000),
            (4000, 20, 9000),
            (5800, 20, 9000),
        ]
        with tempfile.TemporaryDirectory() as td:
            b183 = V174FakeBoardPort(
                boot_session_id=0x5A17C080,
                cap_flags=0x3F | pl.CAP_F_MULTI_FRAME,
                version=(1 << 16) | 83,
            )
            b183.shot_report_payload = self._make_shot_report_payload(seq=12, pulses=pulses_5)
            core = BoardDaemonCore(lambda: pl.Link(b183, timeout=0.02, tries=2), pathlib.Path(td) / "v183")
            core.connect_and_reconcile()

            for label, payload, expected in (
                (
                    "v183_positive_lead",
                    _pack_shot_frames(
                        boot_session_id=0x5A17C080, seq=12, frame_count=3, strobe_frames=2,
                        flags=pl.SHOT_FRAMES_F_HAS_BG | pl.SHOT_FRAMES_F_PIV_STRADDLE,
                        pulse_frame_indices=[0, 0, 1, 1, 1], frame_gap_us=300, frame_period_us=11500,
                        hold0_us=2400, hold_rest_us=11000, bg_frame_index=2,
                        refine_reject_mask=0x0015, mic_stalta_q8=1024, mic_200ms_peak_dev=1840,
                        mic_200ms_lead_us=14250, mic_200ms_flags=0x03, reject_peak_dev=912,
                    ),
                    {
                        "refine_reject_mask": 0x0015,
                        "mic_stalta_q8": 1024,
                        "mic_200ms_peak_dev": 1840,
                        "mic_200ms_lead_us": 14250,
                        "mic_200ms_flags": 0x03,
                        "reject_peak_dev": 912,
                    },
                ),
                (
                    "v183_negative_lead",
                    raw_v183_neg,
                    {
                        "refine_reject_mask": 0x0123,
                        "mic_stalta_q8": 0x0456,
                        "mic_200ms_peak_dev": 0x0789,
                        "mic_200ms_lead_us": -123456,
                        "mic_200ms_flags": 0x07,
                        "reject_peak_dev": 0x0ABC,
                    },
                ),
                (
                    "v182_all_zero",
                    raw_v182_zero,
                    {
                        "refine_reject_mask": 0,
                        "mic_stalta_q8": 0,
                        "mic_200ms_peak_dev": 0,
                        "mic_200ms_lead_us": 0,
                        "mic_200ms_flags": 0,
                        "reject_peak_dev": 0,
                    },
                ),
            ):
                with self.subTest(case=label):
                    b183.shot_frames_payload = payload
                    sf_rpc = core.handle_request(self.cam, {"op": "get_shot_frames"})
                    self.assertTrue(sf_rpc["ok"], sf_rpc)
                    rep = core.handle_request(self.cam, {"op": "get_shot_report"})
                    self.assertTrue(rep["ok"], rep)
                    self.assertIn("shot_frames", rep["data"])
                    self.assertNotIn("shot_frames_join_error", rep["data"])
                    for k, v in expected.items():
                        self.assertEqual(sf_rpc["data"][k], v)
                        self.assertEqual(rep["data"]["shot_frames"][k], v)

    def test_piv_period_roi_default_override_reconcile_and_in_ram_cal_reuse(self) -> None:
        # 1) UPD_END timeout raised to 3.0 s for streaming OTA SHA-256 verification up to 1,016 KiB
        seen_timeouts: list[float] = []
        link_stub = pl.Link(V174FakeBoardPort(version=(1 << 16) | 84, cap_flags=0x7F), timeout=0.02, tries=2)
        orig_req = link_stub.request

        def spy_req(ftype, payload=b"", timeout=None, **kw):
            if ftype == pl.UPD_END:
                seen_timeouts.append(timeout)
                return struct.pack("<BI", 0, (1 << 16) | 84)
            return orig_req(ftype, payload, timeout=timeout, **kw)

        link_stub.request = spy_req  # type: ignore[method-assign]
        st_end, ver_end = link_stub.end()
        self.assertEqual((st_end, ver_end), (0, (1 << 16) | 84))
        self.assertEqual(seen_timeouts, [3.0])

        # 2) parse_strobe_live_status extracts confirm_ok & cal_target_a cleanly
        live_ok_txt = (
            "live     : *** ARMED ***\n"
            "staircase: proven to level 437 (42.68 %); may raise to 462 (45.12 %, TP3 5.60 V)\n"
            "cap      : level 462 (45.12 %, TP3 5.60 V), from 'strobe cal'\n"
            "may fire : yes\n"
            "cal      : 9.00 A -> level 437 (42.68 %), confirmation mean 8.999 A, within 5 %.\n"
        )
        p_ok = daemon_mod.parse_strobe_live_status(live_ok_txt)
        self.assertTrue(p_ok["ready_for_live_shot"])
        self.assertTrue(p_ok["cal_valid"])
        self.assertTrue(p_ok["confirm_ok"])
        self.assertAlmostEqual(p_ok["cal_target_a"], 9.0, places=2)
        self.assertEqual(p_ok["cal_level"], 437)

        live_bad_cal_txt = live_ok_txt.replace("within 5 %.", "*** NOT within 5 % ***.")
        p_bad = daemon_mod.parse_strobe_live_status(live_bad_cal_txt)
        self.assertTrue(p_bad["cal_valid"])
        self.assertFalse(p_bad["confirm_ok"])

        # 3) ROI_HEIGHT=1000 auto-syncs 8350 us on connect_and_reconcile & configure_optical_pilot; never cfg save
        with tempfile.TemporaryDirectory() as td:
            b182 = V174FakeBoardPort(version=(1 << 16) | 82, cap_flags=0x7F)
            core = BoardDaemonCore(
                lambda: pl.Link(b182, timeout=0.02, tries=2),
                pathlib.Path(td),
                roi_height=1000,
            )
            boot = core.connect_and_reconcile()
            self.assertEqual(b182.piv_period_us, 8350)
            self.assertTrue(boot["piv_sync"]["synced"])
            self.assertFalse(any("cfg save" in c for c in b182.executed_commands))

            # Explicit override via sync_optical_timing persists across board reboot + daemon restart
            res_sync = core.handle_request(
                self.web,
                {"op": "sync_optical_timing", "params": {"piv_period_us": 7550, "beam_path_mm": 40.5}},
            )
            self.assertTrue(res_sync["ok"], res_sync)
            self.assertEqual(b182.piv_period_us, 7550)
            self.assertAlmostEqual(b182.detect_path_mm, 40.50, places=2)

            # Simulate Board 5 reboot (MCU resets back to 11500 us / 39.90 mm) and daemon restart
            b182_rebooted = V174FakeBoardPort(version=(1 << 16) | 82, cap_flags=0x7F)
            core2 = BoardDaemonCore(
                lambda: pl.Link(b182_rebooted, timeout=0.02, tries=2),
                pathlib.Path(td),
                roi_height=1000,
            )
            core2.connect_and_reconcile()
            self.assertEqual(b182_rebooted.piv_period_us, 7550)
            self.assertAlmostEqual(b182_rebooted.detect_path_mm, 40.50, places=2)

            # Clearing piv_period_us override (None) reverts to ROI-derived 8350 us
            res_auto = core2.handle_request(
                self.web,
                {"op": "sync_optical_timing", "params": {"piv_period_us": None}},
            )
            self.assertTrue(res_auto["ok"], res_auto)
            self.assertIsNone(res_auto["data"]["piv_period_us"])
            self.assertEqual(res_auto["data"]["effective_piv_period_us"], 8350)
            self.assertEqual(b182_rebooted.piv_period_us, 8350)

            # 4) reuse_live_session reuses valid in-RAM strobe cal matching target_amps (within +-0.05 A)
            b182_rebooted.cli_overrides["strobe live"] = live_ok_txt
            b182_rebooted.live_armed = True
            r_params = {"confirm_continuous_live": True, "target_amps": 9.0, "beam_path_mm": 40.5}

            def reuse(**changes):
                return core2.handle_request(self.web, {"op": "reuse_live_session", "params": {**r_params, **changes}})

            self.assertEqual(reuse(tolerance_amps=0.051)["error"], "INVALID_PARAMS")
            for duty_pm in (0xffff, 20):
                b182_rebooted.beam_cfg_duty_pm = duty_pm
                self.assertFalse(reuse()["data"]["reused"])
            b182_rebooted.beam_cfg_duty_pm = core2._beam_duty_pct * 10
            self.assertFalse(reuse(beam_path_mm=40.51)["data"]["reused"])
            b182_rebooted.solved_level -= 1
            self.assertFalse(reuse()["data"]["reused"])
            b182_rebooted.solved_level += 1
            b182_rebooted.cli_overrides["shot"] = "shot state : ARMED (live)\n"
            self.assertEqual(reuse()["error"], "PILOT_UNVERIFIED")
            self.assertFalse(core2._live_session_pending)
            b182_rebooted.cli_overrides["shot"] = "shot state : IDLE (dry)\n"

            # Mismatched target_a (8.5 vs 9.0) or just outside tolerance (8.94 vs 9.0) refuses reuse
            r_miss = core2.handle_request(
                self.web,
                {"op": "reuse_live_session", "params": {"confirm_continuous_live": True, "target_amps": 8.94, "beam_path_mm": 40.5}},
            )
            self.assertTrue(r_miss["ok"], r_miss)
            self.assertFalse(r_miss["data"]["reused"])
            self.assertIn("target_amps_mismatch", r_miss["data"]["reason"])

            # Changed beam_path_mm refuses reuse (detect path cannot run while strobe live is armed)
            r_bp = core2.handle_request(
                self.web,
                {"op": "reuse_live_session", "params": {"confirm_continuous_live": True, "target_amps": 9.0, "beam_path_mm": 38.0}},
            )
            self.assertTrue(r_bp["ok"], r_bp)
            self.assertFalse(r_bp["data"]["reused"])
            self.assertIn("beam_path_changed", r_bp["data"]["reason"])

            # Matching target_a (8.96 within 9.00 +- 0.05 A), beam_duty_pct, and beam_path_mm reuses cal & syncs piv_period_us
            r_reuse = core2.handle_request(
                self.web,
                {
                    "op": "reuse_live_session",
                    "params": {
                        "confirm_continuous_live": True,
                        "target_amps": 8.96,
                        "piv_period_us": 8350,
                        "beam_path_mm": 40.5,
                    },
                },
            )
            self.assertTrue(r_reuse["ok"], r_reuse)
            self.assertTrue(r_reuse["data"]["reused"])
            self.assertTrue(r_reuse["data"]["live_session_armed"])
            self.assertEqual(r_reuse["data"]["cal"]["level"], 437)
            self.assertEqual(b182_rebooted.piv_period_us, 8350)
            self.assertEqual(core2._live_applied_beam_duty_pct, core2._beam_duty_pct)
            self.assertEqual(core2.handle_request(self.web, {
                "op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"},
            })["error"], "LEASE_BUSY")
            self.assertTrue(core2._live_session_pending)
            self.assertTrue(core2.handle_request(self.web, {"op": "disarm_live_session"})["ok"])
            self.assertFalse(b182_rebooted.live_armed)
            # No pending lease or cached duty: an externally armed MCU still needs verified OFF.
            b182_rebooted.live_armed = True
            b182_rebooted.cli_overrides["strobe live"] = live_bad_cal_txt
            self.assertFalse(reuse()["data"]["reused"])
            self.assertTrue(core2.handle_request(self.web, {"op": "disarm_live_session"})["ok"])
            self.assertFalse(b182_rebooted.live_armed)

            lease = core2.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})
            self.assertTrue(lease["ok"], lease)
            for params, period in (({"piv_period_us": 7550}, 7550), ({"auto_piv_roi_height": 1000}, 8350)):
                pilot = core2.handle_request(self.web, {
                    "op": "configure_optical_pilot", "params": {"confirm_optical_pilot": True, **params},
                })
                self.assertTrue(pilot["ok"], pilot)
                self.assertEqual(b182_rebooted.piv_period_us, period)
                self.assertEqual(b182_rebooted.detect_path_mm, 40.50)
            self.assertIsNone(core2._piv_period_us)

    def test_rearm_live_from_sleep_and_warm_cal_after_stop_lm(self) -> None:
        """P12 Wave-to-Wake rearm_live_from_sleep + same-boot warm cal eligibility after Stop LM."""
        with tempfile.TemporaryDirectory() as td:
            port = V174FakeBoardPort(version=(1 << 16) | 85, cap_flags=0x7F)
            pauses = []
            core = BoardDaemonCore(
                lambda: pl.Link(port, timeout=0.02, tries=2),
                pathlib.Path(td) / "wake_rearm",
                beam_duty_pct=20,
                dry_beam_settle_s=0,
                sleep_fn=lambda seconds: pauses.append((port.executed_commands[-1], seconds)),
            )
            core.connect_and_reconcile()

            # 1) Cold boot (no same-boot _last_strobe_cal): rearm_live_from_sleep refuses fail-closed!
            cam_lid = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            r_cold = core.handle_request(
                self.cam,
                {"op": "rearm_live_from_sleep", "params": {"target_amps": 9.0, "beam_duty_pct": 20}},
            )
            self.assertFalse(r_cold["ok"])
            self.assertEqual(r_cold["error"], "WARM_CAL_UNAVAILABLE")
            self.assertNotIn("strobe live on confirm", port.executed_commands)
            self.assertTrue(core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})["ok"])

            # 2) Run full supervised calibration + handover -> SHOT_SESSION -> disarm_live_for_sleep -> rearm_live_from_sleep happy path
            sup = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            for c in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(
                    core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": c}})["ok"], c
                )
            self.assertTrue(
                core.handle_request(
                    self.web,
                    {"op": "handover_live_session", "params": {"lease_id": sup, "confirm_continuous_live": True}},
                )["ok"]
            )
            cam_lid = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_live_for_sleep"})["ok"])
            self.assertFalse(port.live_armed)

            # Non-owner / web peer refused
            self.assertEqual(
                core.handle_request(self.web, {"op": "rearm_live_from_sleep", "params": {"target_amps": 9.0}})["error"],
                "PERMISSION_DENIED",
            )
            # Mismatched target_amps (> 0.1 A) and invalid params refused without live arm
            before_cmds = len(port.executed_commands)
            for bad_params, exp_err in (
                ({"target_amps": 8.5, "beam_duty_pct": 20}, "WARM_CAL_UNAVAILABLE"),
                ({"target_amps": 8.89, "beam_duty_pct": 20}, "WARM_CAL_UNAVAILABLE"),
                ({"target_amps": True, "beam_duty_pct": 20}, "INVALID_PARAMS"),
                ({"target_amps": 9.5, "beam_duty_pct": 20}, "INVALID_PARAMS"),
                ({"target_amps": float("nan"), "beam_duty_pct": 20}, "INVALID_PARAMS"),
                ({"target_amps": 9.0, "beam_duty_pct": 26}, "INVALID_PARAMS"),
            ):
                bad_res = core.handle_request(self.cam, {"op": "rearm_live_from_sleep", "params": bad_params})
                self.assertFalse(bad_res["ok"], bad_params)
                self.assertEqual(bad_res["error"], exp_err, bad_params)
            self.assertEqual(len(port.executed_commands), before_cmds)

            # Faulted board or safe_off_proven=False refuses fail-closed without arming
            port.fault = 9
            self.assertEqual(
                core.handle_request(self.cam, {"op": "rearm_live_from_sleep", "params": {"target_amps": 9.0}})["error"],
                "BOARD_NOT_READY",
            )
            port.fault = 0
            port.auth_flags = 0x00  # safe_off_proven = False
            self.assertEqual(
                core.handle_request(self.cam, {"op": "rearm_live_from_sleep", "params": {"target_amps": 9.0}})["error"],
                "BOARD_NOT_READY",
            )
            port.auth_flags = 0x80  # safe_off_proven = True

            # Rebooted boot_session_id refuses fail-closed
            orig_boot = port.boot_session_id
            port.boot_session_id = orig_boot + 1
            self.assertEqual(
                core.handle_request(self.cam, {"op": "rearm_live_from_sleep", "params": {"target_amps": 9.0}})["error"],
                "WARM_CAL_UNAVAILABLE",
            )
            port.boot_session_id = orig_boot

            # A clean camera join does NOT release the daemon's arm/beam obligation.
            wake = {"op": "rearm_live_from_sleep", "params": {"target_amps": 8.9, "beam_duty_pct": 15}}
            self.assertTrue(core.handle_request(self.cam, {"op": "arm_shot", "params": {
                "strobe_live": False, "beam_duty_pct": 5, "enable_beam_for_dry": True,
            }})["ok"])
            self.assertTrue(port.beam_on)
            self.assertEqual(core.handle_request(self.cam, wake)["error"], "BOARD_NOT_READY")
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_shot"})["data"]["verified"])
            self.assertFalse(port.beam_on)

            # Happy path: within +-0.1 A (8.9 A vs 9.0 A) re-arms LIVE directly with verified sequence!
            port.executed_commands.clear()
            rearm_ok = core.handle_request(self.cam, wake)
            self.assertTrue(rearm_ok["ok"], rearm_ok)
            self.assertTrue(any(cmd == "strobe cal 8.9" and sec >= 0.1 for cmd, sec in pauses),
                            "strobe live must observe the 100 ms firmware pacing interval after confirmation")
            self.assertTrue(rearm_ok["data"]["rearmed"])
            self.assertEqual(rearm_ok["data"]["beam_duty_pct"], 15)
            self.assertTrue(rearm_ok["data"]["strobe_cal"]["confirm_ok"])
            self.assertTrue(port.live_armed)
            self.assertEqual(
                port.executed_commands,
                ["shot disarm", "beam off", "adc 0 4096", "beam duty 15", "strobe live on confirm", "strobe cal 8.9", "strobe live"],
            )
            vr = core.handle_request(self.cam, {"op": "verify_live_readiness"})
            self.assertTrue(vr["ok"] and vr["data"]["attested"], vr)
            arm_after = core.handle_request(
                self.cam,
                {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 15}},
            )
            self.assertTrue(arm_after["ok"], arm_after)
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_live_for_sleep"})["ok"])

            # 3) Fail-safe verified disarm on precheck failure (no live arm) and cal failure (mandatory strobe live off!)
            port.executed_commands.clear()
            orig_adc = port.cli_overrides["adc 0 4096"]
            port.cli_overrides["adc 0 4096"] = "ERR: adc busy\n"
            r_pre_fail = core.handle_request(
                self.cam,
                {"op": "rearm_live_from_sleep", "params": {"target_amps": 8.9, "beam_duty_pct": 15}},
            )
            port.cli_overrides["adc 0 4096"] = orig_adc
            self.assertFalse(r_pre_fail["ok"])
            self.assertEqual(r_pre_fail["error"], "PRECHECK_FAILED")
            self.assertNotIn("strobe live on confirm", port.executed_commands)

            port.executed_commands.clear()
            port.cli_overrides["strobe cal 8.9"] = "CAL FAILED: open load. Gate back to 0, still live.\n"
            r_cal_fail = core.handle_request(
                self.cam,
                {"op": "rearm_live_from_sleep", "params": {"target_amps": 8.9, "beam_duty_pct": 15}},
            )
            del port.cli_overrides["strobe cal 8.9"]
            self.assertFalse(r_cal_fail["ok"])
            self.assertEqual(r_cal_fail["error"], "CAL_FAILED")
            self.assertTrue(r_cal_fail.get("disarmed"), r_cal_fail)
            self.assertFalse(port.live_armed)
            self.assertIn("strobe live off", port.executed_commands)
            self.assertFalse(core.leases.reconcile_required)
            self.assertFalse(core._fresh_live_attestation_valid)

            # Inject failures *after* the ticket ran, not just before sending.
            run_ticket = core._run_ticketed_cli_locked
            for failure in ("duty", "arm_timeout", "cal_timeout", "gate_mismatch"):
                def inject(command, **kwargs):
                    receipt = run_ticket(command, **kwargs)
                    if failure == "duty" and command == "beam duty 15":
                        receipt["output"] = "duty <- 5.00 %  (level 72 of 1440, on the pin)\n"
                    if ((failure == "arm_timeout" and command == "strobe live on confirm") or
                            (failure == "cal_timeout" and command == "strobe cal 8.9")):
                        raise TimeoutError("reply lost")
                    if failure == "gate_mismatch" and command == "strobe live" and port.live_armed:
                        port.solved_level += 1  # SUP_STATUS no longer agrees with the CLI solve
                    return receipt

                with self.subTest(failure=failure), patch.object(core, "_run_ticketed_cli_locked", inject):
                    port.executed_commands.clear()
                    failed = core.handle_request(self.cam, wake)
                    self.assertFalse(failed["ok"], failed)
                    self.assertFalse(port.live_armed)
                    self.assertFalse(core._fresh_live_attestation_valid)
                    if failure == "duty":
                        self.assertNotIn("strobe live on confirm", port.executed_commands)
                    else:
                        self.assertTrue(failed["disarmed"], failed)
                        self.assertEqual(port.executed_commands[-3:], ["strobe live off", "strobe live", "shot disarm"])
                    if failure == "gate_mismatch":
                        port.solved_level -= 1

            # Release SHOT_SESSION and verify Stop LM (disarm_live_session) keeps same-boot warm cal eligible
            self.assertTrue(core.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})["ok"])
            self.assertTrue(core.handle_request(self.web, {"op": "disarm_live_session"})["ok"])
            st_after_stop = core.handle_request(self.web, {"op": "get_status"})["data"]
            self.assertIsNotNone(st_after_stop["strobe_cal"])
            self.assertTrue(st_after_stop["strobe_cal"]["confirm_ok"])
            self.assertEqual(st_after_stop["strobe_cal"]["boot_session_id"], port.boot_session_id)

            # A new LM started with persisted LIVE settings has not received operator authorization.
            other = core.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})
            self.assertTrue(core.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(core.handle_request(self.cam, {"op": "disarm_live_for_sleep"})["ok"])
            port.executed_commands.clear()
            self.assertEqual(core.handle_request(self.cam, wake).get("error"), "CONFIRMATION_REQUIRED")
            self.assertNotIn("strobe live on confirm", port.executed_commands)
            self.assertTrue(core.handle_request(self.cam, {
                "op": "release_lease", "params": {"lease_id": other["data"]["lease_id"]},
            })["ok"])

            # 4) Same-boot warm_rearm via SUPERVISED_CAL skips 3% staircase, while non-warm still demands load proof!
            sup2 = core.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            self.assertTrue(core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "beam off"}})["ok"])
            self.assertTrue(core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "adc 0 4096"}})["ok"])
            self.assertTrue(core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "strobe live on confirm"}})["ok"])
            # Without warm_rearm=True -> NO_LOAD_PROOF
            no_warm = core.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": "strobe cal 8.9"}})
            self.assertFalse(no_warm["ok"])
            self.assertEqual(no_warm["error"], "NO_LOAD_PROOF")
            # Mismatched target with warm_rearm=True -> NO_LOAD_PROOF
            bad_warm = core.handle_request(
                self.web,
                {"op": "run_supervised_cli", "params": {"command": "strobe cal 7.0", "warm_rearm": True}},
            )
            self.assertFalse(bad_warm["ok"])
            self.assertEqual(bad_warm["error"], "NO_LOAD_PROOF")
            # Matching same-boot target with warm_rearm=True -> succeeds with zero staircase pulses!
            port.executed_commands.clear()
            ok_warm = core.handle_request(
                self.web,
                {"op": "run_supervised_cli", "params": {"command": "strobe cal 8.9", "warm_rearm": True}},
            )
            self.assertTrue(ok_warm["ok"], ok_warm)
            self.assertEqual(port.executed_commands, ["strobe cal 8.9"])
            self.assertTrue(
                core.handle_request(
                    self.web,
                    {"op": "handover_live_session", "params": {"lease_id": sup2, "confirm_continuous_live": True}},
                )["ok"]
            )
            with patch("threading.Timer.start", side_effect=RuntimeError("cannot create watchdog")) as start_timer:
                retry = core.handle_request(self.web, {"op": "reuse_live_session", "params": {
                    "confirm_continuous_live": True, "target_amps": 8.9, "beam_path_mm": port.detect_path_mm,
                }})
                start_timer.assert_called_once()
            self.assertFalse(retry["ok"], retry)
            self.assertFalse(port.live_armed)
            self.assertFalse(core._live_session_pending)
            self.assertEqual(port.executed_commands[-3:], ["strobe live off", "strobe live", "shot disarm"])
            self.assertTrue(core.handle_request(self.web, {"op": "disarm_live_session"})["ok"])

    def test_v186_live_trigger_mode_probe_exposure_mode_and_short_boot_sync(self) -> None:
        """SW v1.86: set_live_trigger_mode, fire_shot_probe (OK+RATE_LIMITED), set_exposure_mode (1.86+1.85), short sync."""
        with tempfile.TemporaryDirectory() as td:
            # 1) Boot pattern_mode=short sync on FW 1.85 (no exp= in shot pat piv)
            b185 = V174FakeBoardPort(version=(1 << 16) | 85, cap_flags=0x7F)
            b185.supports_outdoor_shutter = False
            b185.pattern_mode = "lut"
            core185 = BoardDaemonCore(
                lambda: pl.Link(b185, timeout=0.02, tries=2),
                pathlib.Path(td) / "v185",
                beam_duty_pct=25,
                dry_beam_settle_s=0.0,
            )
            boot185 = core185.connect_and_reconcile()
            self.assertEqual(b185.pattern_mode, "short")
            self.assertTrue(boot185["pattern_mode_sync"]["synced"])
            self.assertFalse(any("cfg save" in c for c in b185.executed_commands))
            st185 = core185.handle_request(self.web, {"op": "get_status"})["data"]
            self.assertFalse(st185["supports_outdoor_shutter"])
            self.assertEqual(st185["exposure_mode"], "indoor")
            self.assertEqual(st185["shot_gain"], 8)

            # FW 1.85 graceful compatibility: Indoor succeeds with skipped=True; Outdoor -> CAPABILITY_UNAVAILABLE
            r_in85 = core185.handle_request(
                self.web,
                {"op": "set_exposure_mode", "params": {"exposure_mode": "indoor", "shot_gain": 4}},
            )
            self.assertTrue(r_in85["ok"], r_in85)
            self.assertTrue(r_in85["data"]["skipped"])
            self.assertFalse(r_in85["data"]["supports_outdoor_shutter"])
            self.assertEqual(r_in85["data"]["shot_gain"], 4)

            r_out85 = core185.handle_request(
                self.web,
                {"op": "set_exposure_mode", "params": {"exposure_mode": "outdoor", "outdoor_hold_us": 140}},
            )
            self.assertFalse(r_out85["ok"])
            self.assertEqual(r_out85["error"], "CAPABILITY_UNAVAILABLE")
            self.assertIn("FW 1.86+", r_out85["message"])
            self.assertEqual(core185.handle_request(self.web, {"op": "get_status"})["data"]["exposure_mode"], "indoor")

            # Deferred PIV writes must not smuggle an unverified outdoor mode into the next boot.
            timing_file = pathlib.Path(td) / "v185" / "session_timing.json"
            before = timing_file.read_bytes()
            deferred = core185.handle_request(self.web, {
                "op": "sync_optical_timing", "params": {"apply_now": False, "exposure_mode": "outdoor"},
            })
            self.assertEqual(deferred["error"], "INVALID_PARAMS")
            self.assertEqual(timing_file.read_bytes(), before)
            self.assertTrue(core185.handle_request(self.web, {"op": "sync_optical_timing"})["ok"])

            # Explicit operator choice of LUT is preserved across reconnect
            sup185 = core185.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            r_lut = core185.handle_request(
                self.web,
                {"op": "configure_optical_pilot", "params": {"confirm_optical_pilot": True, "pattern_mode": "lut"}},
            )
            self.assertTrue(r_lut["ok"], r_lut)
            self.assertTrue(core185.handle_request(self.web, {"op": "release_lease", "params": {"lease_id": sup185}})["ok"])
            b185_re = V174FakeBoardPort(version=(1 << 16) | 85, cap_flags=0x7F)
            b185_re.mic_mode = "only"
            b185_re.mic_pat = "putter"
            core185_re = BoardDaemonCore(
                lambda: pl.Link(b185_re, timeout=0.02, tries=2),
                pathlib.Path(td) / "v185",
                beam_duty_pct=25,
                dry_beam_settle_s=0.0,
            )
            core185_re.connect_and_reconcile()
            self.assertEqual(b185_re.pattern_mode, "lut")
            self.assertNotIn("shot cfg mode short", b185_re.executed_commands)
            self.assertEqual(core185_re.handle_request(self.web, {"op": "get_status"})["data"]["live_trigger_mode"],
                             "mic_putter")

            # 2) FW 1.86: outdoor shutter detection, live-armed set_exposure_mode, set_live_trigger_mode & fire_shot_probe
            b186 = V174FakeBoardPort(version=(1 << 16) | 86, cap_flags=0x7F)
            b186.supports_outdoor_shutter = True
            core186 = BoardDaemonCore(
                lambda: pl.Link(b186, timeout=0.02, tries=2),
                pathlib.Path(td) / "v186",
                beam_duty_pct=25,
                dry_beam_settle_s=0.0,
                sleep_fn=lambda _s: None,
            )
            core186.connect_and_reconcile()
            self.assertEqual(b186.pattern_mode, "short")
            st186 = core186.handle_request(self.web, {"op": "get_status"})["data"]
            self.assertTrue(st186["supports_outdoor_shutter"])
            self.assertEqual(st186["exposure_mode"], "indoor")
            self.assertEqual(st186["outdoor_hold_us"], 120)
            self.assertEqual(st186["outdoor_max_hold0_us"], 1500)

            # Arm LIVE strobe cleanly via supervised cal + handover -> SHOT_SESSION
            sup = core186.handle_request(self.web, {"op": "acquire_lease", "params": {"kind": "SUPERVISED_CAL"}})["data"]["lease_id"]
            for c in ("beam off", "adc 0 4096", "strobe live on confirm", "strobe gate 0", "strobe pulse 20", "strobe cal 9.0"):
                self.assertTrue(core186.handle_request(self.web, {"op": "run_supervised_cli", "params": {"command": c}})["ok"], c)
            self.assertTrue(
                core186.handle_request(
                    self.web,
                    {"op": "handover_live_session", "params": {"lease_id": sup, "confirm_continuous_live": True}},
                )["ok"]
            )
            cam_lid = core186.handle_request(self.cam, {"op": "acquire_lease", "params": {"kind": "SHOT_SESSION"}})["data"]["lease_id"]
            self.assertTrue(core186.handle_request(self.cam, {"op": "set_cameras_ready", "params": {"ready": True}})["ok"])
            self.assertTrue(b186.live_armed)

            # set_exposure_mode works WHILE strobe live is armed (shot is IDLE) without disarming strobe live!
            r_out = core186.handle_request(
                self.web,
                {
                    "op": "set_exposure_mode",
                    "params": {"exposure_mode": "outdoor", "outdoor_hold_us": 180, "outdoor_max_hold0_us": 1200, "shot_gain": 8},
                },
            )
            self.assertTrue(r_out["ok"], r_out)
            self.assertFalse(r_out["data"]["skipped"])
            self.assertEqual(b186.exposure_mode, "outdoor")
            self.assertEqual(b186.outdoor_hold_us, 180)
            self.assertEqual(b186.outdoor_max_hold0_us, 1200)
            self.assertTrue(b186.live_armed)
            # Bounds validation
            self.assertEqual(
                core186.handle_request(self.web, {"op": "set_exposure_mode", "params": {"exposure_mode": "outdoor", "outdoor_hold_us": 109}})["error"],
                "INVALID_PARAMS",
            )
            self.assertEqual(
                core186.handle_request(self.web, {"op": "set_exposure_mode", "params": {"exposure_mode": "indoor", "shot_gain": 6}})["error"],
                "INVALID_PARAMS",
            )

            # set_live_trigger_mode: optical_short -> mic_putter while LIVE armed (NEVER tears down strobe live!)
            self.assertEqual(
                core186.handle_request(self.web, {"op": "set_live_trigger_mode", "params": {"mode": "mic_putter"}})["error"],
                "PERMISSION_DENIED",
            )
            r_putt = core186.handle_request(self.cam, {"op": "set_live_trigger_mode", "params": {"mode": "mic_putter"}})
            self.assertTrue(r_putt["ok"], r_putt)
            self.assertEqual(r_putt["data"]["mode"], "mic_putter")
            self.assertTrue(r_putt["data"]["beam_off"])
            self.assertEqual(b186.mic_mode, "only")
            self.assertEqual(b186.mic_pat, "putter")
            self.assertTrue(b186.live_armed)
            self.assertNotIn("strobe live off", b186.executed_commands)

            # fire_shot_probe: OK + RATE_LIMITED (without latching reconcile_required!)
            r_prb_bad = core186.handle_request(self.cam, {"op": "fire_shot_probe", "params": {"width_us": 9}})
            self.assertEqual(r_prb_bad["error"], "INVALID_PARAMS")
            r_prb = core186.handle_request(self.cam, {"op": "fire_shot_probe", "params": {"width_us": 15}})
            self.assertTrue(r_prb["ok"], r_prb)
            self.assertGreater(r_prb["data"]["generation"], 0)
            self.assertLessEqual(r_prb["data"]["arm_ack_monotonic_ns"], r_prb["data"]["probe_ack_monotonic_ns"])
            self.assertIn("shot probe 15", b186.executed_commands)

            b186.probe_rate_limit_wait_ms = 1230
            r_rl = core186.handle_request(self.cam, {"op": "fire_shot_probe", "params": {"width_us": 15}})
            self.assertFalse(r_rl["ok"])
            self.assertEqual(r_rl["error"], "RATE_LIMITED")
            self.assertEqual(r_rl["wait_ms"], 1230)
            self.assertFalse(core186.leases.reconcile_required)
            b186.probe_rate_limit_wait_ms = None

            # Cached mode cannot authorize even a transient beam-on optical arm.
            b186.mic_mode = "log"
            n_cmd = len(b186.executed_commands)
            stale_arm = core186.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 0}}
            )
            self.assertEqual(stale_arm["error"], "TRIGGER_MODE_UNVERIFIED")
            self.assertNotIn("shot arm live", b186.executed_commands[n_cmd:])
            self.assertNotIn("beam on", b186.executed_commands[n_cmd:])
            b186.mic_mode = "only"

            # Arm LIVE in mic_putter mode with beam_duty_pct=0 -> succeeds with beam OFF!
            r_arm0 = core186.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 0}}
            )
            self.assertTrue(r_arm0["ok"], r_arm0)
            self.assertTrue(r_arm0["data"]["mic_only_beam_off"])
            self.assertEqual(r_arm0["data"]["beam_duty_pct"], 0)
            # Refused while armed
            self.assertEqual(
                core186.handle_request(self.cam, {"op": "set_live_trigger_mode", "params": {"mode": "optical_short"}})["error"],
                "BOARD_NOT_READY",
            )
            self.assertEqual(
                core186.handle_request(self.web, {"op": "set_exposure_mode", "params": {"exposure_mode": "indoor"}})["error"],
                "BOARD_NOT_READY",
            )
            self.assertTrue(core186.handle_request(self.cam, {"op": "disarm_shot"})["ok"])

            # Switch back to optical_short without strobe recalibration!
            r_opt = core186.handle_request(self.cam, {"op": "set_live_trigger_mode", "params": {"mode": "optical_short"}})
            self.assertTrue(r_opt["ok"], r_opt)
            self.assertEqual(b186.mic_mode, "log")
            self.assertTrue(b186.live_armed)
            # beam_duty_pct=0 refused in optical_short mode
            self.assertEqual(
                core186.handle_request(self.cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 0}})["error"],
                "INVALID_PARAMS",
            )
            # Normal 25% LIVE arm still works cleanly with preserved live_applied_beam_duty_pct
            r_arm25 = core186.handle_request(
                self.cam, {"op": "arm_shot", "params": {"strobe_live": True, "beam_duty_pct": 25}}
            )
            self.assertTrue(r_arm25["ok"], r_arm25)
            self.assertTrue(core186.handle_request(self.cam, {"op": "disarm_shot"})["ok"])
            self.assertTrue(core186.handle_request(self.cam, {"op": "release_lease", "params": {"lease_id": cam_lid}})["ok"])

            # Rebooted FW 1.86 board + restarted daemon restores persisted outdoor mode + short mode automatically!
            b186_re = V174FakeBoardPort(version=(1 << 16) | 86, cap_flags=0x7F)
            b186_re.supports_outdoor_shutter = True
            core186_re = BoardDaemonCore(
                lambda: pl.Link(b186_re, timeout=0.02, tries=2),
                pathlib.Path(td) / "v186",
                beam_duty_pct=25,
                dry_beam_settle_s=0.0,
            )
            core186_re.connect_and_reconcile()
            self.assertEqual(b186_re.pattern_mode, "short")
            self.assertEqual(b186_re.exposure_mode, "outdoor")
            self.assertEqual(b186_re.outdoor_hold_us, 180)
            self.assertEqual(b186_re.outdoor_max_hold0_us, 1200)

            # Fresh daemon state dir with drifted indoor default syncs outdoor cleanly when passed via sync_optical_timing
            b186_fresh = V174FakeBoardPort(version=(1 << 16) | 86, cap_flags=0x7F)
            b186_fresh.supports_outdoor_shutter = True
            core_fresh = BoardDaemonCore(
                lambda: pl.Link(b186_fresh, timeout=0.02, tries=2),
                pathlib.Path(td) / "v186_fresh",
                beam_duty_pct=25,
                dry_beam_settle_s=0.0,
            )
            core_fresh.connect_and_reconcile()
            r_sync_out = core_fresh.handle_request(
                self.web,
                {
                    "op": "sync_optical_timing",
                    "params": {
                        "piv_period_us": 8350,
                        "beam_path_mm": 38.0,
                        "exposure_mode": "outdoor",
                        "outdoor_hold_us": 160,
                        "outdoor_max_hold0_us": 1400,
                        "apply_now": True,
                    },
                },
            )
            self.assertTrue(r_sync_out["ok"], r_sync_out)
            self.assertEqual(r_sync_out["data"]["exposure_sync"]["exposure_mode"], "outdoor")
            self.assertEqual(b186_fresh.exposure_mode, "outdoor")
            self.assertEqual(b186_fresh.outdoor_hold_us, 160)
            self.assertEqual(b186_fresh.outdoor_max_hold0_us, 1400)

            # Warm reuse must re-read both the trigger and shutter even when
            # daemon settings already match SQLite but MCU RAM has changed.
            b186_fresh.live_armed = True
            b186_fresh.beam_cfg_duty_pm = 250
            b186_fresh.mic_mode = "only"
            b186_fresh.mic_pat = "putter"
            b186_fresh.exposure_mode = "indoor"
            b186_fresh.outdoor_hold_us = 120
            b186_fresh.cli_overrides["strobe live"] = (
                "live     : *** ARMED ***\n"
                "staircase: proven to level 437 (42.68 %); may raise to 462 (45.12 %, TP3 5.60 V)\n"
                "cap      : level 462 (45.12 %, TP3 5.60 V), from 'strobe cal'\n"
                "may fire : yes\n"
                "cal      : 9.00 A -> level 437 (42.68 %), confirmation mean 8.999 A, within 5 %.\n"
            )
            reuse = core_fresh.handle_request(self.web, {"op": "reuse_live_session", "params": {
                "confirm_continuous_live": True, "target_amps": 9.0, "beam_path_mm": 38.0,
                "exposure_mode": "outdoor", "outdoor_hold_us": 160, "outdoor_max_hold0_us": 1400,
            }})
            self.assertTrue(reuse["ok"] and reuse["data"]["reused"], reuse)
            self.assertEqual(reuse["data"]["exposure_sync"]["outdoor_hold_us"], 160)
            self.assertEqual((b186_fresh.exposure_mode, b186_fresh.outdoor_hold_us), ("outdoor", 160))
            self.assertEqual(core_fresh.handle_request(self.web, {"op": "get_status"})["data"]["live_trigger_mode"],
                             "mic_putter")
            self.assertTrue(core_fresh.handle_request(self.web, {"op": "disarm_live_session"})["ok"])

            # A downgrade must not let the pre-live path attest a persisted outdoor session as indoor.
            downgraded = BoardDaemonCore(
                lambda: pl.Link(b185_re, timeout=0.02, tries=2),
                pathlib.Path(td) / "v186", dry_beam_settle_s=0.0,
            )
            downgraded.connect_and_reconcile()
            refused = downgraded.handle_request(self.web, {"op": "sync_optical_timing", "params": {"apply_now": True}})
            self.assertEqual(refused["error"], "CAPABILITY_UNAVAILABLE")
            self.assertNotIn("strobe live on confirm", b185_re.executed_commands)

    def test_v1861_exposure_mode_order_safe_mcu_writes(self) -> None:
        """Fix D: raising max_hold0 writes max_hold0 before hold; lowering writes hold before max_hold0."""
        with tempfile.TemporaryDirectory() as td:
            b186 = V174FakeBoardPort(version=(1 << 16) | 86, cap_flags=0x7F)
            b186.supports_outdoor_shutter = True
            b186.outdoor_hold_us = 120
            b186.outdoor_max_hold0_us = 150
            b186.exposure_mode = "indoor"
            core = BoardDaemonCore(
                lambda: pl.Link(b186, timeout=0.02, tries=2),
                pathlib.Path(td) / "order_safe",
                beam_duty_pct=25,
                dry_beam_settle_s=0.0,
            )
            core.connect_and_reconcile()

            # Reset MCU to a tight window (hold=120, max_hold0=150) and raise both to (250, 1500):
            # writing hold=250 first would violate hold <= max_hold0 (250 > 150) and be refused!
            b186.outdoor_hold_us = 120
            b186.outdoor_max_hold0_us = 150
            b186.exposure_mode = "indoor"
            n0 = len(b186.executed_commands)
            r_raise = core.handle_request(
                self.web,
                {
                    "op": "set_exposure_mode",
                    "params": {
                        "exposure_mode": "outdoor",
                        "outdoor_hold_us": 250,
                        "outdoor_max_hold0_us": 1500,
                    },
                },
            )
            self.assertTrue(r_raise["ok"], r_raise)
            raise_cmds = [c for c in b186.executed_commands[n0:] if c.startswith("shot pat piv_")]
            self.assertEqual(
                raise_cmds,
                [
                    "shot pat piv_outdoor_max_hold0_us 1500",
                    "shot pat piv_outdoor_hold_us 250",
                    "shot pat piv_exposure_mode outdoor",
                ],
            )
            self.assertEqual((b186.outdoor_hold_us, b186.outdoor_max_hold0_us, b186.exposure_mode), (250, 1500, "outdoor"))

            # Lowering from (250, 1500) -> (120, 200) MUST write hold=120 before max_hold0=200!
            n1 = len(b186.executed_commands)
            r_lower = core.handle_request(
                self.web,
                {
                    "op": "set_exposure_mode",
                    "params": {
                        "exposure_mode": "indoor",
                        "outdoor_hold_us": 120,
                        "outdoor_max_hold0_us": 200,
                    },
                },
            )
            self.assertTrue(r_lower["ok"], r_lower)
            lower_cmds = [c for c in b186.executed_commands[n1:] if c.startswith("shot pat piv_")]
            self.assertEqual(
                lower_cmds,
                [
                    "shot pat piv_outdoor_hold_us 120",
                    "shot pat piv_outdoor_max_hold0_us 200",
                    "shot pat piv_exposure_mode indoor",
                ],
            )
            self.assertEqual((b186.outdoor_hold_us, b186.outdoor_max_hold0_us, b186.exposure_mode), (120, 200, "indoor"))

            # Each field is legal by itself. Either write order could otherwise
            # change the MCU on the first command before it refuses the second.
            for hold, h0 in ((400, 300), (180, 150)):
                with self.subTest(hold=hold, h0=h0):
                    start = len(b186.executed_commands)
                    refused = core.handle_request(self.web, {
                        "op": "set_exposure_mode",
                        "params": {"exposure_mode": "outdoor", "outdoor_hold_us": hold, "outdoor_max_hold0_us": h0},
                    })
                    self.assertEqual(refused.get("error"), "INVALID_PARAMS", refused)
                    self.assertFalse(any(c.startswith("shot pat piv_") for c in b186.executed_commands[start:]))
                    self.assertEqual((b186.outdoor_hold_us, b186.outdoor_max_hold0_us, b186.exposure_mode),
                                     (120, 200, "indoor"))

            # No safe ordering can be inferred from a missing ceiling.
            start = len(b186.executed_commands)
            with core._uart_lock:
                result = core._apply_exposure_mode_to_mcu_locked(
                    "outdoor", 250, 1500, cur_piv_output="piv : on (period=8350 exp=indoor out_hold=120)\n"
                )
            self.assertFalse(result["synced"])
            self.assertEqual(b186.executed_commands[start:], [])


if __name__ == "__main__":
    unittest.main()
