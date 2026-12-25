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
| **New V2 web / network-facing software** — browser UIs, web calibration helpers, and the standalone V2 web dashboard / API server (`Software/webui/`) | **GNU AGPL v3 or later** (`AGPL-3.0-or-later`) | [`LICENSES/AGPL-3.0-or-later.txt`](LICENSES/AGPL-3.0-or-later.txt) |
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
| `Software/webui/` | `AGPL-3.0-or-later` | Standalone V2 Live & Range web UI / PWA (`app.py`, templates, static assets, JS ballistics, tests). |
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
or simulator services (currently [`Hardware/Calibration/index.html`](Hardware/Calibration/index.html)
and [`Software/webui/`](Software/webui/README.md)) are licensed under
**GNU AGPL-3.0-or-later** (`LICENSES/AGPL-3.0-or-later.txt`).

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

## License Migration Checklist (Decoupling from `Software/pitrac-rpi5/`)

The four buckets below track the exact file-level transition away from the
upstream `GPL-2.0-only` staging mirror (`Software/pitrac-rpi5/`). Do **not**
change any file's SPDX header until its stated precondition is satisfied and
its matching `REUSE.toml` annotation is updated in the same change.

| Bucket | Scope | Count | Transition | `REUSE.toml` change |
|---|---|---:|---|---|
| **1. Immediate SPDX drift** | Standalone calibrator test | `1` file | `GPL-2.0-only` → `GPL-3.0-or-later` | Add path to the standalone `GPL-3.0-or-later` exception block alongside `raw12_charuco_calibrator.py` |
| **2. Phase C1 extraction** | Owner-authored V2/V4 C++, replay tests & V4 packaging | `50` files (`33` + `4` + `13`) | `GPL-2.0-only` → `GPL-3.0-or-later` | Move out of `Software/pitrac-rpi5/**` under a `GPL-3.0-or-later` path rule |
| **3. Phase `2B-2` extraction** | Owner-authored V2 web-server files | `16` files | `GPL-2.0-only` → `AGPL-3.0-or-later` | Move into `Software/webui/` (already covered by `AGPL-3.0-or-later` override) |
| **4. Phase C3 deletion** | Upstream mirror, vendored files & legacy fallback rules | Entire `Software/pitrac-rpi5/` tree | Remove | Delete `Software/pitrac-rpi5/**` and its vendored/exception blocks |

### Bucket 1 — Immediate SPDX drift (`1` file, `GPL-2.0-only` → `GPL-3.0-or-later`)

