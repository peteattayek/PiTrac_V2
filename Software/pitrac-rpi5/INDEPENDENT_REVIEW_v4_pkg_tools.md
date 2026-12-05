# Wave 4 independent final review — round 2

**2026-12-05 · Prototype-Ready / Bench-Bring-Up · PASS**

**Decision:** Sign off the Wave 4 candidate for controlled prototype bring-up under the agreed offline gate. F1–F5 are closed; no blocking finding remains. The prior FAIL report (SHA-256 `eadc7f75692b93d2100fa00ac01839f0e005d1adb06c26a986e40c42d154f4ad`) described an earlier candidate. This review supersedes it for the exact source manifest below. It is an offline software decision, not a claim of a successful Pi cold boot, physical capture, or redistribution clearance.

## 1. Scope and candidate identity

Reviewed `REVIEW_LOOP_HANDOFF.md` §0 and Wave 4, the actual staged and unstaged changes, and the untracked stand test. Base: `feature/pitrac-rpi5-integration` at `9c190ac7ccbf6758a293d94e6b9cdc639849659a`. The review report itself is excluded from the candidate. No changes under `Hardware/firmware/`; no commit, push, flash, board access, or real poweroff.

| Directory | Files in the candidate |
|---|---|
| `Software/pitrac-rpi5/packaging/` | `build.sh`; `lib/{hardware-profile,pitrac-common-functions,web-service-install}.sh`; `scripts/{configure-cameras,verify-v4-boot}.sh`; `templates/pitrac-boardd.service.template`; `tmpfiles/pitrac-v4.conf`; `tests/test_m0_installer.py` |
| `Software/camera-comparison/` | `conversion/{beam_composite,beam_mira60,beam_slow_motion,test_beam_composite,triggered_frames,test_triggered_frames,triggered_pairs,test_triggered_pairs}.py`; `preview/{server,test_capture}.py`; `scripts/{common,mira220-trigger,trigger-capture}.sh`; `tests/fake_v4l2_ctl.py`; `tests/{test-helpers,test-trigger,test-trigger-capture}.sh`; `web/{archive.js,pupil.js,pupil.test.mjs}` |
| Hardware tools and licensing | `Hardware/Calibration/{tools/capture_pose.py,tests/test_package.py}`; `Hardware/Stand/tools/{stand_geometry,test_stand_geometry}.py`; root `REUSE.toml` |

Cross-checked the service templates, polkit rules, boardd socket and camera-lock consumers, web DB schema/defaults and `/images` mount, `LICENSING.md`, `UPSTREAM_SYNC.md` and vendor notices. Checked `AGENTS.md`, the firmware safety constraints and the current status references.

**Integrity:** `git status --short`, `git diff HEAD`, `git diff HEAD --check`, `git ls-files --others --exclude-standard`, `git ls-files --stage`, and byte-level LF checks. **34 files / 581,661 working bytes** (33 tracked changes plus the new stand test). SHA-256 of the sorted path → `[mode, size, raw SHA-256]` JSON manifest: `295c6849ef628f2b7da5271bcbd56f65690fb52efd44d937646ce111f3eaabbc`.

In a private `git clone --local --no-checkout`, I used `git read-tree <base>`, added the 34 candidate files with canonical LF and actual modes, then ran `git diff --cached --binary --full-index --no-ext-diff <base>`. The complete patch was **251,221 bytes**, SHA-256 `aaa63f21e7f8453665bd3ac529f5b5f4aeef0dc6eec3d6f2ef888ed5adb59312`. `git apply --cached --check --whitespace=error-all`, forward apply, comparison of every resulting blob and mode, and reverse apply all passed. Candidate tree `fae446da22792dc90d0cf7a8d550549a2106389c`; reverse restored the base tree. All **12** affected shell scripts parsed with `bash -n` and contained no CR bytes. The **nine** executable entry points/tests have index mode `100755`; the three source-only libraries remain `100644`.

## 2. Prior findings — closure evidence

