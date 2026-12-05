<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Independent final review: Wave 3 vision and RAW12 calibration

**PASS for the Prototype-Ready / Bench-Bring-Up offline software gate.** The three prior findings are closed. Fresh x64 and Win32 builds each passed all 19 replay suites without warnings; RAW12 passed 7/7, and both consecutive compatibility runs passed 46/46. This sign-off covers the working-tree bytes identified below, not an on-board build or physical firing test.

## Scope and verification performed

2026-12-05. Independent re-verification on `feature/pitrac-rpi5-integration`, HEAD `462c59cbb422b92a67c8ac9a18b9ca4b8a42299b`. Compared the working tree with HEAD and the W3-1 through W3-4 requirements in `REVIEW_LOOP_HANDOFF.md:168-200`, including the owner-authorized F2 files and clarified F3 criterion. This replaces the previous failed report (SHA-256 `cd2d121f346af030556f9eaf1d376bb1a00ac8150bd7366b238e036059b1b16b`). No prior precheck or test result was used in place of a fresh gate.

The disposable root `$T` was `C:\Users\ATTAYEKP\AppData\Local\Temp\1\pitrac-w3-resign-4885be0d-773d-4a52-bef9-f4e8f1cc472e`. Copied the current ImageProcessing, web-server, boardd and calibration schema/template fixtures under `$T/copy` in their relative layout. Cross-checked all 37 scoped copy hashes against the checkout. Relative source paths below are under `Software/pitrac-rpi5/Software/` unless identified otherwise. No board contact, flash, physical power operation, commit or push.

### Gate results

| Gate | Exact result |
|---|---|
| x64 Release | `100% tests passed, 0 tests failed out of 1`; `Total Test time (real) =   0.21 sec`. 19/19 suites; build warnings: 0. Executable PE machine `0x8664`, 596480 bytes. |
| Win32 Release | `100% tests passed, 0 tests failed out of 1`; `Total Test time (real) =   0.29 sec`. 19/19 suites; build warnings: 0. Executable PE machine `0x014c`, 549888 bytes. |
| RAW12 calibrator | `7 passed in 8.96s`; all seven collected cases executed. |
| Wave 2, run 1 | `46 passed, 1 warning in 4.26s`; 11 Board v4 integration + 35 remediation cases. |
| Wave 2, run 2 | `46 passed, 1 warning in 3.55s`; same 11 + 35 cases, new process and scratch directory. |

The single registered CTest executable runs all 19 suites. MSVC `19.38.33134.0`, MSBuild `17.8.3+195e7f5a3`, Windows SDK `10.0.22621.0`. For each architecture the generated Release project had `MaxSpeed, Level4, TreatWarningAsError=true`; **12/12 actual `CL.command.1.tlog` compile records** contained `/O2 /W4 /WX`. Both binaries printed:
```text
1: [PASS] TestHardwareProfileFailClosed
1: [PASS] TestV4L2Mira220BackendFakeIO
1: [PASS] TestShotJoinerDecisiveCrossGenAndHeartbeat
1: [PASS] TestV2PulseMatcherPhysicalAndTieRule
1: [PASS] TestStereoReconstructorAndStage1Mono
1: [PASS] TestSameCameraSpinOffAxisNonzeroRotation
1: [PASS] TestEndToEndV2ShotPipelineStereoAndMonoWithholding
1: [PASS] TestReadyBallGateGeometryAndModes
1: [PASS] TestSessionControllerDryLiveAndRecoveryLoop
1: [PASS] TestSubpixelBallRefinerAndCrop
1: [PASS] TestBoardV4RigAndSessionConfigLoader
1: [PASS] TestBestSameCameraSpinSelection
1: [PASS] TestSlaveRaw12DigitalGainUnpackAndLambertianRefiner
1: [PASS] TestWave3StereoPermutationInvarianceAndAmbiguityRejection
1: [PASS] TestWave3LeftHandedHlaAndSpinViewCompensation
1: [PASS] TestWave3BlurWindowRejectionAndUnknownBlur
1: [PASS] TestWave3ShotJoinerBaselineModeDeadlineDupsAndIdleRetry
1: [PASS] TestWave3RigLoaderRmsWitnessesAndBoundsChecks
1: [PASS] TestWave3ReadyBallFrameTimestampFreshness
1: ALL 19 C++ M1/M2/M3/M4/M5 + WAVE 3 REPLAY SUITES PASSED.
```