- **File:** `Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py` (currently carries `# SPDX-License-Identifier: GPL-2.0-only` despite testing standalone `GPL-3.0-or-later` `raw12_charuco_calibrator.py`).
- **Action:** Update header to `GPL-3.0-or-later` and add the path to `REUSE.toml`'s standalone `GPL-3.0-or-later` exception block next to `raw12_charuco_calibrator.py`.
- **`reuse lint` check item:** Verify `Software/webui/static/manifest.json` line 2 (`"_license": "SPDX-License-Identifier: AGPL-3.0-or-later | Copyright 2026 PiTrac contributors"`), whose single-line combined JSON format should be confirmed to pass `reuse lint` cleanly (it is already covered by `REUSE.toml`'s `Software/webui/**` `override` rule).

### Bucket 2 — Phase C1 extraction (`50` files, `GPL-2.0-only` → `GPL-3.0-or-later`)

- **Precondition (must complete before relicensing or moving out of `Software/pitrac-rpi5/`):** Remove the `5` upstream `#include` dependencies across `4` files — and unlink all targets from upstream `GPL-2.0-only` C++ glue (`pitrac_lm`, `ncnn_detector.cpp`, `spin_predictor.cpp`, `spin_surface.cpp`):
  - `worker_thread.cpp`: `#include "gs_globals.h"` (line 13), `#include "logging_tools.h"` (line 14)
  - `v4_camd_main.cpp`: `#include "ncnn_detector.hpp"` (line 19)
  - `v4_replay_cli.cpp`: `#include "ncnn_detector.hpp"` (line 15), `#include "spin_predictor.hpp"` (line 17)
  - `tests/v4_replay_tests/test_v4_pipeline.cpp`: `#include "spin_surface.hpp"` (line 24)
- **33 owner-authored V2/V4 C++ files** (`Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/`):
  - `camera_backend.hpp`
  - `shot_joiner.cpp`, `shot_joiner.hpp`
  - `stereo_reconstructor.cpp`, `stereo_reconstructor.hpp`
  - `v2_pulse_matcher.cpp`, `v2_pulse_matcher.hpp`
  - `v2_shot_pipeline.cpp`, `v2_shot_pipeline.hpp`
  - `v2_spin_estimator.cpp`, `v2_spin_estimator.hpp`
  - `v4_ball_refiner.cpp`, `v4_ball_refiner.hpp`
  - `v4_board_client.cpp`, `v4_board_client.hpp`
  - `v4_bounds_checks.hpp`
  - `v4_camd_main.cpp`
  - `v4_classical_ball_detector.cpp`, `v4_classical_ball_detector.hpp`
  - `v4_dataset_archive.cpp`, `v4_dataset_archive.hpp`
  - `v4_hardware_profile.cpp`, `v4_hardware_profile.hpp`
  - `v4_replay_cli.cpp`
  - `v4_rig_loader.cpp`, `v4_rig_loader.hpp`
  - `v4_shot_session.cpp`, `v4_shot_session.hpp`
  - `v4_zero_ml_spin_solver.hpp`
  - `v4l2_mira220_backend.cpp`, `v4l2_mira220_backend.hpp`
  - `worker_thread.cpp`, `worker_thread.h`
- **4 replay test files** (`Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests/`):
  - `CMakeLists.txt`, `test_cone_refiner.cpp`, `test_v4_pipeline.cpp`, `test_zero_ml_spin.cpp`
- **13 V4-authored packaging files** (`Software/pitrac-rpi5/packaging/`):
  - `lib/hardware-profile.sh`
  - `polkit/50-pitrac-board-lm-stop.rules`, `polkit/50-pitrac-board-poweroff.rules`, `polkit/50-pitrac-web.rules`
  - `scripts/verify-v4-boot.sh`
  - `templates/pitrac-boardd.service.template`, `templates/pitrac-camd.service.template`, `templates/pitrac-lm.service.template`, `templates/pitrac-web-v4.service.template`
  - `tests/test_camera_lock_permissions.py`, `tests/test_m0_installer.py`
  - `tmpfiles/pitrac-v4.conf`
  - `udev/99-pitrac-mira220-pm.rules`

### Bucket 3 — Phase `2B-2` extraction (`16` files, `GPL-2.0-only` → `AGPL-3.0-or-later`)

- **Precondition (must complete before relicensing into `Software/webui/`):** Decouple from upstream `GPL-2.0-only` `server.py`, `db/database.py`, `db/repositories.py`, and `models.py` (currently imported directly by `shot_admission.py`, `tests/test_board_v4_integration.py`, `tests/test_guided_calibration.py`, and `tests/test_wave2_remediation.py`).
- **16 owner-authored V2 web-server files** (`Software/pitrac-rpi5/Software/web-server/`):
  - `v2_board_manager.py`, `v2_calibration_importer.py`, `v2_camera_manager.py`
  - `hardware_profile.py`, `shot_admission.py`, `guided_cal_coverage.py`
  - `static/js/board_v4.js`, `templates/board_v4.html`
  - `db/migrations/005_board_v4_event_ledger.sql`, `db/migrations/006_board_v4_event_tombstones.sql`, `db/migrations/007_board_v4_carry_validity.sql`, `db/migrations/008_board_v4_monotonic_shot_ids.sql`
  - `tests/board_v4_status.test.cjs`, `tests/test_board_v4_integration.py`, `tests/test_guided_calibration.py`, `tests/test_wave2_remediation.py`

### Bucket 4 — Phase C3 deletion (`Software/pitrac-rpi5/` removal & `REUSE.toml` cleanup)

- **Action (only after Phases C1 and `2B-2` complete and `Software/boardd/` + `raw12_charuco_calibrator.py` + `test_raw12_charuco_calibrator.py` are relocated):** Delete the remaining upstream `GPL-2.0-only` mirror under `Software/pitrac-rpi5/` (remaining `LMSourceCode/`, upstream `web-server/`, upstream `packaging/` scripts/templates, mirror `LICENSE*` / review docs, and vendored `rpicam-apps`, `ED*`, and `lucide.min.js` files).
- **`REUSE.toml` cleanup:** Remove the `Software/pitrac-rpi5/**` block and its subordinate `Software/pitrac-rpi5/` exception blocks (`boardd`/`raw12_charuco_calibrator.py`, `rpicam-apps` `BSD-2-Clause`, `lucide.min.js` `ISC`, `ED*.cpp` `MIT`, `ED*.h` `GPL-3.0-or-later`, and `motion_detect_stage.cpp` `BSD-2-Clause AND GPL-2.0-only`).
- **End state:** A pure 3-tier copyleft repository (`CERN-OHL-S-2.0` hardware, `GPL-3.0-or-later` firmware/daemons/C++ engine/ML scripts & weights, `AGPL-3.0-or-later` web UI), plus a planned `TRADEMARK.md` covering the `LibreLoft` name and marks.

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
