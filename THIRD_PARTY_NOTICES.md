<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Third-Party Notices & Provenance — PiTrac V2

This file tracks third-party software, hardware reference designs, and external
dependencies used by PiTrac V2 so license compatibility and attribution remain
explicit and auditable.

---

## 1. Main / `feature/fw-shot-path` branch

### Software & firmware dependencies

| Component / Path | Upstream / Copyright | License | Compatibility & status |
|---|---|---|---|
| **Raspberry Pi Pico SDK** (2.3.0, fetched at build time; not committed) | Raspberry Pi (Trading) Ltd. | `BSD-3-Clause` | Compatible with `GPL-3.0-or-later`. |
| [`Hardware/firmware/pico_sdk_import.cmake`](Hardware/firmware/pico_sdk_import.cmake) & [`Hardware/firmware/tools/pulsegen/pico_sdk_import.cmake`](Hardware/firmware/tools/pulsegen/pico_sdk_import.cmake) | Copyright 2020 Raspberry Pi (Trading) Ltd. | `BSD-3-Clause` | Full license text embedded in file; mapped in [`REUSE.toml`](REUSE.toml). Compatible with `GPL-3.0-or-later`. |
| [`Hardware/firmware/tests/rom_scan.c`](Hardware/firmware/tests/rom_scan.c) | Copyright (c) 2023 Raspberry Pi (Trading) Ltd. (`pico-bootrom-rp2350`, `src/main/arm/varm_blocks.c`) | `BSD-3-Clause` | Host test oracle only; never linked into shipping firmware. SPDX-tagged; compatible with `GPL-3.0-or-later`. |

### Hardware schematics, symbols, and footprints