| Finding | Independent round-2 evidence |
|---|---|
| **F1 — Active legacy DB hidden by a central DB** | `hardware-profile.sh:203–351`. With a neutral central SQLite file, a different root home, and a stub identifying the deployed legacy account, versions **1, 2, 3** each resolved to themselves. Legacy-3 profile plus active user DB 4 failed. A still-deployed legacy unit with DB 2 and central DB 4 also failed, even on explicit v4 request. After v4 cutover the retained user DB 2 no longer overrode the v4 profile/marker, central DB 4 and v4 unit. **Closed.** |
| **F2 — Wrong image associated with migrated history** | `migrate_legacy_user_data_to_v4`, `hardware-profile.sh:716–1001`. Used the real web schema, a live WAL with committed shot 123, and two valid but different PNGs at `shots/123/impact.png`. The collision left the destination untouched and no active DB. A missing original failed whether or not the destination existed. After restoring the original, retry produced version 4, preserved the version-2 DB and image backup, and the stored shot reference resolved to the original SHA-256 `957d4ef5bd2c71c3b213ded7c2413800272b4d12783704e0b587ffa8389e2ecf`. The packaged test accepted a byte-identical collision without replacing its inode. The inverse test refused to fill a missing image in existing v4 history with unrelated legacy bytes. A private `ENOSPC` injected on destination image copy left no active/staged DB or partial image; clean retry succeeded. **Closed.** |
| **F3 — Compound `dtparam` loses I²C or leaves SPI enabled** | `hardware-profile.sh:498–557,588–650`. Exercised SPI first, last, bare, `=1`, `=yes`, and `=true` on an annotated `[pi5]` line adjacent to `[cm4]`. Each rewrite retained the I²C token, indentation, installer comment and section; set the reboot flag; then preserved exact bytes without a new flag on rerun. Packaged controls also covered SPI in the middle, `spi=off`, comment-only remainder and an untouched unrelated assignment. **Closed.** |
| **F4 — Standalone camera-mode setter did not take the lock** | `scripts/common.sh:35–96`; `scripts/mira220-trigger.sh:65,97`. Both `master` and `slave` now verify/acquire the selected lock **before the first sensor read**. With file-backed I²C and an inode-sensitive denying flock fixture, standalone, wrong-fd and correct-but-busy fd cases were all refused, with zero I²C calls. The accepting parent/child case checked the intended inode twice and made the five expected fake writes. The shipped test rejects a wrong inode even with unavailable external stat metadata. Actual Linux flock retention after child exit is separately identified in N1. **Closed for the agreed offline scope.** |
| **F5 — Sequence numbers compared directly to pixel bytes** | `tests/test-trigger-capture.sh:102–177` and `tests/fake_v4l2_ctl.py`. One warmup frame at 255 makes the first trigger exactly **sequence 256, pixel byte 0**. The short-frame case starts at 510 and checks the full sequence of the next valid frame separately from its modulo-256 pixel data. With only a four-second pre-switch delay inserted into a disposable copy, the old failing normal path reached **sequence 576, byte 64**; all **71** checks passed. **Closed.** |

## 3. Other Wave 4 requirements

