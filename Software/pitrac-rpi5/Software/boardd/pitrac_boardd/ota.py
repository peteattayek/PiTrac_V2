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
import os
import pathlib
import re
import shutil
import stat
import struct
import time
from dataclasses import asdict, dataclass, replace
from datetime import datetime, timezone
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

from . import pitrac_link
from .ticket_journal import atomic_write_json

MAX_OTA_IMAGE_BYTES = 1016 * 1024  # 1,016 KiB (1,040,384 B: A/B slot minus 8 KiB config_store)
DEFAULT_APPROVED_OTA_DIRS: Tuple[str, ...] = (
    "/var/lib/pitrac/ota_images",
    "/usr/lib/pitrac/boardd/ota_images",
)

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
    state: str  # STAGING | APPLYING | ACCEPTED | APPLY_UNCERTAIN | RECONCILED | RECONCILED_FAILED | ABORTED
    created_at: str
    updated_at: str
    note: str = ""
    # A confirmed MCU cancellation can have no corresponding host transfer/manifest.
    last_aborted_stage_version: Optional[int] = None
    # Pre-attempt MCU UPD_STATUS terminal note snapshot (distinguishes new same-boot failure vs stale note).
    prior_upd_result: Optional[int] = None
    prior_upd_detail: Optional[int] = None
    prior_upd_from: Optional[int] = None
    prior_upd_to: Optional[int] = None
    # An actual in-flight read after our APPLY ACK saw the old DONE note disappear.
    post_ack_note_cleared: bool = False

    @property
    def matching_prior_failure(self) -> bool:
        return (self.prior_upd_result == 3 and self.prior_upd_from == self.prior_version
                and self.prior_upd_to == self.target_version)

    @property
    def observed_abort_only(self) -> bool:
        return (self.state == "ABORTED" and self.prior_partition == "?"
                and self.last_aborted_stage_version is not None)

    @property
    def unknown_target(self) -> bool:
        return self.target_version == 0 and self.prior_partition == "?" and not self.observed_abort_only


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


def _read_confined_ota_image(
    image_path: pathlib.Path,
    allowed_dirs: Sequence[pathlib.Path],
    *,
    max_bytes: int = MAX_OTA_IMAGE_BYTES,
) -> Tuple[pathlib.Path, bytes]:
    """Read an OTA image strictly from an approved staging directory (regular file, O_NOFOLLOW, <= 1016 KiB)."""
    raw_str = str(image_path or "").strip()
    if not raw_str:
        raise OtaError("INVALID_PATH", "OTA image path is empty")
    candidate = pathlib.Path(raw_str)
    if any(part == ".." for part in candidate.parts):
        raise OtaError("PATH_OUTSIDE_STAGING", "OTA image path must not contain '..' traversal segments")

    approved_roots = [pathlib.Path(d).resolve() for d in allowed_dirs if str(d).strip()]
    if not approved_roots:
        raise OtaError("PATH_OUTSIDE_STAGING", "No approved OTA staging directories configured")

    # Reject symlinked target directly before resolving; also verify resolved path stays inside an approved root.
    if candidate.is_symlink():
        raise OtaError("SYMLINK_REJECTED", f"Refusing symlinked OTA image path: {candidate}")

    # Resolve parent and check no intermediate path segment beneath the matched root is a symlink.
    try:
        resolved = candidate.resolve(strict=True)
    except OSError as exc:
        raise OtaError("IMAGE_NOT_FOUND", f"OTA image not accessible: {exc}") from exc

    matched_root: Optional[pathlib.Path] = None
    for root in approved_roots:
        try:
            if resolved.is_relative_to(root) and resolved != root:
                matched_root = root
                break
        except ValueError:
            continue
    if matched_root is None:
        raise OtaError(
            "PATH_OUTSIDE_STAGING",
            f"OTA image '{candidate}' is outside approved staging directories",
        )

    # Walk components under matched_root on the raw (un-resolved) parent chain to reject directory symlinks.
    rel_parts = resolved.relative_to(matched_root).parts
    walk = matched_root
    for part in rel_parts:
        walk = walk / part
        if walk.is_symlink():
            raise OtaError("SYMLINK_REJECTED", f"Refusing symlink component in OTA path: {walk}")

    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0)
    try:
        if os.name == "posix":
            # Anchor every lookup beneath an opened staging root. Path.resolve
            # alone does not pin the parent directory between check and open.
            dir_flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
            parent_fd = os.open(str(matched_root), dir_flags)
            try:
                for component in rel_parts[:-1]:
                    child_fd = os.open(component, dir_flags, dir_fd=parent_fd)
                    os.close(parent_fd)
                    parent_fd = child_fd
                fd = os.open(rel_parts[-1], flags, dir_fd=parent_fd)
            finally:
                os.close(parent_fd)
        else:
            fd = os.open(str(walk), flags)
    except OSError as exc:
        raise OtaError("IMAGE_OPEN_FAILED", f"Cannot safely open OTA image '{walk}': {exc}") from exc

    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise OtaError("NOT_REGULAR_FILE", f"OTA image '{walk}' is not a regular file")
        if st.st_size <= 0 or st.st_size > max_bytes:
            raise OtaError(
                "INVALID_SIZE",
                f"OTA image size {st.st_size} bytes is outside allowed 1..{max_bytes} byte range",
            )
        chunks: List[bytes] = []
        total = 0
        while True:
            chunk = os.read(fd, min(65536, (max_bytes + 1) - total))
            if not chunk:
                break
            total += len(chunk)
            if total > max_bytes:
                raise OtaError("INVALID_SIZE", f"OTA image exceeds {max_bytes} byte hard read cap")
            chunks.append(chunk)
        raw = b"".join(chunks)
    finally:
        os.close(fd)

    if not raw:
        raise OtaError("INVALID_SIZE", "OTA image file is empty")
    if walk.suffix.lower() == ".uf2":
        try:
            raw = pitrac_link.uf2_to_bin(raw)
        except pitrac_link.UpdateError as exc:
            raise OtaError("INVALID_IMAGE", str(exc)) from exc
    return walk, raw


