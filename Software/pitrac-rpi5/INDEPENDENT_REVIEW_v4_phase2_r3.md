<!-- SPDX-License-Identifier: GPL-2.0-only -->
# PiTrac V2 Phase 2 r3 — Independent Re-Review & Bucket B Backlog

**Verdict:** **GO — Supervised Prototype Data Collection** (simulators disabled; `0` Bucket A blockers).  
**Stage 1 (`LIVE-once` R4):** **PASS — retained** (`0` blockers, byte-identical to R4).  
**Commercial accuracy (`P11`) & live simulator delivery (`P10`):** **Deferred / ON HOLD**.

> **Offline software-gate scope:** Existing owner-controlled bench safety procedures and authorized ARM64 Linux build/hardware verification remain in effect before live shots.

## 1. Frozen Gate Artifacts (Verified 2026-12-13)

- **Branch / HEAD:** `feature/pitrac-rpi5-integration` @ `56c3e36f4581fafaacbc82d711530da2ab165084`
- **Firmware exclusion:** `0` files under `Hardware/firmware/` included (`1.74` r2 stays isolated until next stage).

| Artifact | Size / Scope | Verified SHA-256 | Gate Status |
|---|---|---|---|
| Stage 1 `PiTrac-LIVE-once-R4-review.zip` (`r4.sha256`, 18 files) | 327,911 B (`daemon.py` & `test_pitrac_boardd.py` unchanged) | `422D9C675EE2115332C343EF4260823FEFE1C18B74A06B16A3079E74DCB5B885` | **PASS — retained** |
| Phase 2 `PiTrac-Phase2-r3-review.zip` (`69/69` entries CRC clean) | 795,486 B (`56/56` files under `Software/pitrac-rpi5/`, 13 changed from r2) | `E199F495610ABDA065178782DAD9FE2D432D4076EA07A09A3452E371D6D457A6` | **GO — Supervised Data Collection** |
| `phase2-r3.sha256` (`56/56` identical to worktree) | 6,412 B | `9F068E190D6322F4C4D240C2C5482E17F680C7DA2D49ABF035DFD14485C5D3EC` | **PASS** |
| `Phase2-r2-to-r3.diff` (25 hunks across 13 files) | 58,143 B | `90C7F0B4139A76282B538EE03A6B61AE07BDAC922FA3CF0D656133CFE83699D1` | **PASS** |

## 2. Bucket A — True Prototype Blockers (`0` remaining)

| Gate Criterion | Result | Verification Highlights |
|---|---|---|
| Hardware & strobe safety | **PASS** | Stage 1 R4 (`ENOSPC` + serial `EIO` teardown) retained unchanged (`daemon.py` & `test_pitrac_boardd.py` byte-identical). |
| RAW12 archival & replay | **PASS** | Forced RAW12 selection, unpacking & truncation rejection, `UNAVAILABLE` metric printing, extended replay parity checks. |
| Ordinary-shot metrology | **PASS** | `420/420` synthetic 5-observation ballistic controls recovered expected speed, VLA, and HLA across speeds, launch angles, and target headings. |
| `R2-F1` sparse bounce rejection | **PASS** | [v2_pulse_matcher.cpp](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp): 6 m/s `(0, 2, 4)` shallow bounce `[0, 19, 44.667] ms` rejected as `kNonBallisticBounce`; 3-point flat putt stays `kMatRolling`; `+2°` airborne control intact. |
| `R2-F2` spin wrap & symmetry | **PASS** | [v2_spin_estimator.cpp](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp): dynamic `max_k` + bidirectional `(1->2)` / `(2->1)` check rejected `(5, 20) ms` identity, `(5.000, 19.815) ms` `+12,000` vs `-112 RPM`, and swept `61,574` noiseless rotation pairs across `94` interval combinations with `0` false accepts. |
| `R2-F3` simulator freshness & provenance | **PASS** | [sim_manager.py](Software/web-server/sim_manager.py), [ogs_sim.py](Software/web-server/sims/ogs_sim.py), [e6_sim.py](Software/web-server/sims/e6_sim.py), [gspro_sim.py](Software/web-server/sims/gspro_sim.py), [shot_admission.py](Software/web-server/shot_admission.py), [server.py](Software/web-server/server.py): `48/48` simulator checks passed (post-sleep gap checks + missing Board v4 `session_id` / `captured_unix_ms` withheld); disconnected-sim SQLite persistence & `event_key` deduplication verified (`0` sim writes). |

## 3. Offline Verification Baseline (All 7 Suites Clean)

1. `boardd`: **68 passed, 0 failed** (`python -B -m unittest discover -s Software/pitrac-rpi5/Software/boardd/tests -v`)
2. `packaging`: **23 passed, 0 failed, 2 skipped** (`test_packaged_identities_and_first_boot_lock`, `test_delayed_boardd_listener_must_actually_accept`)
3. `node_cockpit`: **6 passed, 0 failed** (`node --test Software/pitrac-rpi5/Software/web-server/tests/board_v4_status.test.cjs`)
4. `web_pytest_full`: **928 passed, 0 failed, 1 skipped** (`8 subtests passed`, `1 warning`; skipped: `tests/test_pico_firmware_bounds.py::test_python_pico_bounds_match_firmware_config_h`)
5. `cpp_v4_replay`: **28/28 C++20 replay suites passed** (`1/1` CTest `v4_pipeline_replay Passed 0.33 sec`, MSVC Release `/W4 /WX`, `0` warnings)
6. `charuco`: **8 passed, 0 failed** (`test_raw12_charuco_calibrator.py`)
7. `doc_links`: **0 problem(s)** (`Hardware/firmware/tools/check_doc_links.py`)

## 4. Bucket B — Track-for-Later Backlog (Non-Blocking for Data Collection)

| Item | Notes & Target Revision Timing |
|---|---|
| Sparse 3-of-5 bounce adversarial corner case | 4.25 m/s synthetic bounce with simultaneously missed pulses 1 & 3 can still report `+8.93°` instead of `-12.61°`; complete 5-observation trajectory is rejected. Revisit after reviewing real stereo captures. |
| Archive wall-clock `captured_utc` | [v4_dataset_archive.cpp](Software/LMSourceCode/ImageProcessing/v4_dataset_archive.cpp#L1013-L1018) populates `captured_utc` at archive write time instead of forwarding the earlier joined-shot UTC (event identity, monotonic camera timestamps, and pulse timing remain intact). |
| Extreme spin coincidences & malformed producer payloads | Continue adversarial hardening against real capture distributions; harden remaining edge inputs (e.g., JSON Unicode surrogates at `v4_dataset_archive.cpp:1241–1267`). |
| Simulator connector micro-timing | Revisit OGS/E6/GSPro edge timing before enabling live simulator-connected operation (`P10`). |
| Deferred prototype infrastructure items | `R2-N1` (journal rollback on `ENOSPC` / `EIO`), `R2-N3`, `R2-N5`, `.param` SHA-256 + pipeline config replay restore (keep weights/config frozen for now), extra SQLite 3D telemetry columns (use lossless shot archives as engineering record), Firmware `1.74` `0x07..0x0A` opcode adoption, release `.deb` packaging (`I7`), and `P11` commercial accuracy certification. |
