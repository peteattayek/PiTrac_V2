<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Licensing — PiTrac V2

PiTrac V2 uses **strongly reciprocal (copyleft)** licenses across its hardware,
firmware, local software, and network-facing tools. If you modify and distribute
derived hardware or software — or run a modified PiTrac V2 web/network service
for users — you must publish your complete corresponding sources under the same
copyleft terms.

Machine-readable file-level coverage for the repository (including CAD files,
Gerbers, PDFs, SVGs, JSON schemas, and data tables) is declared in
[`REUSE.toml`](REUSE.toml), with verbatim license texts in [`LICENSES/`](LICENSES/).

| Scope | License | Full text |
|---|---|---|
| **Hardware & mechanical designs** — schematics, PCBs, footprints, netlist, BOM, Gerbers, board design doc, stand geometry | **CERN-OHL-S v2** (`CERN-OHL-S-2.0`) | [`LICENSES/CERN-OHL-S-2.0.txt`](LICENSES/CERN-OHL-S-2.0.txt) |
| **Firmware, local tools & standalone V2 Pi daemons** — RP2354B C/PIO/CMake, host tests/tools, calibration scripts/targets, `camera-comparison`, standalone V2 Pi services (`pitrac-boardd`, standalone calibrators), repo docs | **GNU GPL v3 or later** (`GPL-3.0-or-later`) | [`LICENSE`](LICENSE) / [`LICENSES/GPL-3.0-or-later.txt`](LICENSES/GPL-3.0-or-later.txt) |
| **New V2 web / network-facing software** — browser UIs, web calibration helpers, and any future V2 web dashboard or API server | **GNU AGPL v3 or later** (`AGPL-3.0-or-later`) | [`LICENSES/AGPL-3.0-or-later.txt`](LICENSES/AGPL-3.0-or-later.txt) |
| **Upstream `PiTracLM/PiTrac` integration mirror** (`Software/pitrac-rpi5/`, strictly limited to upstream files and code compiled/linked inside upstream `pitrac_lm`, `pitrac_v4_camd`, or `Software/web-server/`) | **GNU GPL v2 only** (`GPL-2.0-only`) | [`Software/pitrac-rpi5/LICENSE`](Software/pitrac-rpi5/LICENSE) |

---

## Directory map

| Path | License | Notes |
|---|---|---|
| `Hardware/The_One_Board_To_Rule_Them_All/` | `CERN-OHL-S-2.0` | Controller PCB, KiCad project, schematics, exports, JLCPCB package. See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for Raspberry Pi RP2350 reference provenance (`BSD-3-Clause AND CERN-OHL-S-2.0`) and vendor footprint audit items. |
| `Hardware/IR_LED_Strobe/` | `CERN-OHL-S-2.0` | External IR LED strobe emitter PCB, schematics, STEP, and JLCPCB package. |
| `Hardware/Mira220/`, `Hardware/Mira220-4L/` | `CERN-OHL-S-2.0` | Pi 5 camera prototypes, KiCad projects, local libraries, exports and JLCPCB packages. |
| `Hardware/The_One_Board_To_Rule_Them_All.md` | `CERN-OHL-S-2.0` | Original controller hardware design document. |
| `Hardware/Stand/` (`README.md`, `built/`, `reference_003/`) | `CERN-OHL-S-2.0` | Mechanical stand geometry, datums, and scene layout. |
| `Hardware/Stand/tools/` | `GPL-3.0-or-later` | Geometry calculation scripts (`stand_geometry.py`). |
| `Hardware/firmware/` | `GPL-3.0-or-later` | RP2354B firmware, PIO, CMake, host tests, bench procedures, `tools/`, and `pi/` support units/client. Exceptions: `tests/rom_scan.c` and the two `pico_sdk_import.cmake` files carry Raspberry Pi `BSD-3-Clause` terms. |
| `Hardware/Calibration/` (except `index.html`) | `GPL-3.0-or-later` | Calibration Python scripts, schemas, templates, ChArUco targets, and procedures. |
| `Hardware/Calibration/index.html` | `AGPL-3.0-or-later` | Browser-facing calibration web page (and future V2 web/network tools). |
| `Software/camera-comparison/` | `GPL-3.0-or-later` | Camera evaluation, focusing, and trigger-capture tools. |
| Root docs & metadata (`*.md`, `*.html`, `REUSE.toml`, `.github/`) | `GPL-3.0-or-later` | Developer guide, burndown, changelog, wiring guide, interactive HTML guides. |
| `Software/pitrac-rpi5/` | See boundary below | Upstream `PiTracLM/PiTrac` staging mirror (`GPL-2.0-only` upstream base; `Software/boardd/` and `raw12_charuco_calibrator.py` remain `GPL-3.0-or-later`). See [`Software/pitrac-rpi5/UPSTREAM_SYNC.md`](Software/pitrac-rpi5/UPSTREAM_SYNC.md). |

---

## Hardware — CERN-OHL-S v2

**Covers** the controller in [`Hardware/The_One_Board_To_Rule_Them_All/`](Hardware/The_One_Board_To_Rule_Them_All/README.md),
the emitter board in [`Hardware/IR_LED_Strobe/`](Hardware/IR_LED_Strobe/README.md),
the camera boards in [`Hardware/Mira220/`](Hardware/Mira220/README.md) and
[`Hardware/Mira220-4L/`](Hardware/Mira220-4L/README.md),
the board design document [`Hardware/The_One_Board_To_Rule_Them_All.md`](Hardware/The_One_Board_To_Rule_Them_All.md),
and the mechanical stand geometry in [`Hardware/Stand/`](Hardware/Stand/README.md).

