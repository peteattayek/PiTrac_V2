<!-- SPDX-License-Identifier: GPL-2.0-only -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Upstream Sync, Provenance & Licensing Manifest (`PiTracLM/PiTrac` ↔ `PiTrac_V2`)

This directory (`Software/pitrac-rpi5/`) is the clean staging mirror of **`PiTracLM/PiTrac`** on branch `feature/pitrac-rpi5-integration` inside `PiTrac_V2`. Every relative path under `Software/pitrac-rpi5/` mirrors `PiTracLM/PiTrac` 1:1 so the completed Board v4 integration can be exported directly as a clean upstream PR while preserving full backward compatibility for Board 1, Board 2, Board 3, and Pico installations.

## 1. Upstream Base Provenance

| Field | Value |
| :--- | :--- |
| **Upstream Repository** | `https://github.com/PiTracLM/PiTrac` |
| **Upstream Branch** | `feature/pico` |
| **Imported Commit SHA** | `f198139` (`cap the boost test_*.log files at 100MB, they never got cleaned up and hit 30GB`) |
| **Imported Trees** | `packaging/`, `Software/web-server/`, `Software/LMSourceCode/ImageProcessing/`, top-level `LICENSE*` files |
| **Excluded Closed / Proprietary / Non-Source Paths** | `Software/LMSourceCode/ImageProcessing/ClosedSourceObjectFiles/` (`gs_e6_response.cpp.o`), `Software/LMSourceCode/ImageProcessing/gs_e6_response.cpp.o`, `SimulatorAssets/`, `.vscode/`, `.pitrac/`, `Thumbs.db`, `__pycache__/`, `.pytest_cache/` |
| **ML Model Policy (`LICENSE.MODEL.md`)** | Official PiTrac collaboration with permission to use `yolo26-ball-detector` and `spin-predictor` (plus E6 integration). **Zero** model weights (`*.bin`, `*.param`, `*.onnx`, `*.pt`), closed binaries, or proprietary model fixtures are committed into `PiTrac_V2`; models load at runtime from `/etc/pitrac/models/` on the Pi under [LICENSE.MODEL.md](LICENSE.MODEL.md). |

## 2. Option A Dual-License Provenance Record — `pitrac_link.py` ONLY

Per owner decision (Rev 3.1 §0, Option A):

| Field | Value |
| :--- | :--- |
| **Source File in `PiTrac_V2`** | `Hardware/firmware/pi/pitrac_link.py` *(read-only firmware tree; NOT modified by this branch)* |
| **Source Commit SHA** | `9f532efe985c2265aa5e5c576c6be64ff6f2b693` (image `1.23`, independently reviewed `PASS`) |
| **Verbatim Source SHA-256** | `9D64A6DD006F21D1F619864F84D0A18CE668620EBFC6A75D4AACBE053868A8F4` |
| **Authorized Packaging Copy** | `Software/pitrac-rpi5/Software/boardd/pitrac_boardd/pitrac_link.py` |
| **Dual-License Notice** | `SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later` (approved by PiTrac V2 copyright holder exclusively for `pitrac_link.py` so `pitrac-boardd` can ship inside `PiTracLM/PiTrac` alongside `GPL-2.0-only` `web-server` and `pitrac_lm`) |
| **Permitted Adaptation in Packaging Copy** | Minimal additive `on_ticket=None` pre-write callback parameter in `Link.cli()` so `pitrac-boardd` durably `fsync`s `(session, ticket, intent, state="ISSUED")` before transmitting the first command byte; all Protocol 4 framing, CRC-16, ticketed retry/abort, and TBYB update logic remain byte-faithful to `9f532ef`. |
| **Ongoing Sync Owner** | PiTrac V2 / PiTrac integration maintainer — whenever `Hardware/firmware/pi/pitrac_link.py` advances on `main`, re-sync `Software/boardd/pitrac_boardd/pitrac_link.py`, update the SHA-256 above, and re-run the `pitrac-boardd` + `test_pitrac_link` suites. |

### Non-Relicensed `PiTrac_V2` Files (License Boundary Enforced)
The following `PiTrac_V2` files remain strictly **`GPL-3.0-or-later`** and are **NOT** copied or relicensed as `GPL-2.0-only`:
- `Hardware/firmware/pi/pitrac-rpi5-on.service` (SHA-256 `384BF871…D34A671`)
- `Hardware/firmware/pi/pitrac-rpi5-on-shutdown.sh` (SHA-256 `8FBB5104…26ECCA413`)
- `Hardware/firmware/pi/90-pitrac-persistent.conf`
- `Hardware/firmware/pi/install.sh`
- All `Hardware/firmware/src/*`, `Hardware/firmware/tests/*`, `Hardware/firmware/tools/*`, and `Software/camera-comparison/*`

