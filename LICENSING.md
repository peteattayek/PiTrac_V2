# Licensing — PiTrac V2

This repository contains three license scopes. All are **strongly reciprocal**
copyleft licenses: modify and distribute, and your changes must be published
under the corresponding terms. There is deliberately no path here to a closed
fork.

| What | License | Full text |
|---|---|---|
| **Board design** — schematics, PCB, footprints, netlist, BOM, gerbers, design doc | **CERN-OHL-S v2** | `LICENSES/CERN-OHL-S-2.0.txt` |
| **Firmware, V2 power-contract units & camera evaluation** — `Hardware/firmware/`, `Software/camera-comparison/`, root docs | **GPL-3.0-or-later** | `LICENSE` (repo root) |
| **PiTrac RPi 5 integration mirror** — `Software/pitrac-rpi5/` (`PiTracLM/PiTrac` Board v4 integration, `pitrac-boardd`, `pitrac-camd`, web UI, `pitrac_lm`) | **GPL-2.0-only** *(Option A dual license on `pitrac_link.py` copy only)* | `Software/pitrac-rpi5/LICENSE` |

---

## Hardware — CERN-OHL-S v2

**Covers** the controller in `Hardware/The_One_Board_To_Rule_Them_All/` and the emitter
board in `Hardware/IR_LED_Strobe/` — schematics,
PCB layout, symbol and footprint libraries, netlists, the BOM, and the gerbers in
`jlcpcb/production_files/` — plus the design document
`Hardware/The_One_Board_To_Rule_Them_All.md`.

The notice to reproduce, per §3.1 of the licence:

```
SPDX-License-Identifier: CERN-OHL-S-2.0

Copyright (C) 2026 PiTrac contributors

This source describes Open Hardware and is licensed under the CERN-OHL-S v2.
You may redistribute and modify this source and make products using it under the
terms of the CERN-OHL-S v2 (https://ohwr.org/cern_ohl_s_v2.txt).

This source is distributed WITHOUT ANY EXPRESS OR IMPLIED WARRANTY, INCLUDING OF
MERCHANTABILITY, SATISFACTORY QUALITY AND FITNESS FOR A PARTICULAR PURPOSE.
Please see the CERN-OHL-S v2 for applicable conditions.

Source location: https://github.com/<your-org>/PiTrac_V2
```

**What strongly reciprocal means in practice:** if you make and distribute a board
based on this design — including selling it — you must publish the complete design
sources for *your* version under CERN-OHL-S v2 and tell recipients where to get them.
Building boards for your own use triggers nothing at all.

> **Fill in the `Source location:` URL** once the repo is public. The licence requires
> it to point somewhere the sources can actually be obtained.

---

## Firmware, V2 Power Contract & Camera Evaluation — GPL-3.0-or-later

**Covers** everything under `Hardware/firmware/`: C sources, headers, PIO programs,
CMake files, the host tools in `firmware/tools/`, and the Pi-side V2 power-contract
units under `Hardware/firmware/pi/` (`pitrac-rpi5-on.service`,
`pitrac-rpi5-on-shutdown.sh`, `90-pitrac-persistent.conf`, `install.sh`). Also
covers `Software/camera-comparison/` and the repository bring-up and architecture
documentation (`DEVELOPER_GUIDE.md`, `START_HERE.md`, `BENCH*.md`, `PROGRESS.md`,
`ARCHITECTURE.md`, `SETUP.md`).

Every source file carries an SPDX header:

```c
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
```

---

## PiTrac RPi 5 Integration (`Software/pitrac-rpi5/`) — GPL-2.0-only

**Covers** the upstream `PiTracLM/PiTrac` staging mirror and newly authored
Board v4 RPi 5 integration under `Software/pitrac-rpi5/` (`packaging/`,
`Software/boardd/`, `Software/web-server/`, and `Software/LMSourceCode/`).
Upstream `PiTracLM/PiTrac` is licensed **GPL-2.0-only**, so keeping this tree
`GPL-2.0-only` allows clean upstream PR export without license friction.

- **Option A dual-license exception (`pitrac_link.py` only):** The packaging copy
  at `Software/pitrac-rpi5/Software/boardd/pitrac_boardd/pitrac_link.py` is
  authorized by the PiTrac V2 copyright holder under
  `SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later` so `pitrac-boardd`
  can ship alongside `GPL-2.0-only` upstream components while staying synchronized
  with `Hardware/firmware/pi/pitrac_link.py`. See
  [`Software/pitrac-rpi5/UPSTREAM_SYNC.md`](Software/pitrac-rpi5/UPSTREAM_SYNC.md)
  §2 for exact provenance and SHA-256 tracking.
- **Non-relicensed V2 units:** `Hardware/firmware/pi/pitrac-rpi5-on.service`,
  `pitrac-rpi5-on-shutdown.sh`, `90-pitrac-persistent.conf`, and `install.sh`
  remain strictly **GPL-3.0-or-later** and are installed on Board v4 hosts from
  `Hardware/firmware/pi/` (or a companion V2 support package), not copied into
  `Software/pitrac-rpi5/`.
- **ML models and closed blobs:** Zero neural-network model weights (`*.bin`,
  `*.param`, `*.onnx`, `*.pt`) or closed-source object files
  (`gs_e6_response.cpp.o`) are committed into `PiTrac_V2`. On-Pi model weights
  are loaded at runtime from `/etc/pitrac/models/` under
  [`Software/pitrac-rpi5/LICENSE.MODEL.md`](Software/pitrac-rpi5/LICENSE.MODEL.md).

---

## Why this pairing

CERN-OHL-S is the hardware analogue of the GPL — the reciprocity obligation
propagates to anyone distributing derived boards. Pairing it with GPL-3.0 firmware
keeps the two halves of the project under matched terms, so a downstream user cannot
open one and close the other.

The practical consequence worth understanding: **someone can absolutely build and
sell these boards.** What they cannot do is keep their improvements private. That is
the intended outcome for a community instrument.

---

## Third-party components

The firmware builds against the **Raspberry Pi Pico SDK** (BSD-3-Clause), which is
*not* redistributed here — CMake fetches it at build time. BSD-3-Clause is compatible
with GPL-3.0 and imposes no additional obligations on this project's sources.

Manufacturer symbols and footprints under `VSMA1085250.pretty/`, `Library.pretty/` and
`RP2350_80QFN_minimal.pretty/` may carry terms from their originating libraries.
Check those before assuming CERN-OHL-S covers them.

---

## Contributing

Contributions are accepted under these same licences. Opening a pull request means
agreeing your work may be distributed under CERN-OHL-S v2 (hardware),
GPL-3.0-or-later (firmware, power-contract units, camera evaluation), or
GPL-2.0-only (`Software/pitrac-rpi5/`), as appropriate to what you changed.

**Relicensing later requires the consent of every copyright holder.** Settling this
now, with one contributor, is enormously easier than after the project has several.