### Closure of prior findings

**F1 - closed: ready-ball evidence now expires from capture time.** In `v4_shot_session.cpp:303-375`, readiness checks the V4L2 monotonic timestamp before and after detection and retains the contributing capture time. `StepArmedCycle` passes the resulting deadline to the final pre-arm check in `shot_joiner.cpp:172`. Test 19 exercised fresh and queued frames, zero/far-future timestamps, inter-hit expiry, fresh evidence after expiry, and healthy armed idle longer than 15 s. It passed in both binaries.

Independent control: two valid CAM0 frames 25 ms apart, default two-hit gate and 5000 ms TTL, real controller/backend code with fake camera/board I/O. The separate x64 `check.exe` linked the 11 production objects from the fresh build, not the replay main. The same queued-frame case that previously armed at 6006 ms now makes **zero** arm requests; fresh input still arms exactly once. Exit 0. `age_at_arm_ms=-1` means there was no arm call. The age column is the latest queued-frame age at the start of dequeue, before simulated inference latency.
```text
heartbeat_ms=0 inference_ms=5000 latest_age_at_dequeue_ms=6 ready_seen=0,0 arm_calls=0 live=0 age_at_arm_ms=-1
heartbeat_ms=6000 inference_ms=0 latest_age_at_dequeue_ms=6006 ready_seen=0,0 arm_calls=0 live=0 age_at_arm_ms=-1
heartbeat_ms=4994 inference_ms=0 latest_age_at_dequeue_ms=5000 ready_seen=0,0 arm_calls=0 live=0 age_at_arm_ms=-1
heartbeat_ms=0 inference_ms=0 latest_age_at_dequeue_ms=6 ready_seen=1,1 arm_calls=1 live=1 age_at_arm_ms=6
```

**F2 - closed: same-timestamp imports are distinct; valid pre-nonce stereo survives upgrade and restore.** Reviewed `web-server/v2_calibration_importer.py:_mint_calibration_revision`, `validate_v2_intrinsics_payload`, and the explicit stereo-to-mono binding checks used by the effective database view and bulk restore. Fresh imports mint a nonce. New-format restores reproduce the content-bound revision, including holdout RMS and source hash. For genuine pre-nonce records the historical fields must reproduce the stored revision; an absent nonce stays absent across subsequent restores. This preserves historical bindings without pretending old hashes included RMS or source hashes.

Both compatibility runs passed `test_w2_6_same_timestamp_mono_reimport_produces_distinct_revisions_and_invalidates_stereo` and `test_pre_nonce_stereo_survives_upgrade_and_backup_restore`. A separate fixed-clock SQLite probe performed three CAM0 imports (including identical parameters), changed RMS, restored modern stereo, attempted an RMS edit, seeded historical revisions computed independently of the importer, serialized/restored twice, and attempted a matrix edit without the separate CAM0 stereo digest. Exact output, exit 0:
```text
pinned_time=2026-12-05T17:00:00+00:00 CAM0_imports=3 distinct_revisions=3 stereo_after_reimport=invalidated
modern_restore=bound modern_RMS_edit=stereo_withheld
pre_nonce_CAM0=380259b33f3911dda124b2c9 pre_nonce_CAM1=36ec24fbf5c543b8ca2b0c75 effective_stereo=validated serial_restores=2/2 edited_K=stereo_withheld
```