| Component / Path | Origin / Attribution | License / Status | Action / Notes |
|---|---|---|---|
| [`Hardware/The_One_Board_To_Rule_Them_All/RP2350_80QFN_minimal.kicad_sch`](Hardware/The_One_Board_To_Rule_Them_All/RP2350_80QFN_minimal.kicad_sch), [`MCU_RaspberryPi_RP2350.kicad_sym`](Hardware/The_One_Board_To_Rule_Them_All/MCU_RaspberryPi_RP2350.kicad_sym), `RP2350_80QFN_minimal.pretty/` | Adapted from Raspberry Pi *RP2350B QFN80 Minimal Design Example* (Rev 2, 2024-01-03, `Raspberry Pi Ltd`) | `BSD-3-Clause` (upstream Raspberry Pi hardware design files) + `CERN-OHL-S-2.0` (PiTrac V2 modifications) | Compatible input under CERN-OHL-S v2 with preserved Raspberry Pi attribution; recorded in [`REUSE.toml`](REUSE.toml). Update title block on next KiCad edit to show both PiTrac V2 CERN-OHL-S v2 notice and Raspberry Pi provenance. |
| [`Hardware/The_One_Board_To_Rule_Them_All/Library.pretty/`](Hardware/The_One_Board_To_Rule_Them_All/Library.pretty/PQFN-8-EP_6x5mm_P1.27mm_Generic_ThermalVias.kicad_mod) (`PQFN-8-EP_6x5mm_P1.27mm_Generic_ThermalVias.kicad_mod`) | Generic Vishay/IPC thermal-via PQFN-8 footprint (KiCad community / datasheet derived; no proprietary header embedded) | **Audit pending before public hardware release** | Confirm provenance (KiCad official library `CC-BY-SA-4.0` w/ design exception vs. custom/redraw) before public release. |
| [`Hardware/IR_LED_Strobe/VSMA1085250.pretty/`](Hardware/IR_LED_Strobe/VSMA1085250.pretty/DIODE_VSMA1085250_VIS.kicad_mod) (`DIODE_VSMA1085250_VIS.kicad_mod`) | Vishay `VSMA1085250` / `VSMA1085400` LED footprint recovered from PCB | **Audit pending before public hardware release** | Confirm it did not originate from a redistribution-restricted CAD portal (e.g., UltraLibrarian / SnapEDA); redraw from Vishay datasheet dimensions if uncertain. |
| [`Hardware/The_One_Board_To_Rule_Them_All/Pi Connector Parts.kicad_sym`](Hardware/The_One_Board_To_Rule_Them_All/Pi%20Connector%20Parts.kicad_sym) | Project-local schematic symbols (`IRLU024NPBF`, etc.) | **Audit pending before public hardware release** | Confirm symbols are author-drawn or from compatible open libraries. |
| Mira220 camera, [six layers](Hardware/Mira220/README.md) and [four layers](Hardware/Mira220-4L/README.md) | Original symbols and manufacturer-dimensioned footprints and visual models for CSP-87, DCT-8, YXC YSO110TR 3225 and JUSHUO AFC01. Local 0402 and test-pad footprints use KiCad-compatible land dimensions with simplified legends. Rev E introduced the Samsung CL10 0603 land pattern and dimensioned CLA020-PCG clearance drawing retained in Rev F. Other footprints and model references from KiCad 10. | `CERN-OHL-S-2.0` design; official KiCad library use under the [design exception](https://www.kicad.org/libraries/license/). | ams OSRAM DS000642 v9-00, the supplied Altium reference, Samsung CL10 reflow specifications, the Commonlands CLA020-PCG drawing and STEP, and the Arducam B0526 STEP (mounting comparison) were consulted, not redistributed. |

---

## 2. `feature/pitrac-rpi5-integration` branch (`Software/pitrac-rpi5/`)

The `Software/pitrac-rpi5/` tree stages upstream `PiTracLM/PiTrac` integration.
Full upstream provenance is maintained in `Software/pitrac-rpi5/UPSTREAM_SYNC.md`
on that branch. Summary of third-party terms present there:

| Component | Upstream License | Notes / Action |
|---|---|---|
| **Upstream `PiTracLM/PiTrac`** (`Software/pitrac-rpi5/LICENSE`) | `GPL-2.0-only` | Incompatible with `GPL-3.0-or-later` / `AGPL-3.0-or-later` in the same binary; kept across a strict process/IPC boundary from V2 `GPL-3.0-or-later` / `AGPL-3.0-or-later` components. |
| **`rpicam-apps`** (`LICENSE.RPICAM-APPS.md`, 74 files) | `BSD-2-Clause` | Compatible with GPLv2 and GPLv3. |
| **`ED_Lib`** (`LICENSE.ED_LIB.md`, Cihan Topal) | `MIT` | Compatible with GPLv2 and GPLv3. |
| **Shedskin C++ runtime** (`colorsys.cpp`/`.hpp`, `LICENSE.SHEDSKIN.md`) | `MIT` (Expat) + `BSD-3-Clause` (`random.?pp`) | Runtime library is permissive and compatible; note `LICENSE.SHEDSKIN.md` also reproduces the GPLv3 text for the Shedskin *compiler*. |
| **PiTracLM ML models** (`LICENSE.MODEL.md`, v1.1, Copyright 2026 PiTracLM) | Proprietary (All Rights Reserved) | **Zero** model weights or closed `.o` objects are committed into `PiTrac_V2`. Models load at runtime from `/etc/pitrac/models/` on the Pi under `LICENSE.MODEL.md`. |
| **`worker_thread.h`** (`Software/LMSourceCode/ImageProcessing/worker_thread.h`) | **`CPOL-1.02` (⚠ GPL-INCOMPATIBLE)** | Inherited from upstream `PiTracLM/PiTrac` (carries both `GPL-2.0-only` and `CPOL-1.02` tags). **Action required before distributing `pitrac_lm` binaries:** clean-room replace `GsThread` using standard C++ `std::thread`/`std::mutex`/`std::condition_variable` (planned during `feature/pitrac-rpi5-integration` Step 3 work). |
