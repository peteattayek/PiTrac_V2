# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Reviewed A/B TBYB OTA orchestration, LINK_HIST 16-word deltas, and shutdown check parser.

Implements Rev 3.1 §5 B2 against Hardware/firmware/src/fw_update.h, telemetry.h,
and pitrac_link.py (image 1.23):
- Manifest / expected SHA-256 verification before staging.
- Partition check (NO_SLOT fails cleanly); existing-staged refusal (V120-F1).
- Non-newer version warning & explicit operator acknowledgement (explaining
  rollback-partner erasure when new_version <= running_version).
- Durable fsync of OTA intent + prior 16-word LINK_HIST snapshot BEFORE UPD_APPLY.
- APPLY_UNCERTAIN latched on ambiguous apply return — NEVER blindly re-applies.
- Preserves ALL fw_update.h outcomes:
    TRIAL_BOUGHT_OK, INSTALLED_WITHOUT_TRIAL, ROLLED_BACK, INSTALL_FAILED, CLEANUP_FAILED.
- Parses stdout verdict text of `pitrac-rpi5-on.shutdown check` (NEVER exit code 0 alone!).
"""

from __future__ import annotations

import hashlib
import json
import pathlib
import re
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from typing import Any, Callable, Dict, List, Optional

from . import pitrac_link
from .ticket_journal import atomic_write_json

# 16-word LINK_HIST indices matching Hardware/firmware/src/telemetry.h & pitrac_link.HIST_NAMES
HIST_IDX_BOOTS = 0
HIST_IDX_WATCHDOG = 1
HIST_IDX_SHUTDOWN_REQ = 2
HIST_IDX_SHUTDOWN_CLEAN = 3
HIST_IDX_SHUTDOWN_TIMEOUT = 4
HIST_IDX_UNREQUESTED_DOWN = 5
HIST_IDX_PI_REBOOT_BACK_UP = 6
HIST_IDX_POWER_CUT = 7
HIST_IDX_FAULTS = 8
HIST_IDX_LAST_FAULT = 9
HIST_IDX_LAST_FAULT_S = 10
HIST_IDX_LAST_FAULT_BOOT = 11


class OtaError(Exception):
    def __init__(self, code: str, message: str, detail: Optional[Dict[str, Any]] = None) -> None:
        super().__init__(message)
        self.code = code
        self.message = message
        self.detail = detail or {}


@dataclass
class OtaIntent:
    target_version: int
    target_version_str: str
    expected_sha256: str
    prior_version: int
    prior_version_str: str
    prior_partition: str
    prior_hist_words: List[int]
    state: str  # STAGING | APPLYING | ACCEPTED | APPLY_UNCERTAIN | RECONCILED | ABORTED
    created_at: str
    updated_at: str
    note: str = ""


def parse_shutdown_check_output(stdout_text: str) -> Dict[str, Any]:
    """Parse stdout verdict text of `pitrac-rpi5-on.shutdown check`.

    IMPORTANT (Rev 3.1 §5 B2): `pitrac-rpi5-on.shutdown check` returns exit code 0
    for BOTH safe and NOT-safe verdicts. Callers MUST inspect stdout text!
    """
    text = (stdout_text or "").strip()
    if not text:
        return {"parsed": False, "safe_to_drop_rpi5_on": False, "verdict": "UNPARSEABLE", "raw": text}

    if re.search(r"pitrac:\s+NOT\s+safe\b", text, re.IGNORECASE):
        return {"parsed": True, "safe_to_drop_rpi5_on": False, "verdict": "NOT_SAFE", "raw": text}
    if re.search(r"pitrac:\s+safe\b", text, re.IGNORECASE):
        return {"parsed": True, "safe_to_drop_rpi5_on": True, "verdict": "SAFE", "raw": text}

    return {"parsed": False, "safe_to_drop_rpi5_on": False, "verdict": "UNPARSEABLE", "raw": text}


def compute_hist_deltas(before_words: List[int], after_words: List[int]) -> Dict[str, Any]:
    """Compute signed 32-bit-safe deltas across the 16-word LINK_HIST snapshot."""
    if len(before_words) != 16 or len(after_words) != 16:
        raise ValueError("LINK_HIST must contain exactly 16 u32 words")
    deltas = [(after_words[i] - before_words[i]) & 0xFFFFFFFF for i in range(16)]
    summary = {
        "boots": deltas[HIST_IDX_BOOTS],
        "watchdog_boots": deltas[HIST_IDX_WATCHDOG],
        "shutdown_requests": deltas[HIST_IDX_SHUTDOWN_REQ],
        "shutdown_clean": deltas[HIST_IDX_SHUTDOWN_CLEAN],
        "shutdown_timeout": deltas[HIST_IDX_SHUTDOWN_TIMEOUT],
        "unrequested_down": deltas[HIST_IDX_UNREQUESTED_DOWN],
        "pi_reboot_back_up": deltas[HIST_IDX_PI_REBOOT_BACK_UP],
        "power_cuts": deltas[HIST_IDX_POWER_CUT],
        "faults": deltas[HIST_IDX_FAULTS],
        "raw_deltas": deltas,
    }
    summary["clean_board_shutdown_verified"] = (
        summary["shutdown_requests"] >= 1
        and summary["shutdown_clean"] >= 1
        and summary["shutdown_timeout"] == 0
        and summary["power_cuts"] == 0
    )
    return summary


def classify_upd_status(upd: Dict[str, Any]) -> Dict[str, Any]:
    """Classify UPD_STATUS faithfully into all distinct fw_update.h outcomes."""
    res = int(upd.get("result", 0))
    detail = int(upd.get("detail", 0))
    from_v = pitrac_link.vstr(int(upd.get("from", 0)))
    to_v = pitrac_link.vstr(int(upd.get("to", 0)))
    human = pitrac_link.result_detail(res, detail)

    if res == 0:
        outcome = "NONE"
        recovery = ""
    elif res == 1:  # installed
        outcome = "TRIAL_BOUGHT_OK" if detail == 0 else "INSTALLED_WITHOUT_TRIAL"
        recovery = (
            ""
            if detail == 0
            else "Image was launched without a try-before-you-buy trial; verify partition health."
        )
    elif res == 2:  # ROLLED BACK
        outcome = "ROLLED_BACK"
        recovery = f"Update {from_v} -> {to_v} rolled back: {human}"
    elif res == 3:  # INSTALL FAILED
        err = pitrac_link.err_name(detail)
        if err == "CLEANUP":
            outcome = "CLEANUP_FAILED"
            recovery = (
                "CRITICAL: Failed install could NOT clear the partner partition. "
                "DO NOT reset or power-cycle the board except into BOOTSEL to reflash over USB "
                "(BENCH_P8_PI.md §8.9). Never auto-reset!"
            )
        else:
            outcome = "INSTALL_FAILED"
            recovery = f"Install failed ({err}): {human}"
    else:
        outcome = "UNKNOWN"
        recovery = f"Unrecognized UPD_STATUS result={res} detail={detail}"

    return {
        "outcome": outcome,
        "from_version": from_v,
        "to_version": to_v,
        "detail_code": detail,
        "detail_text": human,
        "recovery_action": recovery,
        "auto_reset_forbidden": outcome == "CLEANUP_FAILED",
    }


class OtaOrchestrator:
    """Manages reviewed A/B TBYB firmware updates on the single serialized UART link."""

    def __init__(self, state_path: pathlib.Path) -> None:
        self.state_path = pathlib.Path(state_path)
        self.intent: Optional[OtaIntent] = self._load_intent()

    def _load_intent(self) -> Optional[OtaIntent]:
        if not self.state_path.exists():
            return None
        raw = json.loads(self.state_path.read_text(encoding="utf-8"))
        if not raw:
            return None
        return OtaIntent(**raw)

    def _save_intent(self, intent: OtaIntent) -> None:
        intent.updated_at = datetime.now(timezone.utc).isoformat()
        self.intent = intent
        atomic_write_json(self.state_path, asdict(intent))

    def preflight(
        self,
        link: pitrac_link.Link,
        image_path: pathlib.Path,
        expected_sha256: str,
        *,
        allow_non_newer: bool = False,
    ) -> Dict[str, Any]:
        """Validate image hash/TBYB header, board layout, existing staging, and version ordering."""
        if self.intent is not None and self.intent.state == "APPLY_UNCERTAIN":
            raise OtaError(
                "APPLY_UNCERTAIN",
                "Previous UPD_APPLY outcome was uncertain. Reconcile via ota_reconcile / upd-status first; "
                "refusing to start a new update or blindly re-apply.",
            )

        data = pitrac_link.load_image(str(image_path))
        actual_sha = hashlib.sha256(data).hexdigest().upper()
        want_sha = expected_sha256.strip().upper()
        if not want_sha or actual_sha != want_sha:
            raise OtaError(
                "MANIFEST_MISMATCH",
                f"Image SHA-256 mismatch: expected {want_sha}, got {actual_sha}",
            )

        try:
            img = pitrac_link.check_image(data)
        except pitrac_link.UpdateError as exc:
            raise OtaError("INVALID_IMAGE", str(exc)) from exc

        ping = link.ping()
        if ping["proto"] not in pitrac_link.UPDATE_PROTOS:
            raise OtaError("UNSUPPORTED_PROTO", f"Board protocol {ping['proto']} unsupported for OTA")

        info = link.info()
        if not info["partitioned"]:
            raise OtaError("NO_SLOT", pitrac_link.EXPLAIN["NO_SLOT"])

        try:
            pitrac_link.check_image(data, min(info["capacity"], info["other_size"]))
        except pitrac_link.UpdateError as exc:
            raise OtaError("SIZE", str(exc)) from exc

        upd = link.upd_status()
        if upd["state"] != 0:
            state_name = pitrac_link.STATES[upd["state"]] if upd["state"] < len(pitrac_link.STATES) else "?"
            raise OtaError(
                "ALREADY_STAGED",
                f"Board already holds an update (state={state_name}). Refusing to overwrite or drop it.",
            )

        new_ver = (img["version"][0] << 16) | img["version"][1]
        cur_ver = int(info["version"])
        non_newer = new_ver <= cur_ver
        warning = ""
        if non_newer:
            warning = (
                f"{pitrac_link.vstr(new_ver)} is not newer than running {pitrac_link.vstr(cur_ver)}. "
                "Installing a non-newer version can erase the rollback partner once bought (always if older, "
                "or if equal and running in A)."
            )
            if not allow_non_newer:
                raise OtaError(
                    "NON_NEWER_ACK_REQUIRED",
                    warning,
                    detail={"running_version": pitrac_link.vstr(cur_ver), "target_version": pitrac_link.vstr(new_ver)},
                )

        run_part = "A" if info["run_start"] < info["other_start"] else "B"
        return {
            "ok": True,
            "data": data,
            "sha256": actual_sha,
            "target_version": new_ver,
            "target_version_str": pitrac_link.vstr(new_ver),
            "running_version": cur_ver,
            "running_version_str": pitrac_link.vstr(cur_ver),
            "running_partition": run_part,
            "non_newer": non_newer,
            "warning": warning,
        }

    def stage_and_apply(
        self,
        link: pitrac_link.Link,
        image_path: pathlib.Path,
        expected_sha256: str,
        *,
        allow_non_newer: bool = False,
        poweroff_fn: Optional[Callable[[], str]] = None,
    ) -> Dict[str, Any]:
        """Execute reviewed preflight -> durable intent -> stage -> APPLY -> orderly poweroff."""
        pf = self.preflight(link, image_path, expected_sha256, allow_non_newer=allow_non_newer)
        prior_hist = link.hist()
        now_iso = datetime.now(timezone.utc).isoformat()
        intent = OtaIntent(
            target_version=pf["target_version"],
            target_version_str=pf["target_version_str"],
            expected_sha256=pf["sha256"],
            prior_version=pf["running_version"],
            prior_version_str=pf["running_version_str"],
            prior_partition=pf["running_partition"],
            prior_hist_words=list(prior_hist),
            state="STAGING",
            created_at=now_iso,
            updated_at=now_iso,
        )
        self._save_intent(intent)

        begun_mark = link.bytes_out
        try:
            staged_ver = pitrac_link.send_image(link, pf["data"], out=lambda _msg: None)
            if staged_ver != pf["target_version"]:
                raise OtaError(
                    "VERSION_MISMATCH",
                    f"Board read staged version {pitrac_link.vstr(staged_ver)}, expected {pf['target_version_str']}",
                )
        except Exception as exc:
            if link.bytes_out > begun_mark:
                try:
                    link.abort()
                except Exception:
                    pass
            intent.state = "ABORTED"
            intent.note = f"staging failed: {exc}"
            self._save_intent(intent)
            if isinstance(exc, OtaError):
                raise
            raise OtaError("STAGE_FAILED", str(exc)) from exc

        # Durably record APPLYING before transmitting UPD_APPLY
        intent.state = "APPLYING"
        self._save_intent(intent)

        at_bytes = link.bytes_out
        retries_before = link.retries
        try:
            st = link.apply()
        except (pitrac_link.LinkError, OSError) as exc:
            if isinstance(exc, pitrac_link.WriteFailure) and link.bytes_out == at_bytes:
                try:
                    link.abort()
                except Exception:
                    pass
                intent.state = "ABORTED"
                intent.note = f"apply never went out: {exc}"
                self._save_intent(intent)
                raise OtaError("APPLY_NOT_SENT", str(exc)) from exc
            # Uncertain apply: NEVER drop staging, NEVER blindly re-apply!
            intent.state = "APPLY_UNCERTAIN"
            intent.note = f"uncertain apply reply: {exc}"
            self._save_intent(intent)
            raise OtaError(
                "APPLY_UNCERTAIN",
                "UPD_APPLY outcome uncertain; staging preserved and re-apply blocked until reconciled via upd-status.",
            ) from exc

        if st != 0:
            if link.retries != retries_before:
                intent.state = "APPLY_UNCERTAIN"
                intent.note = f"retry returned {pitrac_link.err_name(st)}"
                self._save_intent(intent)
                raise OtaError(
                    "APPLY_UNCERTAIN",
                    "UPD_APPLY retry received refusal after possible earlier acceptance; reconcile via upd-status.",
                )
            try:
                link.abort()
            except Exception:
                pass
            intent.state = "ABORTED"
            intent.note = f"apply refused: {pitrac_link.err_name(st)}"
            self._save_intent(intent)
            raise OtaError("APPLY_REFUSED", f"UPD_APPLY refused: {pitrac_link.err_name(st)}")

        intent.state = "ACCEPTED"
        self._save_intent(intent)

        # Request orderly systemctl poweroff (NEVER drop BCM22 directly!)
        poweroff_result = poweroff_fn() if poweroff_fn is not None else "deferred to board gpio-shutdown"
        return {
            "status": "ACCEPTED",
            "target_version": intent.target_version_str,
            "prior_version": intent.prior_version_str,
            "warning": pf["warning"],
            "poweroff": poweroff_result,
        }

    def reconcile(self, link: pitrac_link.Link) -> Dict[str, Any]:
        """Post-return reconciliation using INFO, UPD_STATUS, and 16-word LINK_HIST deltas."""
        info = link.info()
        upd = link.upd_status()
        hist = link.hist()
        classified = classify_upd_status(upd)

        hist_deltas: Optional[Dict[str, Any]] = None
        if self.intent is not None and len(self.intent.prior_hist_words) == 16:
            hist_deltas = compute_hist_deltas(self.intent.prior_hist_words, hist)

        if self.intent is not None:
            # Clear APPLY_UNCERTAIN once board is idle and we have an authoritative UPD_STATUS.
            if upd["state"] == 0:
                self.intent.state = "RECONCILED"
                self.intent.note = classified["outcome"]
                self._save_intent(self.intent)

        return {
            "running_version": pitrac_link.vstr(info["version"]),
            "stamp": info["stamp"],
            "partitioned": info["partitioned"],
            "trial": info["trial"],
            "bought": info["bought"],
            "upd_state": pitrac_link.STATES[upd["state"]] if upd["state"] < len(pitrac_link.STATES) else "?",
            "classification": classified,
            "hist_deltas": hist_deltas,
            "intent_state": self.intent.state if self.intent else None,
        }