**F3 - closed under the clarified criterion.** The calibrator alone is `GPL-3.0-or-later`. The remaining 34 scoped ImageProcessing files plus both F2 web-server files are `GPL-2.0-only`: **37/37** match their required SPDX identifiers. Enumerated all 74 pre-existing upstream BSD-tagged files at HEAD; none intersect the change set. Compared actual worktree bytes individually against `git cat-file --filters HEAD:<path>` (the configured checkout EOLs), including the two notice files. Observed:
```text
BSD-2-Clause upstream files: 74/74 byte-identical to checkout-filtered HEAD; mismatches=[]; list_sha256=28d84e45ff5a9d646c1b93b9055a0891278e2d18276d808f24ea41f633180c17
upstream notices/license text: 2/2 byte-identical to checkout-filtered HEAD; mismatches=[]; list_sha256=a61764af3c864ede0faa8b8daabda84e7062cdcc66248eddd2613e623cdb75b9
```
Notices checked: `Software/pitrac-rpi5/LICENSE.RPICAM-APPS.md` and root `THIRD_PARTY_NOTICES.md`. No upstream license was relabeled.

### Completeness against the Wave 3 handoff

| Item | Source paths and evidence |
|---|---|
| W3-1: joining and lease | `shot_joiner.*`, `v4_board_client.*`, `v4_shot_session.*`, `lm_main.cpp`: verified retained baseline and mode/session checks, deadline after final heartbeat and queue probes, bounded newline RPC, lease-loss handling, idle vs partial activity, and same-event-key publish retries. Replay exercised baseline changes, epoch/deadline, extra frames, retries and idle slices. |
| W3-2: shot metrology | `v2_shot_pipeline.*`, `v2_pulse_matcher.*`, `v2_spin_estimator.*`, `v4_ball_refiner.cpp`, `stereo_reconstructor.cpp`, `spin_predictor.cpp`: assignment under reordered detections, ambiguous putt withheld, LH HLA, translating textured-sphere midpoint composition, 11.2 px blur vs 6 px gate, unknown crossing, monocular ordering and zero-origin rejection. Both architectures passed. |
| W3-3: calibration | RAW12 tests exercised Y12P round trip and padded stride; real mono/stereo solver and CLI; duplicate/degenerate poses and bounded holdout; signed homogeneous W and cheirality; provisional monocular world pose and stereo metric gate; schema validation and importer compatibility. Traced `v4_rig_loader.cpp` finite stereo/world RMS and witness checks into `lm_main.cpp`. |
| W3-4: service and bounds | Inspected V4L2 frame/timeout/error paths, FourCC/bytes-used/requeue, exact I2C counts, RAII, stream/sequence resets and Close; dual-camera valid readiness, camd checked JPEG encoding/write, tight RAW12 persistence, fd-relative paths and bounded request deadline; config/tensor bounds, signal handling, startup failure/legacy mode guards, resolved board version, Camera2 lifetime/exception paths and restartable timer. Portable paths were exercised offline; Linux-only paths were source-audited. F1 directly tests the previously open capture-age path. |

### Commands and checkout integrity

Fresh CMake build directories outside the checkout. `$S = $T/copy/Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests`; commands run from `$T` using the Visual Studio Community CMake/CTest executables in `Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin`:
```text
cmake -S $S -B build-x64 -G "Visual Studio 17 2022" -A x64
cmake --build build-x64 --config Release --parallel
ctest --test-dir build-x64 -C Release --timeout 60 -V
cmake -S $S -B build-win32 -G "Visual Studio 17 2022" -A Win32
cmake --build build-win32 --config Release --parallel
ctest --test-dir build-win32 -C Release --timeout 60 -V
cl @check.rsp  (x64 F1 probe: /std:c++20 /EHsc /O2 /MD /W4 /WX); check.exe
```

