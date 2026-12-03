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

## 2. Strong-Copyleft License Boundary & `pitrac_link.py` Sync Record

Per owner licensing decision (`LICENSING.md` on `feature/fw-shot-path`, superseding the earlier Option A `GPL-2.0-only OR GPL-3.0-or-later` dual-license):

| Field | Value |
| :--- | :--- |
| **Source File in `PiTrac_V2`** | `Hardware/firmware/pi/pitrac_link.py` *(read-only firmware tree; NOT modified by this branch)* |
| **Source Commit SHA** | `466d115894ab4cad4b9d937ac46047ceb68d0597` (image `1.63`, Checkpoint 3 WP5 live, independently reviewed `PASS`) |
| **Verbatim Source SHA-256** | `90BC49F10B5E263E12033C441B9988CE2D02BD644435AC5AC494C5B84E8A76B5` |
| **Synced Standalone Copy** | `Software/pitrac-rpi5/Software/boardd/pitrac_boardd/pitrac_link.py` |
| **License Notice** | **`SPDX-License-Identifier: GPL-3.0-or-later`** — `pitrac-boardd` runs as its own isolated OS process (`pitrac-boardd.service`) communicating strictly over `/run/pitrac-boardd/board.sock` AF_UNIX IPC and never links into `GPL-2.0-only` `pitrac_lm`, so it keeps full GPLv3 anti-Tivoization and patent protections without downgrading to `GPL-2.0-only`. |
| **Permitted Adaptation in Synced Copy** | Minimal additive `on_ticket=None` pre-write callback parameter in `Link.cli()` so `pitrac-boardd` durably `fsync`s `(session, ticket, intent, state="ISSUED")` before transmitting the first command byte; all Protocol 4 & Protocol 5 (`LINK_SHOT_REPORT` `0x05`, `SHOT_PEAK_UNWATCHED = 0xFFFF`) framing, CRC-16, ticketed retry/abort, and TBYB update logic remain byte-faithful to `466d115`. |
| **Ongoing Sync Owner** | PiTrac V2 / PiTrac integration maintainer — whenever `Hardware/firmware/pi/pitrac_link.py` advances on `feature/fw-shot-path` / `main`, re-sync `Software/boardd/pitrac_boardd/pitrac_link.py`, update the SHA-256 above, and re-run the `pitrac-boardd` + `test_pitrac_link` suites. |

### Process/IPC Copyleft Boundary Rules
1. **Strictly `GPL-3.0-or-later`** (standalone PiTrac V2 processes & tools — never linked into `GPL-2.0-only` binaries):
   - All of `Software/pitrac-rpi5/Software/boardd/**` (`pitrac-boardd` daemon, client library, leases, OTA, journal, tests, docs)
   - Standalone `Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py`
   - All `Hardware/firmware/**` (including `Hardware/firmware/pi/pitrac-rpi5-on.service`, `pitrac-rpi5-on-shutdown.sh`, `90-pitrac-persistent.conf`, `install.sh`) and `Software/camera-comparison/**`
2. **Strictly `AGPL-3.0-or-later`:** any new standalone PiTrac V2 web/network UI or API server authored outside upstream `GPL-2.0-only` `Software/web-server/`.
3. **Strictly `GPL-2.0-only`** (reserved ONLY for upstream `PiTracLM/PiTrac` code and modules compiled/linked directly into upstream binaries):
   - C++ modules compiled directly into `pitrac_lm` (`v4_hardware_profile.*`, `v4_board_client.*`, `v4l2_mira220_backend.*`, `shot_joiner.*`, `v2_pulse_matcher.*`, `stereo_reconstructor.*`, `v2_spin_estimator.*`, `v2_shot_pipeline.*`, and the clean-room `worker_thread.h`/`.cpp` replacing upstream's GPL-incompatible `CPOL-1.02` header)
   - `v4_camd_main.cpp` while `pitrac_v4_camd` links upstream `GPL-2.0-only` `ncnn_detector.cpp` (in `meson.build`)
   - Python/template modules imported directly inside upstream `GPL-2.0-only` `Software/web-server/`

### Upstream License Compliance Fix
- **`worker_thread.h` / `worker_thread.cpp` (`CPOL-1.02` removal):** Upstream `PiTracLM/PiTrac` inherited `CPOL-1.02` (non-free, GPL-incompatible) in `Software/LMSourceCode/ImageProcessing/worker_thread.h`. Replaced cleanly from scratch under pure `GPL-2.0-only` using standard C++17 `std::thread`, `std::mutex`, `std::condition_variable`, and `std::atomic<bool>` while preserving the `GsThread` and `TimedCallbackThread` interfaces used by `gs_fsm.cpp` (and removing the unused `WorkerThread` sample class).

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
