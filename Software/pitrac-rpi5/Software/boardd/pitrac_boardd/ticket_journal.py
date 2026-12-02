# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Durable pre-write ticket journal for Protocol 4 CLI commands (Rev 3.1 §5 B1).

Because Link.cli() obtains a board ticket via CLI_BEGIN before transmitting the
CLI frame, recording the ticket *after* cli() returns is too late to survive a
process crash between CLI_BEGIN and the first transmitted byte. This module
durably fsyncs (session, ticket, intent, state='ISSUED') to disk via the
pre-write `on_ticket` hook BEFORE the first command byte goes on the wire.
"""

from __future__ import annotations

import json
import os
import pathlib
import tempfile
import time
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from typing import Any, Callable, Dict, List, Optional


VALID_STATES = ("ISSUED", "COMPLETED", "CANCELLED", "NOT_SENT", "NOT_RUN", "UNKNOWN", "LOST")


@dataclass
class TicketRecord:
    session: int
    ticket: int
    intent: str
    command: str
    state: str
    created_at: str
    updated_at: str
    created_monotonic_ns: int
    detail: str = ""
    outcome: Optional[str] = None
    flags: int = 0
    status: Optional[int] = None

    @property
    def ident(self) -> str:
        return f"{self.session:08x}:{self.ticket}"


def _fsync_dir(path: pathlib.Path) -> None:
    """Best-effort directory fsync on POSIX to make rename durable across power loss."""
    if os.name != "posix":
        return
    try:
        fd = os.open(str(path), os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    except OSError:
        pass


def atomic_write_json(path: pathlib.Path, payload: Any) -> None:
    """Write JSON atomically with file fsync + replace + directory fsync."""
    path.parent.mkdir(parents=True, exist_ok=True)
    raw = json.dumps(payload, indent=2, sort_keys=True).encode("utf-8")
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", dir=str(path.parent))
    tmp_path = pathlib.Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(raw)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_path, path)
        _fsync_dir(path.parent)
    except BaseException:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


class TicketJournal:
    """Crash-safe pre-write journal for Protocol 4 tickets."""

    def __init__(self, journal_path: pathlib.Path, max_entries: int = 64) -> None:
        self.path = pathlib.Path(journal_path)
        self.max_entries = max_entries
        self._records: Dict[str, TicketRecord] = {}
        self._load()

    def _load(self) -> None:
        if not self.path.exists():
            self._records = {}
            return
        data = json.loads(self.path.read_text(encoding="utf-8"))
        entries = data.get("tickets", []) if isinstance(data, dict) else []
        loaded: Dict[str, TicketRecord] = {}
        for item in entries:
            rec = TicketRecord(
                session=int(item["session"]),
                ticket=int(item["ticket"]),
                intent=str(item.get("intent", "")),
                command=str(item.get("command", "")),
                state=str(item.get("state", "UNKNOWN")),
                created_at=str(item.get("created_at", "")),
                updated_at=str(item.get("updated_at", "")),
                created_monotonic_ns=int(item.get("created_monotonic_ns", 0)),
                detail=str(item.get("detail", "")),
                outcome=item.get("outcome"),
                flags=int(item.get("flags", 0)),
                status=item.get("status"),
            )
            loaded[rec.ident] = rec
        self._records = loaded

    def _persist(self) -> None:
        ordered = sorted(
            self._records.values(),
            key=lambda r: (r.created_monotonic_ns, r.session, r.ticket),
        )
        # Never prune unresolved ISSUED / UNKNOWN tickets; prune only oldest terminal ones.
        unresolved = [r for r in ordered if r.state in ("ISSUED", "UNKNOWN")]
        resolved = [r for r in ordered if r.state not in ("ISSUED", "UNKNOWN")]
        keep_resolved = max(0, self.max_entries - len(unresolved))
        kept = resolved[-keep_resolved:] + unresolved if keep_resolved > 0 else unresolved
        atomic_write_json(self.path, {"version": 1, "tickets": [asdict(r) for r in kept]})

    def record_issued_before_send(self, session: int, ticket: int, intent: str, command: str) -> TicketRecord:
        """Persist ticket with state='ISSUED' and fsync BEFORE first CLI byte is sent."""
        now_iso = datetime.now(timezone.utc).isoformat()
        rec = TicketRecord(
            session=session,
            ticket=ticket,
            intent=intent,
            command=command,
            state="ISSUED",
            created_at=now_iso,
            updated_at=now_iso,
            created_monotonic_ns=time.monotonic_ns(),
        )
        self._records[rec.ident] = rec
        self._persist()
        return rec

    def update_from_cli_result(self, session: int, ticket: int, res: Any) -> TicketRecord:
        ident = f"{session:08x}:{ticket}"
        rec = self._records.get(ident)
        now_iso = datetime.now(timezone.utc).isoformat()
        if rec is None:
            rec = TicketRecord(
                session=session,
                ticket=ticket,
                intent="unknown",
                command="",
                state="UNKNOWN",
                created_at=now_iso,
                updated_at=now_iso,
                created_monotonic_ns=time.monotonic_ns(),
            )
            self._records[ident] = rec

        outcome = getattr(res, "outcome", "unknown")
        rec.outcome = outcome
        rec.flags = int(getattr(res, "flags", 0) or 0)
        rec.status = getattr(res, "status", None)
        rec.detail = str(getattr(res, "why", "") or "")
        rec.updated_at = now_iso

        if outcome == "done":
            rec.state = "COMPLETED"
        elif outcome == "cancelled":
            rec.state = "CANCELLED"
        elif outcome == "not sent":
            rec.state = "NOT_SENT"
        elif outcome == "not run":
            rec.state = "NOT_RUN"
        elif getattr(res, "lost", False):
            rec.state = "LOST"
        else:
            rec.state = "UNKNOWN"

        self._persist()
        return rec

    def mark_state(self, session: int, ticket: int, state: str, detail: str = "") -> TicketRecord:
        if state not in VALID_STATES:
            raise ValueError(f"Invalid ticket journal state: {state}")
        ident = f"{session:08x}:{ticket}"
        rec = self._records[ident]
        rec.state = state
        rec.detail = detail
        rec.updated_at = datetime.now(timezone.utc).isoformat()
        self._persist()
        return rec

    def unresolved_records(self) -> List[TicketRecord]:
        return [r for r in self._records.values() if r.state in ("ISSUED", "UNKNOWN")]

    def get(self, session: int, ticket: int) -> Optional[TicketRecord]:
        return self._records.get(f"{session:08x}:{ticket}")

    def reconcile_pending(self, cancel_fn: Callable[[int, int], Any]) -> List[TicketRecord]:
        """Reconcile any ISSUED/UNKNOWN tickets on startup via CLI_ABORT (never reissuing)."""
        updated: List[TicketRecord] = []
        for rec in list(self.unresolved_records()):
            try:
                res = cancel_fn(rec.session, rec.ticket)
                updated.append(self.update_from_cli_result(rec.session, rec.ticket, res))
            except Exception as exc:
                updated.append(self.mark_state(rec.session, rec.ticket, "UNKNOWN", f"reconcile failed: {exc}"))
        return updated