Python runner: `& "C:\Program Files\PyManager\python.exe" -B`. `PYTHON_MANAGER_DEFAULT=3.11`, `PYTHONDONTWRITEBYTECODE=1`, preinstalled `%TEMP%\pitrac_w2_venv311\Lib\site-packages` on `PYTHONPATH`. Python 3.11.7, pytest 8.4.2, OpenCV 4.11.0, NumPy 2.4.3. No installation. RAW12 ran from `$T/copy`; web tests ran consecutively from the copied `web-server`, with `TESTING=true` and that directory also on `PYTHONPATH`. Exact arguments:
```text
-B -m pytest -p no:cacheprovider -v -ra Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py
-B -m pytest -o "addopts=--strict-markers --tb=short" -p no:cacheprovider -v -ra tests/test_board_v4_integration.py tests/test_wave2_remediation.py  (twice)
-B <private root>/f2-probe.py
```
No test selection filters. Web addopts omitted optional coverage reporting, retained strict markers, and exposed the pre-existing warning `PytestConfigWarning: Unknown config option: asyncio_default_fixture_loop_scope`. This was a Python runner warning, not an MSVC build warning or skipped test.

**Meson static-only audit:** Checked the root and subdirectory Meson files and `meson_options.txt`. Observed `Meson files=8 balanced control blocks=17 undeclared options=0 active unsafe math flags=0`. `meson.build:43` initializes `neon = get_option('neon_flags')` before both uses; line 56 mentions `-ffast-math` only in a comment. The combo is `arm64|armv8-neon|auto` (`meson_options.txt:46`). Verified the LM and camd source lists include the required linked modules. No native Pi Meson configure, link or hardware execution is claimed.

**Diff and packaging checks:** `git diff --name-only HEAD` plus `git ls-files --others --exclude-standard` for ImageProcessing, with the two authorized F2 paths added. Relative to the prior failed report, 32/35 image inputs are byte-identical; only `v4_shot_session.cpp`, `v4_shot_session.hpp` and `tests/v4_replay_tests/test_v4_pipeline.cpp` differ. `git diff --check HEAD` and `git diff --cached --check` exited 0. The two untracked inputs also had no whitespace diagnostics in no-index checks. As a separate round-trip check, archived HEAD with `.gitattributes`, combined the binary/full-index tracked diff with no-index patches for the two new files, applied and reversed it in a fresh temporary Git repository. Observed `forward=37/37 normalized Git text payloads match; new files=2; patch_bytes=576056; patch_sha256=d99295598f9c5d670359b8dcc3156e77d604bafa503da195e02402281109d3ec`; reverse restored the archived baseline with zero extra files.

**Integrity check:** Compared before/after SHA-256 contents and paths of the complete working tree, including ignored and hidden files; only root `.git` metadata excluded, links recorded without following them. Baseline: 34,759 files, 26,774 directories, 2,562,646,337 bytes; 271 existing `__pycache__`, 0 `.pytest_cache`, 2 `.venv*` directories. `git diff --quiet HEAD -- Hardware/firmware` exited 0. No firmware tools or builds ran. The post-write integrity gate for issuing this report requires the following exact delta; no other file, cache, environment, or firmware path changed:
```json
{"added":[],"removed":[],"changed":["Software/pitrac-rpi5/INDEPENDENT_REVIEW_v4_vision_cal.md"]}
```

## SHA-256 inventory of reviewed inputs

Raw checkout SHA-256 and byte sizes, not Git object hashes. Paths relative to `Software/pitrac-rpi5/Software/`. ImageProcessing: 35 files / 799,673 bytes. Authorized F2: 2 files / 154,759 bytes. Total: **37 files / 954,432 bytes**. `v4_bounds_checks.hpp` and `web-server/tests/test_wave2_remediation.py` are included even though untracked.

