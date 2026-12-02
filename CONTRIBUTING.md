<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Contributing to PiTrac V2

Thank you for helping improve PiTrac V2. Before opening a pull request, read
[`DEVELOPER_GUIDE.md`](DEVELOPER_GUIDE.md) for the repository map and, for any
RP2354B firmware work, [`Hardware/firmware/HANDOFF.md`](Hardware/firmware/HANDOFF.md)
for build, test, safety, and independent-review rules.

---

## Licensing (inbound = outbound)

Contributions are accepted under the license that governs the area you modify
(see [`LICENSING.md`](LICENSING.md) and [`REUSE.toml`](REUSE.toml)):

- **Hardware designs & mechanical stand geometry** (`Hardware/The_One_Board_To_Rule_Them_All/`,
  `Hardware/IR_LED_Strobe/`, `Hardware/Stand/` geometry): **`CERN-OHL-S-2.0`**
- **Firmware, host tests/tools, standalone V2 Pi daemons & docs**: **`GPL-3.0-or-later`**
- **New V2 web / network-facing UI & services**: **`AGPL-3.0-or-later`**
- **Direct patches into upstream `PiTracLM/PiTrac` `pitrac_lm` code** (on
  `feature/pitrac-rpi5-integration` only): **`GPL-2.0-only`**

By submitting a contribution, you agree that it may be distributed under the
corresponding license above.

---

## Developer Certificate of Origin (DCO)

Every commit must include a `Signed-off-by:` trailer in the commit message:

```text
Signed-off-by: Your Real Name <you@example.com>
```

You can add this automatically with `git commit -s`. By signing off, you certify
that your contribution complies with the Developer Certificate of Origin v1.1
(<https://developercertificate.org/>) — in short, that you wrote the work
yourself or have the right to submit it under the applicable open-source license.

---

## SPDX headers and third-party material

1. **New source files** must carry SPDX headers at the top:
   ```c
   // SPDX-License-Identifier: GPL-3.0-or-later
   // Copyright (C) 2026 PiTrac contributors
   ```
   Use `AGPL-3.0-or-later` for new V2 network/web UI files and `CERN-OHL-S-2.0`
   for hardware documentation.
2. **Binary, CAD, Gerber, and data files** that cannot hold comment headers must
   be covered by [`REUSE.toml`](REUSE.toml).
3. **Third-party code, footprints, symbols, or datasets:** never commit code or
   CAD assets under non-free or GPL/CERN-OHL-incompatible terms (such as
   `CPOL-1.02`, proprietary ML model weights, or CAD-portal footprints whose
   EULA forbids open redistribution). Record all compatible third-party inputs
   in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
4. **Docs and link hygiene:** after editing documentation, run
   `python Hardware/firmware/tools/check_doc_links.py` and confirm `0 problem(s)`.