On Board v4 Pi installations, the V2 power-contract units are installed from the companion `pitrac-v2-board-support` package / `Hardware/firmware/pi/` directory under their original `GPL-3.0-or-later` license; all **newly authored** RPi 5 integration files under `Software/pitrac-rpi5/` carry `SPDX-License-Identifier: GPL-2.0-only`.

## 3. Release `.deb` Packaging Scope

`packaging/build.sh dev` is the direct-on-Pi development installer. Dedicated release `.deb` packaging (`pitrac-lm`, `pitrac-web`, `pitrac-boardd` maintainer scripts calling `hardware-profile.sh` in `preinst`/`postinst` before any side effect) is tracked as a separate M7 release deliverable before upstream merge.

## 4. Ordered Patch Series (Rev 3.1 Milestones M0–M3 + M5a Tooling, landed in `f0fd7a3`)

| Patch | Milestone | Scope |
| :--- | :--- | :--- |
| `0001-m0-installer-hardware-profile` | M0 | `packaging/lib/hardware-profile.sh`, early `--profile=board_v4` resolution in `packaging/build.sh` before `pin_libcamera_workaround`/GPIO25/groups/sudoers/restarts, `packaging/lib/web-service-install.sh`, `packaging/scripts/verify-v4-boot.sh`, `configure-cameras.sh`, 4 Board v4 service templates (`pitrac-boardd`, `pitrac-camd`, `pitrac-lm`, `pitrac-web-v4`), `packaging/polkit/50-pitrac-web.rules`, `packaging/tests/test_m0_installer.py` |
| `0002-m1-pitrac-boardd` | M1 | `Software/boardd/pitrac_boardd/`: Option A dual-licensed `pitrac_link.py` copy with pre-write `on_ticket` hook, single serialized UART worker (`daemon.py`), `SO_PEERCRED` 3-user leases (`leases.py`), unified disarm-before-handover, `fsync` ticket journal (`ticket_journal.py`), `UPD_APPLY` A/B TBYB OTA & `LINK_HIST` 16-word deltas (`ota.py`), `pitrac-rpi5-on-shutdown.sh check` verdict parser, `tests/test_pitrac_boardd.py` |
| `0003-m1-m3-web-server-board-v4` | M1/M3/E | `hardware_profile.py`, `v2_board_manager.py`, `v2_camera_manager.py`, `v2_calibration_importer.py`, `strobe_calibration_manager.py` (strict boolean `safe` + 4 operational gates), `pitrac_manager.py` (systemd `pitrac-lm.service` lifecycle on v4), `shot_admission.py`, `db/migrations/005_board_v4_event_ledger.sql` (persist-first `event_key` & per-connector `sim_delivery_ledger`), `MetricValidity`, dedicated `/board-v4` Cockpit UI (`templates/board_v4.html`, `static/js/board_v4.js`, `/api/v2/*`), `configurations.json` Board/Enclosure v4 options, `tests/test_board_v4_integration.py` |
| `0004-m2-cpp-v4l2-mira220-backend` | M2 | `v4_hardware_profile.hpp/.cpp` fail-closed startup & GPIO/SPI isolation in `lm_main.cpp`/`pulse_strobe.cpp`/`gs_fsm.cpp`, `camera_backend.hpp`, `v4l2_mira220_backend.hpp/.cpp` (native V4L2/RP1-CFE `GREY`/`Y12P`, bench-proven `0x1003`/`0x10F0`/`0x1001` `I2C_SLAVE_FORCE` slave switch, commissioning, safe mode switch, `/run/pitrac-camera/camera.lock`), `v4_board_client.hpp/.cpp` (persistent session socket), `v4_camd_main.cpp` (`pitrac_v4_camd` least-privilege camera daemon + warm `YOLO26` `736×544`), Debian 13 Trixie `libcamera 0.8.0` compatibility guards (`core/buffer_sync.hpp`, `core/rpicam_app.cpp`, `core/options.cpp`, `meson.build`) |
| `0005-m3-cpp-join-metrology-spin` | M3 | `shot_joiner.hpp/.cpp` (cross-generation disarm + resync + heartbeat), `v2_pulse_matcher.hpp/.cpp`, `stereo_reconstructor.hpp/.cpp`, `v2_spin_estimator.hpp/.cpp` (same-camera continuous `cv::Vec3d` + full `R_world_from_mid` + Rodrigues `log(R)/Δt`), `v2_shot_pipeline.hpp/.cpp` (unified join → match → stereo → spin → `ShotResult`), `meson.build` + native CMake C++20 `tests/v4_replay_tests/` suite |
| `0006-m5a-raw12-charuco-calibrator` | M5a | `Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py` (`DICT_5X5_250`, `11×8`, `20/15 mm`, pose-disjoint holdout `<= 0.50` native px, `result.schema.json` output) + `tests/test_raw12_charuco_calibrator.py` |
