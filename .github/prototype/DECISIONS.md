# Decisions worth reusing

Check the linked rationale before reopening a settled question. Record new
durable decisions as `date | area | decision and why | evidence | revisit when`.
Prefer links to authoritative records over copying values, status or logs.

- **Hardware timing:** deterministic events belong to hardware peripherals,
  not best-effort CPU scheduling. See [developer guide](../../DEVELOPER_GUIDE.md)
  sections 1.3 and 7. Revisit if the timing requirement or hardware changes.
- **Board-specific evidence:** separate settled design facts from measurements
  that must be repeated per board. See [PROGRESS](../../Hardware/firmware/PROGRESS.md)
  sections 0.5 and 8 for the decision record, and section 9 for the owner's
  deferral of direct-TIA digital demodulation. Revisit that choice only if
  the owner reopens the sensing approach.
- **Pi integration:** preserve the upstream mirror and licensing boundary;
  consult [UPSTREAM_SYNC](../../Software/pitrac-rpi5/UPSTREAM_SYNC.md) before
  changing imports or model distribution. A software test is not evidence
  of live firmware capability; use the [matrix](../../Software/pitrac-rpi5/CAPABILITY_MATRIX.md).