| Path | Bytes | SHA-256 |
|---|---:|---|
| `LMSourceCode/ImageProcessing/cam2_thread.cpp` | 9495 | `01482CD43943D2C3612A3D12818ACEE5C928F5A83B8BDFFDBD5140E38C03C7AC` |
| `LMSourceCode/ImageProcessing/cam2_thread.h` | 1779 | `E3ABD226D59674F6BE176480BD0F00EB7804882FACDFA3B160231FCDCB51F024` |
| `LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py` | 54390 | `FFBC95C17AC278C032C4CD00B0A6F6DBF0BA7B345BE3F7638E4B5F5D43CF6A2E` |
| `LMSourceCode/ImageProcessing/gs_config.cpp` | 20522 | `F960A88262F2F581EE0EBD80C118D488F7CF73BFFDEE658F31CAE9B92EC612B2` |
| `LMSourceCode/ImageProcessing/gs_fsm.cpp` | 49983 | `F9000AD267A0660750ACCD563B38E77CAF094EDD768B8483BC3F27120A53B1C7` |
| `LMSourceCode/ImageProcessing/lm_main.cpp` | 75525 | `765C33C6008EE6E5AD9DBB36F8DD3A67BAB44B1E91DAAD437ED571A4D1AA3975` |
| `LMSourceCode/ImageProcessing/meson.build` | 10177 | `74FC56DEFB4F5E987721D335A79E0F0B942D12BBAD7E5115BB6912C50EB2DB65` |
| `LMSourceCode/ImageProcessing/ncnn_detector.cpp` | 10101 | `1B4C22DB11A36874AF9C3949E866F497883F52021692D373E03CC2A77FE1C88D` |
| `LMSourceCode/ImageProcessing/pulse_strobe.cpp` | 37539 | `9D9AADE6348339596B740B132404323C5708A1CE3B1E10419A36D3413CDF4DDC` |
| `LMSourceCode/ImageProcessing/shot_joiner.cpp` | 29254 | `D61A7F4D98D7844561E6B5DBECF8CCC0641B1AB499346D3A0F6DDD3E5004559A` |
| `LMSourceCode/ImageProcessing/shot_joiner.hpp` | 4936 | `0A8E45C231F218E5EE23C43F0A9D86AF69B36D3C9B9F96F01D55C03154F4422C` |
| `LMSourceCode/ImageProcessing/spin_predictor.cpp` | 9554 | `999655856FFE72F1F3314D6FB2156C05B1C218E10FE686A89BB41AB247AE11A7` |
| `LMSourceCode/ImageProcessing/stereo_reconstructor.cpp` | 15409 | `7105B911A6856FC91ADF1EBE284EC0D15541F817EEF7C4DB897121118FD21DDD` |
| `LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py` | 34991 | `ECF0DE470E0E633559AE764A2DC609D75324800B4F557B53314E57A8980B3A3C` |
| `LMSourceCode/ImageProcessing/tests/v4_replay_tests/test_v4_pipeline.cpp` | 138386 | `A9DEF616221B9BE8D32AE63A786262F1B65B4D15FAC0A1E118AB592DCD33D422` |
| `LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp` | 9286 | `5B8AF71649C174EDDD46FD8B5D9BD10C91E1705A60691CF034E8780CDDEBE28A` |
| `LMSourceCode/ImageProcessing/v2_pulse_matcher.hpp` | 3925 | `55AF8FC19460A3A0AB562E5ABC9E5FF0BEF8E6EC216FBD1AD1F633F2D4B6364F` |
| `LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp` | 23782 | `DC04875748B454CDF3B56CB7A591908DAF8EBB73E369A0AE15615993E0149AA7` |
| `LMSourceCode/ImageProcessing/v2_shot_pipeline.hpp` | 3990 | `FF8203ED017776F6894806B698A3D491E9E9FE348BC4767FF64652D2800F82E9` |
| `LMSourceCode/ImageProcessing/v2_spin_estimator.cpp` | 11449 | `7BB3C345519A27A36A00903E0FD0287A8F9AB7EE5B9A4BEFFFBDDA252ACBD31C` |
| `LMSourceCode/ImageProcessing/v2_spin_estimator.hpp` | 4735 | `BCC9DB9C2AA67537093A5FD9411EB07FF917AF5F963CEFF51102A21B44B5D9FA` |
| `LMSourceCode/ImageProcessing/v4_ball_refiner.cpp` | 26200 | `FBB23826F32D45CAB595C8FEC97AC651E2A7685C98E45514F5A9BF2BB50C8825` |
| `LMSourceCode/ImageProcessing/v4_board_client.cpp` | 31324 | `5F8E19611E21D06AB359477184076B6DB1FC0310180A1B48F542AE8EB6B650FC` |
| `LMSourceCode/ImageProcessing/v4_board_client.hpp` | 8529 | `E75A3F6CC7D7A5AC966562D87B761626CD08AE7A5BC70EBA165E0E205DE7C656` |
| `LMSourceCode/ImageProcessing/v4_bounds_checks.hpp` | 3472 | `C6B98027E516B940F1F1758960EA5B41817D2424C56408FBE3F3C757ED62251D` |
| `LMSourceCode/ImageProcessing/v4_camd_main.cpp` | 40864 | `9D375416ACC08B17AAE0A2DE4648C93098DB57051A357E925F0BAECD497649BE` |
| `LMSourceCode/ImageProcessing/v4_hardware_profile.cpp` | 8229 | `A836A91A0E6A31990AE091EFF2DBAA83E06B8E3074FB4B0592D1E208C94F66A3` |
| `LMSourceCode/ImageProcessing/v4_rig_loader.cpp` | 25913 | `7AC039E32D0338646767BEFC382BAC88BF8184AC8341D1784251057A475F317E` |
| `LMSourceCode/ImageProcessing/v4_rig_loader.hpp` | 2843 | `916D5DC2C6B2DB3E28DC95652D54D50765866ED3D630AEB7007FCEF726A1EB48` |
| `LMSourceCode/ImageProcessing/v4_shot_session.cpp` | 26771 | `9ADD3DCB44F326C30499C30500C151D0496063C53C7497846D538BBF2E801BBB` |
| `LMSourceCode/ImageProcessing/v4_shot_session.hpp` | 6728 | `7535E68D02AD198ECFBF686C636F2E8FEAEC782BAB626DD7477E824566B8CDBF` |
| `LMSourceCode/ImageProcessing/v4l2_mira220_backend.cpp` | 45934 | `2FCAE6B984722123DEF890BE96ACA523682A81C1C87F4C671241415342166E51` |
| `LMSourceCode/ImageProcessing/v4l2_mira220_backend.hpp` | 8214 | `F53E22CC6AB90C4C0B49DFCD5D3BF3CD2057E8D293D15E919181EA06C0EEC6C9` |
| `LMSourceCode/ImageProcessing/worker_thread.cpp` | 3867 | `B1F25C657527628010D994B39BF412DEA44D1B015BB818FDA1C769B10836F4D9` |
| `LMSourceCode/ImageProcessing/worker_thread.h` | 1577 | `62CE9D86944EE64F126A7B88FE359316B41415E3D060F735CF5A4206DC38DB9B` |
| `web-server/tests/test_wave2_remediation.py` | 113786 | `D58DC0934BD30E6408782C41D8D91F92AB50A467B5343F20B1C2ACE73EA81DD7` |
| `web-server/v2_calibration_importer.py` | 40973 | `7A15F6FC83A0F3573443C08E61FFD2559397CA2536A5BEA56162F289D9F84CF9` |

## Blocking findings

None. F1 and F2 passed their formerly failing controls; F3 passed the clarified scope and upstream-preservation check.

## Non-blocking findings - post-prototype hardening

**N1.** Add a native Pi-OS or equivalent sysroot compile/link job for `pitrac_lm` and `pitrac_v4_camd`. MSVC replay and static Meson inspection do not establish compatibility with a particular deployed OpenCV/NCNN ABI, camera driver or physical rig.

## Final verdict

All required offline gates passed for the inventoried inputs.

VERDICT: PASS