- **W4-1 boot/profile:** In addition to F1/F3, the shell fixtures checked intra-DB alias disagreement, corrupt/unreadable evidence, missing profile with v4 evidence, and a trailing `[cm4]`. The managed `[all]` precedes hardware directives; a missing `nospi10` or wrong shutdown polarity is repaired. A failed inhibition-flag write leaves the boot file unchanged.
- **W4-1 system services:** Real script/fake-gpioinfo cases distinguished v1 `unused` from `[used]`, recognized v2 consumer claims, and rejected missing ownership evidence. `Type=exec` plus `ExecStartPost=… --wait-boardd` orders dependants after socket acceptance; `--lm` requires a connection rather than an inode. Missing-socket refusal ran. Inspected the unchanged narrow polkit and unit identities. No claim of native systemd activation here.
- **W4-1 installer/data:** The deployed service user's home is resolved before stopping the old services; a failed stop aborts migration. The reboot-required path stops `pitrac-web` as well as LM, camd and boardd. Backup and staged no-clobber publication are verified under F2; an already-present central DB is preserved, not silently merged with the legacy DB. Both installer and tmpfiles specify `2775` for `shots` and `images`. The warning helper and unset-`SUDO_USER` guard are correct. An extracted, unmodified `build_pitrac` function sent a fake Docker exactly one complete `run` ending in the expected image. The APT fixture tested all-filtered success and genuine failure/cleanup. The web verifier, with only its filesystem roots redirected and service commands stubbed, accepted the venv FastAPI/Uvicorn import and returned 1 for a failed import.
- **W4-2 frames, preview, movies:** Verified cumulative `bytesused` offsets, correct pixels after a short record, rejection of invalid dequeues/gaps/short captures, exclusion of unconverted triggered rows from pairs, and count/exit checks. The shell and preview select the shared lock when present/configured; preview checks fd identity. Archive tests compared actual live bytes and frame ID while display held an earlier flash. JS tests rejected duplicate or inconsistent IDs. The 32-fps test encoded a real MP4 and checked rate and individual packet times/durations; the timescale sweep covered accepted frame rates.
- **W4-2 calibration, geometry, licensing:** The session lock covers current read, expected-hash check, merge and atomic replacement. Thread/process writers and conflicts were exercised without skipped calibration targets. An unresolved STEP parent propagates unavailability; required unresolved components fail, optional ones are reported, and the shifted-camera fixture distinguishes the fitted pupil distance from the reference. `tomllib` parsed `REUSE.toml`; all **420** mirror inputs (excluding the review) had a matching annotation. Checked nine representative fallback assignments, including the GPL-3.0-or-later daemon/calibrator, GPL-2.0-only integration, and vendor exceptions. This is a coverage check, not legal clearance (N2).

## 4. Commands and observed gates

`T` = fresh `%TEMP%\w4r2-ff35af64`, `S=T\src`, `FW=S\Hardware\firmware`, `C=S\Software\camera-comparison`; `P` = `C:\Program Files\PyManager\python.exe`, `P311` = `C:\Users\ATTAYEKP\AppData\Local\Programs\Python\Python311\python.exe`, `B` = `C:\Program Files\Git\bin\bash.exe`. Tests and builds ran on disposable copies with bytecode writes disabled. Calibration used the preinstalled matching package tree via read-only `PYTHONPATH`. No packages were installed.

| Working directory and invocation | Result |
|---|---|
| `S`: `P -B -m unittest discover -s Software/pitrac-rpi5/packaging/tests -v` | **21 passed, 2 skipped** (23 total). The skips were the Linux credential and real delayed AF_UNIX listener tests. |
| `C`: `P311 -B -m unittest discover -s . -v` | **114 passed**, no skips. |
| `C/web`: `node --test archive.test.mjs capture.test.mjs decoder.test.mjs exposure.test.mjs preview.test.mjs pupil.test.mjs` | **43 passed**, no skips. |
| `C`: `B tests/test-helpers.sh`; `B tests/test-trigger.sh`; `B tests/test-trigger-capture.sh` | **112, 45, and 71 checks passed respectively**. The native-flock branch of `test-trigger.sh` was skipped. |
| `C`: `B tests/test-installer.sh`; `B tests/test-writer.sh` | **Both exited 1 before executing cases: missing `make` and `mbuffer` respectively**. These are prerequisite exits, not passes (N1). |
| `S`: `P -B -m unittest discover -s Hardware/Calibration/tests -p test_package.py -v` | **17/17**, including independent process writers. |
| `S/Hardware/Stand/tools`: `P -B -m unittest test_stand_geometry -v` | **4/4**. |

**Unchanged firmware and integration controls, also rerun:**

