# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""PiTrac Board v4 serial-link daemon (pitrac-boardd).

Single serialized UART owner for /dev/ttyAMA0 with kernel SO_PEERCRED
authorization, unified disarm-before-handover leases, durable pre-write
ticket journaling, and reviewed A/B TBYB OTA orchestration.
"""

__all__ = [
    "daemon",
    "leases",
    "ota",
    "pitrac_link",
    "ticket_journal",
]