class OtaOrchestrator:
    """Manages reviewed A/B TBYB firmware updates on the single serialized UART link."""

    def __init__(
        self,
        state_path: pathlib.Path,
        *,
        allowed_image_dirs: Optional[Sequence[pathlib.Path | str]] = None,
        max_image_bytes: int = MAX_OTA_IMAGE_BYTES,
    ) -> None:
        self.state_path = pathlib.Path(state_path)
        self.allowed_image_dirs: Tuple[pathlib.Path, ...] = tuple(
            pathlib.Path(d)
            for d in (allowed_image_dirs if allowed_image_dirs is not None else DEFAULT_APPROVED_OTA_DIRS)
        )
        self.max_image_bytes = int(max_image_bytes)
        self.corrupt_on_load: bool = False
        self.corrupt_reason: str = ""
        self.intent: Optional[OtaIntent] = self._load_intent()

    def _quarantine_corrupt_state(self, exc: Exception) -> None:
        self.corrupt_on_load = True
        self.corrupt_reason = f"Corrupt OTA state file {self.state_path.name}: {exc}"
        try:
            quarantine = self.state_path.with_name(f"{self.state_path.name}.corrupt.{time.time_ns()}")
            # Never remove the last evidence before the replacement sentinel commits.
            shutil.copyfile(self.state_path, quarantine)
        except OSError:
            pass

    def _load_intent(self) -> Optional[OtaIntent]:
        if not self.state_path.exists():
            return None
        try:
            raw = json.loads(self.state_path.read_text(encoding="utf-8"))
            if not isinstance(raw, dict):
                raise ValueError("ota_intent root must be a JSON object")
            intent = OtaIntent(**raw)
            if (intent.state not in {"STAGING", "APPLYING", "ACCEPTED", "APPLY_UNCERTAIN", "ABORTED", "RECONCILED", "RECONCILED_FAILED", "RECONCILE_MISMATCH", "INSPECTED_UNVERIFIED"}
                or type(intent.target_version) is not int or type(intent.prior_version) is not int
                or not isinstance(intent.prior_hist_words, list)
                or any(type(n) is not int or not 0 <= n <= 0xffffffff for n in intent.prior_hist_words)):
                raise ValueError("Invalid OTA intent state or counters")
            observed = intent.last_aborted_stage_version
            if observed is not None and (type(observed) is not int or not 0 <= observed <= 0xffffffff):
                raise ValueError("Invalid observed staged version")
            prior_upd_fields = (
                intent.prior_upd_result,
                intent.prior_upd_detail,
                intent.prior_upd_from,
                intent.prior_upd_to,
            )
            if any(v is not None for v in prior_upd_fields):
                if (
                    any(type(v) is not int for v in prior_upd_fields)
                    or not 0 <= intent.prior_upd_result <= 0xFF
                    or not 0 <= intent.prior_upd_detail <= 0xFF
                    or not 0 <= intent.prior_upd_from <= 0xFFFFFFFF
                    or not 0 <= intent.prior_upd_to <= 0xFFFFFFFF
                ):
                    raise ValueError("Invalid prior UPD_STATUS snapshot")
            witness_states = {"ACCEPTED", "RECONCILED_FAILED", "RECONCILED", "RECONCILE_MISMATCH"}
            if type(intent.post_ack_note_cleared) is not bool or (
                intent.post_ack_note_cleared and (not intent.matching_prior_failure or intent.state not in witness_states)
            ):
                raise ValueError("Invalid post-APPLY note-clear witness")
            if intent.observed_abort_only:
                if not (intent.target_version == observed
                        and intent.target_version_str == pitrac_link.vstr(intent.target_version)
                        and intent.prior_partition == "?" and intent.prior_version == 0
                        and intent.prior_version_str == "?" and intent.expected_sha256 == ""
                        and not intent.prior_hist_words):
                    raise ValueError("Invalid observed-stage abort receipt")
            elif not intent.unknown_target and (
                intent.prior_partition not in ("A", "B") or len(intent.prior_hist_words) != 16
                or not 0 <= intent.prior_version <= 0xffffffff or not 0 <= intent.target_version <= 0xffffffff
                or not re.fullmatch(r"[0-9A-Fa-f]{64}", intent.expected_sha256)
            ):
                raise ValueError("Incomplete OTA intent identity or boot evidence")
            return intent
        except (json.JSONDecodeError, KeyError, TypeError, ValueError, OSError) as exc:
            self._quarantine_corrupt_state(exc)
            now_iso = datetime.now(timezone.utc).isoformat()
            sentinel = OtaIntent(
                target_version=0,
                target_version_str="0.0",
                expected_sha256="",
                prior_version=0,
                prior_version_str="0.0",
                prior_partition="?",
                prior_hist_words=[],
                state="APPLY_UNCERTAIN",
                created_at=now_iso,
                updated_at=now_iso,
                note=self.corrupt_reason,
            )
            self._save_intent(sentinel)  # A second restart must not drop the uncertainty latch.
            return sentinel

    def _save_intent(self, intent: OtaIntent) -> None:
        # stage_and_apply continues mutating its working intent. Publish a detached
        # snapshot only after the write succeeds, so a failed transition cannot
        # change the live recovery phase while the durable journal stays behind.
        payload = asdict(intent)
        payload["updated_at"] = datetime.now(timezone.utc).isoformat()
        for opt_field in (
            "last_aborted_stage_version",
            "prior_upd_result",
            "prior_upd_detail",
            "prior_upd_from",
            "prior_upd_to",
        ):
            if payload.get(opt_field) is None:
                del payload[opt_field]  # Keep the normal transfer/sentinel format unchanged.
        if not intent.post_ack_note_cleared:
            del payload["post_ack_note_cleared"]
        atomic_write_json(self.state_path, payload)
        self.intent = OtaIntent(**payload)

    def _remember_active_apply(self, upd: Dict[str, Any]) -> None:
        intent = self.intent
        if (intent is not None and intent.state == "ACCEPTED" and intent.matching_prior_failure
                and not intent.post_ack_note_cleared and intent.last_aborted_stage_version is None
                and upd.get("state") in (3, 4)  # ARMED / INSTALLING
                and upd.get("version") == intent.target_version and 0 < upd.get("size", 0) == upd.get("received")
                and all(upd.get(k) == 0 for k in ("status", "error", "result", "detail", "from", "to"))):
            # fwu_status publishes no terminal tuple during NOTE_ARMED. If the same
            # failure later returns on this boot, we have observed two distinct notes.
            self._save_intent(replace(intent, post_ack_note_cleared=True))

    def preflight(
        self,
        link: pitrac_link.Link,
        image_path: pathlib.Path,
        expected_sha256: str,
        *,
        allow_non_newer: bool = False,
    ) -> Dict[str, Any]:
        """Validate image hash/TBYB header, board layout, existing staging, and version ordering."""
        if self.intent is not None and (
            self.intent.state in ("APPLYING", "ACCEPTED", "APPLY_UNCERTAIN", "RECONCILE_MISMATCH")
            or (self.intent.unknown_target
                and self.intent.state != "INSPECTED_UNVERIFIED")
        ):
            raise OtaError(
                "APPLY_UNCERTAIN",
                "Previous OTA outcome is uncertain or unreconciled. Reconcile via ota_reconcile / upd-status first; "
                "refusing to start a new update or blindly re-apply.",
            )

        resolved_path, data = _read_confined_ota_image(
            pathlib.Path(image_path),
            self.allowed_image_dirs,
            max_bytes=self.max_image_bytes,
        )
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

        if classify_upd_status(upd)["auto_reset_forbidden"]:
            raise OtaError("CLEANUP_FAILED", "MCU reports failed cleanup; refusing a new update")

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
            if allow_non_newer is not True:
                raise OtaError(
                    "NON_NEWER_ACK_REQUIRED",
                    warning,
                    detail={"running_version": pitrac_link.vstr(cur_ver), "target_version": pitrac_link.vstr(new_ver)},
                )

        run_part = "A" if info["run_start"] < info["other_start"] else "B"
        return {
            "ok": True,
            "data": data,
            "resolved_path": str(resolved_path),
            "sha256": actual_sha,
            "target_version": new_ver,
            "target_version_str": pitrac_link.vstr(new_ver),
            "running_version": cur_ver,
            "running_version_str": pitrac_link.vstr(cur_ver),
            "running_partition": run_part,
            "non_newer": non_newer,
            "warning": warning,
            "prior_upd": {
                "result": int(upd.get("result", 0)),
                "detail": int(upd.get("detail", 0)),
                "from": int(upd.get("from", 0)),
                "to": int(upd.get("to", 0)),
            },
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
        pf = self.preflight(link, image_path, expected_sha256, allow_non_newer=(allow_non_newer is True))
        prior_hist = link.hist()
        prior_upd = pf["prior_upd"]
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
            prior_upd_result=prior_upd["result"],
            prior_upd_detail=prior_upd["detail"],
            prior_upd_from=prior_upd["from"],
            prior_upd_to=prior_upd["to"],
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
            # Never call link.abort() if the board refused UPD_BEGIN (nothing_staged=True),
            # so a refused BEGIN can never destroy another updater's staging!
            if link.bytes_out > begun_mark and not getattr(exc, "nothing_staged", False):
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
        if intent.matching_prior_failure:
            try:
                self._remember_active_apply(link.upd_status())
            except (pitrac_link.LinkError, OSError, struct.error):
                # Optional evidence only. The ACK is already durable; do not suppress
                # orderly shutdown or infer a cleared note from a failed read/write.
                pass

        # Request orderly systemctl poweroff (NEVER drop BCM22 directly!)
        poweroff_result = poweroff_fn() if poweroff_fn is not None else "deferred to board gpio-shutdown"
        return {
            "status": "ACCEPTED",
            "target_version": intent.target_version_str,
            "prior_version": intent.prior_version_str,
            "warning": pf["warning"],
            "poweroff": poweroff_result,
        }

    def abort_staged(self, link: pitrac_link.Link, *, confirm_abort: bool = False) -> Dict[str, Any]:
        """Guarded recovery abort for a confirmed STAGED (state=2) image."""
        if confirm_abort is not True:
            raise OtaError(
                "CONFIRMATION_REQUIRED",
                "Explicit confirm_abort=true is required before aborting a staged OTA image.",
            )
        upd = link.upd_status()
        state = int(upd.get("state", 0))
        state_name = pitrac_link.STATES[state] if state < len(pitrac_link.STATES) else "?"
        if state != 2:  # Must be confirmed STAGED (not IDLE/RECEIVING/APPLYING)
            raise OtaError(
                "NOT_STAGED",
                f"ota_abort only clears confirmed STAGED images (board upd_state={state_name}).",
                detail={"upd_state": state_name},
            )
        staged_ver = upd.get("version", upd.get("staged"))
        if type(staged_ver) is not int or not 0 <= staged_ver <= 0xffffffff:
            raise OtaError("STAGED_VERSION_UNKNOWN", "No valid staged version in UPD_STATUS; abort not sent.")
        st = link.abort()
        if st != 0:
            raise OtaError("ABORT_REFUSED", f"UPD_ABORT refused: {pitrac_link.err_name(st)}")
        upd_after = link.upd_status()
        after_state = upd_after.get("state")
        if type(after_state) is not int or after_state != 0:
            raise OtaError("ABORT_UNVERIFIED", "Missing affirmative IDLE readback after UPD_ABORT.")
        version_str = pitrac_link.vstr(staged_ver)
        note = f"operator confirmed ota_abort cleared STAGED image {version_str}"
        prior = self.intent
        if prior is not None and not prior.unknown_target and prior.state == "STAGING":
            # IDLE retires our unfinished pre-APPLY transfer, regardless of which
            # buffer the operator cancelled. A matching version does not prove its SHA.
            receipt = replace(prior, state="ABORTED", last_aborted_stage_version=staged_ver,
                              note=f"pre-APPLY staging for {prior.target_version_str} did not apply; {note}")
        elif prior is not None and (prior.unknown_target or prior.state in ("APPLYING", "ACCEPTED", "APPLY_UNCERTAIN", "RECONCILE_MISMATCH")):
            # UPD_STATUS carries version/size, never SHA-256, and aborting a volatile RAM
            # stage NEVER settles an outstanding APPLY (even when versions match).
            state = "APPLY_UNCERTAIN" if prior.unknown_target else prior.state
            receipt = replace(prior, state=state, last_aborted_stage_version=staged_ver)
        else:
            # External staging has no proven host SHA, prior partition or boot baseline.
            # Do not attribute it to an older terminal receipt, or lose it on restart.
            now = datetime.now(timezone.utc).isoformat()
            receipt = OtaIntent(target_version=staged_ver, target_version_str=version_str,
                                expected_sha256="", prior_version=0, prior_version_str="?", prior_partition="?",
                                prior_hist_words=[], state="ABORTED", created_at=now, updated_at=now,
                                note=note, last_aborted_stage_version=staged_ver)
        self._save_intent(receipt)
        return {
            "aborted": True,
            "observed_abort_only": True,
            "prior_staged_version": version_str,
            "upd_state": pitrac_link.STATES[after_state],
            "intent_state": receipt.state,
        }

    def reconcile(self, link: pitrac_link.Link) -> Dict[str, Any]:
        """Post-return reconciliation using INFO, UPD_STATUS, and 16-word LINK_HIST deltas."""
        info = link.info()
        upd = link.upd_status()
        hist = link.hist()
        historical = classify_upd_status(upd)
        classified = historical
        run_part = "A" if info["run_start"] < info["other_start"] else "B"

        hist_deltas: Optional[Dict[str, Any]] = None
        if self.intent is not None and len(self.intent.prior_hist_words) == 16:
            hist_deltas = compute_hist_deltas(self.intent.prior_hist_words, hist)

        intent_verification: Optional[Dict[str, Any]] = None
        unknown_target = self.intent is not None and self.intent.unknown_target
        if self.intent is not None:
            # Corrupt-on-load synthetic intent (target_version=0) cannot certify an update;
            # never report TRIAL_BOUGHT_OK or save RECONCILED from historical MCU status.
            if unknown_target:
                raw_upd_outcome = classified["outcome"]
                running_ver_str = pitrac_link.vstr(int(info["version"]))
                upd_to_str = pitrac_link.vstr(int(upd.get("to", 0)))
                intent_verification = {
                    "matched": False,
                    "corrupt_intent": True,
                    "running_version": running_ver_str,
                    "running_partition": run_part,
                    "upd_to_version": upd_to_str,
                    "raw_upd_outcome": raw_upd_outcome,
                    "reasons": [
                        "prior ota_intent.json was corrupt; target version/partition unknown; inspected live board state only"
                    ],
                }
                if upd["state"] != 0:
                    st_name = pitrac_link.STATES[upd["state"]] if upd["state"] < len(pitrac_link.STATES) else "?"
                    classified = dict(
                        classified,
                        raw_upd_outcome=raw_upd_outcome,
                        outcome="UPDATE_PENDING",
                        recovery_action=(
                            f"Prior ota_intent.json was corrupt and board update state is {st_name} (not IDLE); "
                            "inspect or abort staged state before retrying."
                        ),
                    )
                elif raw_upd_outcome == "CLEANUP_FAILED":
                    classified = dict(
                        classified,
                        raw_upd_outcome=raw_upd_outcome,
                        outcome="CORRUPT_INTENT_CLEANUP_FAILED",
                        auto_reset_forbidden=True,
                        recovery_action=(
                            "CRITICAL: Prior ota_intent.json was corrupt and board reports CLEANUP_FAILED; "
                            "DO NOT auto-reset or power-cycle except into BOOTSEL to reflash over USB."
                        ),
                    )
                else:
                    classified = dict(
                        classified,
                        raw_upd_outcome=raw_upd_outcome,
                        outcome="CORRUPT_INTENT_UNVERIFIED",
                        recovery_action=(
                            f"Prior ota_intent.json was corrupt; live board is IDLE on {running_ver_str} "
                            f"(historical UPD_STATUS={raw_upd_outcome}, to={upd_to_str}). "
                            "Cannot certify prior target; verify running version before starting a new OTA."
                        ),
                    )
                state = ("INSPECTED_UNVERIFIED" if classified["outcome"] == "CORRUPT_INTENT_UNVERIFIED"
                         else "APPLY_UNCERTAIN")
                note = classified["recovery_action"]
                if (state, note) != (self.intent.state, self.intent.note):
                    self._save_intent(replace(self.intent, state=state, note=note))
            elif self.intent.state == "STAGING":
                # STAGING proves boardd never transmitted UPD_APPLY for this attempt.
                # Never consume historical MCU install notes as proof of APPLY, and never
                # lock out retries with RECONCILE_MISMATCH once the MCU is confirmed IDLE.
                raw_upd_outcome = historical["outcome"]
                running_ver_str = pitrac_link.vstr(int(info["version"]))
                upd_to_str = pitrac_link.vstr(int(upd.get("to", 0)))
                historical_upd = dict(historical, result_code=int(upd["result"]), human_detail=historical["detail_text"])
                intent_verification = {
                    "matched": False,
                    "aborted": upd["state"] == 0 and raw_upd_outcome != "CLEANUP_FAILED",
                    "pre_apply_interrupted": True,
                    "apply_never_sent": True,
                    "attempted_target_version": self.intent.target_version_str,
                    "target_version": self.intent.target_version_str,
                    "running_version": running_ver_str,
                    "prior_partition": self.intent.prior_partition,
                    "running_partition": run_part,
                    "historical_upd_outcome": raw_upd_outcome,
                    "historical_upd_to_version": upd_to_str,
                    "reasons": [],
                }
                if upd["state"] != 0:
                    st_name = pitrac_link.STATES[upd["state"]] if upd["state"] < len(pitrac_link.STATES) else "?"
                    intent_verification["reasons"].append(
                        f"pre-APPLY staging for {self.intent.target_version_str} was interrupted while board "
                        f"update state is {st_name} (not IDLE)"
                    )
                    classified = dict(
                        historical,
                        raw_upd_outcome=raw_upd_outcome,
                        historical_upd_result=historical_upd,
                        outcome="UPDATE_PENDING",
                        recovery_action=(
                            f"Pre-APPLY staging for {self.intent.target_version_str} was interrupted while board "
                            f"update state is {st_name}; inspect or abort staged state before retrying."
                        ),
                    )
                elif raw_upd_outcome == "CLEANUP_FAILED":
                    intent_verification["reasons"].append(
                        f"pre-APPLY staging for {self.intent.target_version_str} interrupted and board reports CLEANUP_FAILED"
                    )
                    classified = dict(
                        historical,
                        raw_upd_outcome=raw_upd_outcome,
                        historical_upd_result=historical_upd,
                        outcome="CLEANUP_FAILED",
                        auto_reset_forbidden=True,
                    )
                else:
                    note = (
                        f"pre-APPLY staging for {self.intent.target_version_str} interrupted before UPD_APPLY; "
                        f"MCU verified IDLE on {running_ver_str} with empty volatile stage"
                    )
                    intent_verification["reasons"].append(note)
                    self._save_intent(replace(self.intent, state="ABORTED", note=note))
                    classified = dict(
                        historical,
                        raw_upd_outcome=raw_upd_outcome,
                        historical_upd_result=historical_upd,
                        outcome="STAGING_INTERRUPTED",
                        from_version=self.intent.prior_version_str,
                        to_version=self.intent.target_version_str,
                        detail_code=None,
                        detail_text=note,
                        auto_reset_forbidden=False,
                        recovery_action=(
                            f"{note} (prior historical MCU install note: {raw_upd_outcome} "
                            f"{historical.get('from_version', '?')} -> {historical.get('to_version', '?')}). "
                            "A fresh preflight may be requested; normal update checks still apply."
                        ),
                    )
            elif self.intent.state == "ABORTED":
                raw_upd_outcome = classified["outcome"]
                running_ver_str = pitrac_link.vstr(int(info["version"]))
                upd_to_str = pitrac_link.vstr(int(upd.get("to", 0)))
                historical_upd = dict(historical, result_code=int(upd["result"]), human_detail=historical["detail_text"])
                intent_verification = {
                    "matched": False,
                    "aborted": True,
                    # UPD_STATUS identifies the observed stage version, not its digest.
                    "observed_abort_only": self.intent.last_aborted_stage_version is not None,
                    "attempted_target_version": self.intent.target_version_str,
                    "target_version": self.intent.target_version_str,
                    "running_version": running_ver_str,
                    "prior_partition": self.intent.prior_partition,
                    "running_partition": run_part,
                    "historical_upd_outcome": raw_upd_outcome,
                    "historical_upd_to_version": upd_to_str,
                    "reasons": [
                        f"OTA attempt targeting {self.intent.target_version_str} was aborted "
                        f"({self.intent.note or 'aborted'}); board remains on {running_ver_str}"
                    ],
                }
                if upd["state"] != 0:
                    st_name = pitrac_link.STATES[upd["state"]] if upd["state"] < len(pitrac_link.STATES) else "?"
                    classified = dict(
                        classified,
                        raw_upd_outcome=raw_upd_outcome,
                        historical_upd_result=historical_upd,
                        outcome="UPDATE_PENDING",
                        recovery_action=(
                            f"OTA attempt targeting {self.intent.target_version_str} is ABORTED, "
                            f"but board update state is {st_name} (not IDLE); inspect or abort staged state."
                        ),
                    )
                elif raw_upd_outcome == "CLEANUP_FAILED":
                    classified = dict(
                        classified,
                        raw_upd_outcome=raw_upd_outcome,
                        historical_upd_result=historical_upd,
                        outcome="CLEANUP_FAILED",
                        auto_reset_forbidden=True,
                    )
                else:
                    classified = dict(
                        classified,
                        raw_upd_outcome=raw_upd_outcome,
                        historical_upd_result=historical_upd,
                        outcome="UPDATE_ABORTED",
                        from_version=None if self.intent.observed_abort_only else self.intent.prior_version_str,
                        to_version=self.intent.target_version_str,
                        detail_code=None,
                        detail_text=self.intent.note,
                        auto_reset_forbidden=False,
                        recovery_action=(
                            f"OTA attempt targeting {self.intent.target_version_str} was aborted "
                            f"({self.intent.note or 'aborted'}); board is IDLE on {running_ver_str} "
                            f"(prior historical MCU install note: {raw_upd_outcome} "
                            f"{classified.get('from_version', '?')} -> {classified.get('to_version', '?')})."
                        ),
                    )
            else:
                running_ver = int(info["version"])
                upd_to = int(upd.get("to", 0))
                target_ver = int(self.intent.target_version)
                version_matches = running_ver == target_ver
                upd_to_matches = upd_to == target_ver
                upd_from_matches = upd.get("from") == self.intent.prior_version
                partition_changed = run_part != self.intent.prior_partition
                boot_observed = hist_deltas is not None and hist_deltas["boots"] >= 1
                same_boot_observed = hist_deltas is not None and hist_deltas["boots"] == 0

                if same_boot_observed and running_ver == self.intent.prior_version and not partition_changed:
                    self._remember_active_apply(upd)  # A monitor can witness what the immediate read missed.

                has_prior_upd = (
                    self.intent.prior_upd_result is not None
                    and self.intent.prior_upd_detail is not None
                    and self.intent.prior_upd_from is not None
                    and self.intent.prior_upd_to is not None
                )
                cur_upd_tuple = (
                    int(upd.get("result", 0)),
                    int(upd.get("detail", 0)),
                    int(upd.get("from", 0)),
                    int(upd.get("to", 0)),
                )
                prior_upd_tuple = (
                    (
                        self.intent.prior_upd_result,
                        self.intent.prior_upd_detail,
                        self.intent.prior_upd_from,
                        self.intent.prior_upd_to,
                    )
                    if has_prior_upd
                    else None
                )
                upd_note_changed = has_prior_upd and (cur_upd_tuple != prior_upd_tuple)
                fresh_failure_note = upd_note_changed or self.intent.post_ack_note_cleared

                outcome = historical["outcome"]
                settled_ok = self.intent.state == "RECONCILED"
                settled_failed = self.intent.state == "RECONCILED_FAILED"
                settled = settled_ok or settled_failed
                expected_failed_note = f"{outcome}:{historical['detail_code']}"

                # Same-boot INSTALL_FAILED (e.g. ARM_TIMEOUT / FLASH) after acknowledged ACCEPTED APPLY:
                # firmware writes a new terminal result=3 note without rebooting and returns the
                # volatile stage to VERIFIED until the operator runs guarded ota_abort.
                # Strictly requires ACCEPTED (or already settled RECONCILED_FAILED), MCU IDLE,
                # non-CLEANUP INSTALL_FAILED, unchanged version/partition, matching from/to,
                # and a new note: either different from the baseline, or observed cleared after ACK.
                same_boot_install_failed = (
                    self.intent.state in ("ACCEPTED", "RECONCILED_FAILED")
                    and upd["state"] == 0
                    and outcome == "INSTALL_FAILED"
                    and not historical["auto_reset_forbidden"]
                    and running_ver == self.intent.prior_version
                    and not partition_changed
                    and upd_from_matches
                    and upd_to_matches
                    and same_boot_observed
                    and fresh_failure_note
                )

                reasons: List[str] = []
                if upd["state"] != 0:
                    reasons.append("board update state is not IDLE")
                if not upd_from_matches:
                    reasons.append(f"UPD_STATUS source version does not match prior {self.intent.prior_version_str}")
                if not upd_to_matches:
                    reasons.append(f"UPD_STATUS to={pitrac_link.vstr(upd_to)} != target {self.intent.target_version_str}")
                if not boot_observed and not same_boot_install_failed:
                    reasons.append("LINK_HIST boots delta < 1 (no reboot observed since OTA intent)")
                    if outcome == "INSTALL_FAILED" and same_boot_observed and not fresh_failure_note:
                        reasons.append("UPD_STATUS failure note unchanged from pre-attempt snapshot (cannot attribute to this attempt)")
                if outcome in ("TRIAL_BOUGHT_OK", "INSTALLED_WITHOUT_TRIAL"):
                    if not version_matches:
                        reasons.append(f"running version {pitrac_link.vstr(running_ver)} != target {self.intent.target_version_str}")
                    if not partition_changed:
                        reasons.append(f"running partition {run_part} unchanged from prior {self.intent.prior_partition}")
                elif outcome in ("ROLLED_BACK", "INSTALL_FAILED", "CLEANUP_FAILED"):
                    if running_ver != self.intent.prior_version or partition_changed:
                        reasons.append("failure receipt does not match prior version and partition")
                else:
                    reasons.append(f"no completion receipt for target {self.intent.target_version_str}: {outcome}")
                if settled_ok and self.intent.note != outcome:
                    reasons.append(f"MCU result differs from previously reconciled {self.intent.note}")
                if settled_failed and self.intent.note != expected_failed_note:
                    reasons.append(f"MCU failure result differs from previously reconciled {self.intent.note}")

                matched = not reasons
                installed = matched and outcome in ("TRIAL_BOUGHT_OK", "INSTALLED_WITHOUT_TRIAL")
                intent_verification = {
                    "matched": matched,
                    "installed": installed,
                    "same_boot_failure": bool(matched and same_boot_install_failed),
                    "upd_note_changed": upd_note_changed,
                    "post_ack_note_cleared": self.intent.post_ack_note_cleared,
                    "previously_reconciled": settled,
                    "target_version": self.intent.target_version_str,
                    "running_version": pitrac_link.vstr(running_ver),
                    "prior_partition": self.intent.prior_partition,
                    "running_partition": run_part,
                    "version_matches": version_matches,
                    "upd_to_matches": upd_to_matches,
                    "upd_from_matches": upd_from_matches,
                    "partition_changed": partition_changed,
                    "boot_observed": boot_observed,
                    "reasons": reasons,
                }
                if upd["state"] != 0:
                    classified = dict(historical, raw_upd_outcome=outcome, outcome="UPDATE_PENDING",
                                      recovery_action="Inspect current update state; historical result is not completion.")
                else:
                    if reasons:
                        state, note = "RECONCILE_MISMATCH", "; ".join(reasons)
                        classified = dict(historical, raw_upd_outcome=outcome, outcome="INTENT_MISMATCH",
                                          installed=False,
                                          recovery_action="Board UPD_STATUS did not match this OTA intent: " + note)
                    elif same_boot_install_failed:
                        state, note = "RECONCILED_FAILED", expected_failed_note
                        classified = dict(
                            historical,
                            installed=False,
                            same_boot_failure=True,
                            recovery_action=(
                                f"Update {self.intent.prior_version_str} -> {self.intent.target_version_str} "
                                f"failed on the same boot ({historical['detail_text']}); board remains IDLE on "
                                f"{self.intent.prior_version_str} ({run_part}). A fresh preflight may be requested."
                            ),
                        )
                    else:
                        state, note = "RECONCILED", outcome
                        classified = dict(historical, installed=installed)
                    # Recheck live evidence on every read, but never rewrite a settled historical receipt.
                    if not settled and (self.intent.state, self.intent.note) != (state, note):
                        self._save_intent(replace(self.intent, state=state, note=note))

        elif upd["state"] != 0:
            # An external stage can exist without any recorded host attempt.
            classified = dict(historical, raw_upd_outcome=historical["outcome"], outcome="UPDATE_PENDING",
                              recovery_action="Inspect the pending MCU update; the previous result is historical.")

        if classified["outcome"] in ("UPDATE_PENDING", "INTENT_MISMATCH") and historical["auto_reset_forbidden"]:
            classified["recovery_action"] += " " + historical["recovery_action"]

        return {
            "running_version": pitrac_link.vstr(info["version"]),
            "running_partition": run_part,
            "stamp": info["stamp"],
            "partitioned": info["partitioned"],
            "trial": info["trial"],
            "bought": info["bought"],
            "upd_state": pitrac_link.STATES[upd["state"]] if upd["state"] < len(pitrac_link.STATES) else "?",
            "classification": classified,
            "hist_deltas": hist_deltas,
            "intent_verification": intent_verification,
            "last_aborted_staged_version": (
                pitrac_link.vstr(self.intent.last_aborted_stage_version)
                if self.intent is not None and self.intent.last_aborted_stage_version is not None else None
            ),
            "intent_state": self.intent.state if self.intent else None,
        }