The notice to reproduce with derived sources and products (per CERN-OHL-S v2 §3.1):

```text
SPDX-License-Identifier: CERN-OHL-S-2.0

Copyright (C) 2026 PiTrac contributors

This source describes Open Hardware and is licensed under the CERN-OHL-S v2.
You may redistribute and modify this source and make products using it under the
terms of the CERN-OHL-S v2 (https://ohwr.org/cern_ohl_s_v2.txt).

This source is distributed WITHOUT ANY EXPRESS OR IMPLIED WARRANTY, INCLUDING OF
MERCHANTABILITY, SATISFACTORY QUALITY AND FITNESS FOR A PARTICULAR PURPOSE.
Please see the CERN-OHL-S v2 for applicable conditions.

Source location: https://github.com/peteattayek/PiTrac_V2
```

**What strongly reciprocal means in practice:** anyone may build and even sell
boards based on this design, provided they publish complete design sources for
their version under CERN-OHL-S v2 and give recipients a working `Source location:`.
Personal, non-distributed builds trigger no publication obligation.

> **KiCad title blocks and silkscreen:** when revising a PCB project in KiCad,
> include `CERN-OHL-S-2.0`, `Copyright (C) 2026 PiTrac contributors`, and
> `https://github.com/peteattayek/PiTrac_V2` in schematic title blocks and board
> silkscreen/notes so exported PDFs and physical PCBs carry the notice directly.

---

## Firmware & local software — GPL-3.0-or-later

**Covers** `Hardware/firmware/`, `Hardware/Calibration/` (except web UI files),
`Hardware/Stand/tools/`, `Software/camera-comparison/`, and standalone PiTrac V2
Pi daemons/tools (`Software/pitrac-rpi5/Software/boardd/`,
`Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py`).
Source files carry SPDX headers:

```c
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
```

**Anti-Tivoization / User Products (GPLv3 §6):** because a launch monitor is a
consumer "User Product", anyone distributing hardware running `GPL-3.0-or-later`
firmware must not lock down the RP2354B (e.g., via Secure Boot / OTP signing
keys) without supplying buyers the Installation Information needed to run
modified firmware.

---

## Network-facing / web UI software — AGPL-3.0-or-later

New PiTrac V2 web interfaces, HTTP/WebSocket APIs, and hosted/network calibration
or simulator services (starting with [`Hardware/Calibration/index.html`](Hardware/Calibration/index.html))
are licensed under **GNU AGPL-3.0-or-later** (`LICENSES/AGPL-3.0-or-later.txt`).

AGPL-3.0-or-later closes the SaaS/network loophole (modified network services must
offer Corresponding Source to remote users) and is explicitly compatible with
`GPL-3.0-or-later` (GPLv3/AGPLv3 §13).

---

## Upstream `PiTracLM/PiTrac` boundary (`GPL-2.0-only`)

Upstream `PiTracLM/PiTrac` (staged under `Software/pitrac-rpi5/`) is **`GPL-2.0-only`**,
which cannot be linked into the same binary as `GPL-3.0-or-later` or `AGPL-3.0-or-later` code.

PiTrac V2 enforces a strict process/IPC boundary (detailed in
[`Software/pitrac-rpi5/UPSTREAM_SYNC.md`](Software/pitrac-rpi5/UPSTREAM_SYNC.md)):

1. **Strictly `GPL-2.0-only`:** reserved **only** for modifications to upstream
   `GPL-2.0-only` files and C++ modules compiled/linked directly into upstream's
   `pitrac_lm` binary (or `pitrac_v4_camd` while linking upstream `ncnn_detector.cpp`)
   and Python modules imported inside upstream `Software/web-server/`.
2. **Strictly `GPL-3.0-or-later` (or `AGPL-3.0-or-later` for web):** all RP2354B
   firmware (`Hardware/firmware/`), Pi power-contract units (`Hardware/firmware/pi/`),
   calibration tools, and **standalone V2 Pi daemons/services** (`pitrac-boardd`,
   standalone calibrators, V2 web services) that communicate with `pitrac_lm` over
   UART, Unix sockets, HTTP, files, or IPC.
3. **No accidental downgrade:** do not relicense standalone `GPL-3.0-or-later` /
   `AGPL-3.0-or-later` PiTrac V2 components down to `GPL-2.0-only` (nor add
   `GPL-2.0-only OR ...` dual-licensing without explicit owner approval, since
   an `OR` choice lets commercial hardware vendors select `GPL-2.0-only` and
   bypass GPLv3 anti-Tivoization and patent protections).
4. **Zero ML weights / closed blobs:** Zero neural-network model weights (`*.bin`,
   `*.param`, `*.onnx`, `*.pt`) or closed-source object files are committed into
   `PiTrac_V2`; models load at runtime from `/etc/pitrac/models/` on the Pi under
   [`Software/pitrac-rpi5/LICENSE.MODEL.md`](Software/pitrac-rpi5/LICENSE.MODEL.md).

---

## Third-party components

See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for the complete
third-party license and provenance inventory across both branches (Pico SDK,
`pico_sdk_import.cmake`, `rom_scan.c`, Raspberry Pi RP2350 schematic/footprint
provenance, vendor CAD audit items, and upstream `Software/pitrac-rpi5/`
dependencies and ML model policy).

---

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md) for inbound-equals-outbound licensing
terms, SPDX header conventions, and the Developer Certificate of Origin
(`Signed-off-by:`) sign-off requirement.