- The two v1.66 provenance manifests were byte-identical; all **626/626** entries matched disk. Forward and reverse applied the 1.65 delta, 1.23 cumulative, and boardd sync patches in private indexes on `f939985`, `9f532ef`, `f939985` (55/95/3 paths). Historical whitespace warnings were not Wave 4 patch failures.
- Private `reproduce_image.ps1 -Epoch 1796414400 -VerifyOnly`: `fc /b`, byte sizes and SHA-256 matched for BIN **294,396** `2eca8f953312c31c43ee3e4261e1ca3ad6548a5165d6d377ed70137a5b4e12b7`, UF2 **588,800** `c35589ab03b0226cfaafae962d7beb4d46fe2330e7442e447b7beb6624ced590`, ELF **1,907,360** `cb12cb247ad0116613e5e23aa9742b0084f2dc6721799ae4e552b9488dd367e0`. `P -B tools/elf_audit.py --self-test ELF --map ELF.map`: **11/11** self-test groups, linked audit PASS, **13,612 B** above heap. `P -B stack_bound_v166.py --self-test ELF`: fixed-image Option A **2,780/4,096 B**, **1,316 B** margin.
- MSVC Release, fresh private `vcvars64.bat` / `vcvars32.bat` environments: `cmake -S <FW>/tests -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS:STRING="/DWIN32 /D_WINDOWS" -DPython3_EXECUTABLE=<P>`; `cmake --build <build>`; `ctest --test-dir <build> -C Release --output-on-failure -j4`. **574/574 tests on x64 and 574/574 on Win32, zero compiler warnings**. Corresponding C++ `tests/v4_replay_tests` builds used `-DCMAKE_CXX_FLAGS:STRING="/DWIN32 /D_WINDOWS /EHsc"`; **1/1 each**, zero warnings.
- `P -B mutate_v166.py mut-fw --precheck`, then `P -B mutate_v166.py mut-fw` with **no filter**: **394/394 consecutive mutants caught, zero failed; clean rebuild and clean CTest both returned 0; all 152 private source/test/support files matched their clean bytes after restoration**.
- `P -B -W error::ResourceWarning -m unittest discover -s pi/tests -p test_pitrac_link.py -q`: **143 passed, 6 platform-specific skips**. `P -B -m unittest discover -s tools/tests -p test_scope.py -q` with `PITRAC_STOP_TEST` set to the private host executable: **45/45**. `P -B -m unittest discover -s tests -p test_pitrac_boardd.py -q` from boardd: **32/32**. `B pi/tests/test_shutdown_hook.sh`: **32/32**, mock only. `P -B tools/lut_from_controller.py CONTROLLER.json --out-dir src --check`: rc 0. `P -B Hardware/firmware/tools/check_doc_links.py`: **23 files, 0 problems**.

## 5. Blocking findings

None. The five prior findings were retested on the current bytes. The Linux-only checks listed in N1 were not counted as passes.

## 6. Non-blocking findings and follow-up

- **N1 — Native Linux acceptance.** `wsl.exe --exec /bin/true` failed with HCS `0x80070569`. On disposable Linux, run the delayed-listener/stale-socket test; root `systemd-tmpfiles`/`setpriv` permission test; real util-linux flock contention and inherited-lock retention after child exit; and the `make`/`cc` and `mbuffer` fixtures. The Git Bash controls are not substitutes for those kernel and service-manager semantics. Keep a real Pi cold-boot check with the bench owner.
- **N2 — Distribution licensing.** `ED*.h` contains GPL-3.0-or-later wording; the upstream ED family notice also names MIT. Preserve both and establish applicable provenance before redistributing the linked binary. No full `reuse lint` or relicensing is asserted.
- **N3 — Operator documentation.** Update `Software/camera-comparison/TRIGGER.md:39,107` to distinguish the machine lock on a provisioned v4 host from the per-user fallback on an unprovisioned host.

## 7. Final verdict

The full-tree pre-review snapshot included hidden and ignored files and `.git`: **40,051 regular files / 2,663,889,272 bytes**. A post-write comparison of paths, types, sizes and hashes confirmed that **only this existing report was replaced**. No source or prior release artifact changed.

VERDICT: PASS
