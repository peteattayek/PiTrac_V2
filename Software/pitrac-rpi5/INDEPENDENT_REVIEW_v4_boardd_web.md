# Wave 2 independent review — Round 7 final gate

**2026-12-05 · Prototype-Ready / Bench-Bring-Up · PASS**

**Decision:** Sign off the Wave 2 software candidate identified below. **W2-1–W2-7 and F1–F19 are closed within the agreed offline scope.** The last blocker, F19, was reproduced against the real boardd orchestrator and the firmware's C update state machine in memory. A first or repeated same-boot failure now permits a fresh operator preflight **only with evidence that the failure belongs to this attempt**. A lost APPLY acknowledgment, an indistinguishable old receipt, and failed cleanup still block retry. No simulated failure was presented as an installation.

**Results:** 952 Python tests passed, 2 skipped; 4/4 Cockpit tests passed; x64 and Win32 Release replay each passed 1/1. All 63 candidate files passed the complete whitespace check and patch reconstruction. The owner-deferred Linux credential test is **N1**, not a pass on real Linux. This review does not establish physical readiness or authorize a flash or live operation.

## 1. Scope and verification performed

Reviewed the Wave 2 handoff (`REVIEW_LOOP_HANDOFF.md:117–166`), Option A operator policy, authorized F1 packaging and F7 worker/test changes, the actual working delta and earlier proof conditions. Verifications ran in a fresh disposable directory. Board transport, power, camera/service ownership, simulator traffic and UI fetches were simulated where needed. No board, real simulator, live output, actual flash, system shutdown, commit or push. `Hardware/firmware/` and the synchronized `pitrac_link.py` were not modified. ARM three-artifact image reproduction, fixed-ELF stack/disassembly and the firmware-wide mutation campaign are **Wave 1** gates (handoff lines 111–113); no new shipping firmware image or Wave 1 result is claimed here.

### Exact candidate, excluding this report

| Identifier | Independently verified value |
|---|---|
| Checkout / branch | `C:\Users\ATTAYEKP\Github-Personal\PiTrac_V2` · `feature/pitrac-rpi5-integration` |
| HEAD / direct parent (handoff) | `462c59cbb422b92a67c8ac9a18b9ca4b8a42299b` / `f93998533f13c28b2705f1bae6e38844557f2958` |
| Base tree / candidate tree | `6b31c1fed3a775dcd7e12ee956b082ff170290c3` / **`646a5114e3ef08d57dd3bff7c1a3c5e33499eab5`** |
| Complete delta | **55 modified + 8 new = 63 files**, **1,445,009 canonical blob bytes**: 6 boardd, 46 web, 9 packaging, 2 ImageProcessing. SHA-256 of sorted compact UTF-8 JSON `[repo_relative_path,size,sha256]` rows: `f78bf7eaa7a58dcc4deaa516a7d655e91b357d00acfcfa861204cc35af611f65`. All rows are listed below. |
| Review-generated full-index binary patch | **776,199 bytes**; SHA-256 `c2eb271e8a90920bf6c1d1756056fcb9ef7ecb1aeea8991ed77078327cff3226`. This is a content identity check, not a signature or commit. |
| Delta since Round 6 | Same 63 paths. Only `Software/boardd/pitrac_boardd/ota.py` (53,310 bytes, `06f9698eef4837bd26270b03d42a9fb7d9bedcf35dc04da6b105e94705796d13`) and `Software/boardd/tests/test_pitrac_boardd.py` (142,316 bytes, `ae2a0fa3e60cc807464fa5ba53243878f1977fd3c2ad2d51cc645389f0174659`) changed content. Paths relative to `Software/pitrac-rpi5/`. |
| Git and licensing | Actual checkout index had no staged changes. Nonignored untracked paths: the eight additions and the pre-existing report. Migration 005 appeared in status but had no canonical delta. Protected paths clean; synced `pitrac_link.py` matched HEAD blob `a442a7bc534e27ff653d34cb0269e14b5d9c534b`, checkout SHA-256 `9f900fd2d9d1b711d1b511a146d7e035136f34727a4bc92d1f373b0909cfa788`. Compared the actual SPDX lines to each base blob: 21 existing explicit notices preserved, 8 new files explicitly labeled, 34 inherited files previously headerless. Boardd and the standalone calibrator remain `GPL-3.0-or-later`; web, packaging and the ImageProcessing test retain the `GPL-2.0-only` boundary. Process separation was also exercised. |

### Offline commands and observed results

`$R` = checkout above; `$B` = HEAD above; `$T` = `%TEMP%\pitrac-w2-final-r7-16d9b979b678464393e57da0f6ef0048`; `$C="$T/candidate/Software/pitrac-rpi5"`; `$D="$C/Software/LMSourceCode/ImageProcessing"`; `$P='C:\Program Files\PyManager\python.exe'`. The system launcher was configured on `$T`; standalone commands used `-B`, `PYTHON_MANAGER_DEFAULT=3.11`, the existing `%TEMP%\pitrac_w2_venv311\Lib\site-packages`, and private HOME/USERPROFILE/TEMP/TMP/TMPDIR. Actual runtime: **Python 3.11.7**, pytest **8.4.2**, pytest-asyncio **0.23.8**. No dependency installation. Test counts below are from this final gate, not the ping-pong handoff.

| Check | Command / exact operation | Result |
|---|---|---|
| Git and checkout integrity | `git log -1 --format='%H %P %T %D'`; `git status --porcelain --untracked-files=all`; `git diff --cached --name-only`; `git -c core.safecrlf=false diff --check HEAD`; protected-path `git status --porcelain`. Used `GIT_OPTIONAL_LOCKS=0` on the checkout. `node snapshot.cjs $R <out.json>` before execution, before writing and after report replacement. | Initial and pre-write inventories identical: **39,866 files, 27,112 directories, 2,662,347,191 file bytes**, SHA-256 `a8b5805aaa9a1bb43c98be708310255329446420537cd5c33c6ee788e8e013d4`. Compared all paths/types, file lengths/content and link targets including `.git`, hidden and ignored entries. No additions/deletions; only this existing report changed. All other **66,977** entries: `dd732c9fb3424ae0961800556c94e1ad90e61d3451102e2cb98c475d72db21d9`. Prior report SHA-256: `7f43297d9fb92e1a5203a3d173f81986ece707a42889fa1da5bba429d8cc02d0`. |
| Reconstruction / F15 | From `$T`, `node reconstruct.cjs $R`: private `git init` and read-only object alternate; set `core.autocrlf=false`/`core.eol=lf`; `read-tree $B`, `checkout-index -a -f`, overlay tracked and new files except report, `add -- <paths>`, `diff --cached --check $B`, `diff --cached --binary --full-index --no-renames $B`, `write-tree`. From base: `apply --cached --check --whitespace=error`, `apply --cached --whitespace=error`; reverse with `--cached --reverse --check`, then `--cached --reverse`. | All **63** paths passed whitespace. Forward reproduced candidate tree; reverse reproduced base tree. Every executed changed file equaled its canonical blob and its checkout's filtered `hash-object --path` identity. Independent `GIT_INDEX_FILE=$T/eof.index`: one added blank line on the new remediation test produced exit **2** at line 2238; restoring the candidate returned **0**. |
| Boardd + packaging | In `$C`: `& $P -B -m pytest --strict-markers -q --tb=short -rs "--junitxml=$T/core.xml" Software/boardd/tests packaging/tests` | **32 boardd and 9 packaging passed; 1 packaging skipped**, JUnit 4.005 s. Linux root/systemd-tmpfiles/util-linux credentials test deferred by owner (N1). |
| Full web-server | In `$C/Software/web-server`: `& $P -B -m pytest -o addopts= --strict-markers -q --tb=short -rs "--junitxml=$T/web.xml" tests` | **908 passed, 1 skipped**, JUnit 76.439 s. Includes 33 Wave 2 remediation, 11 board-v4 integration, 10 database, 13 simulator API, 15 OGS. Optional legacy firmware `config.h` absent. Three warnings: pytest-asyncio config option and two Starlette deprecations. No deselection; default coverage reporting was disabled. |
| Calibrator and real subprocess result | In `$D`: `& $P -B -m pytest --strict-markers -q --tb=short -rs "--junitxml=$T/cal.xml" tests/test_raw12_charuco_calibrator.py`. A second `& $P -B -` replay retained successful `--stereo` CLI inputs/output **after** the real subprocess returned. Private web: `& $P -B "$T/rig-check.py"`; AST import check via `& $P -B -`. | **3 passed**, JUnit 4.917 s. Actual worker JSON: 2,879 bytes, SHA-256 `4f3d3bb4a9c443b30dc3857f05d978f4a22c5446cccad09707301eaad558c0de`. Fresh web interpreter imported the JSON successfully, rejected it after refocus, and never loaded the worker module. Across **34 production web Python files**, no direct boardd or calibrator import. Six malformed mono and two stereo variants rejected via direct and bulk paths. |
| JS, Bash, polkit, docs | `node --check` individually on `static/js/{board_v4,common,distortion_calibration,pico,testing}.js`; `node --test tests/board_v4_status.test.cjs`; `node "$T/ui.cjs"` in private web. Git Bash `-n` individually on `packaging/build.sh` and `packaging/lib/hardware-profile.sh`. `node -` evaluated the actual `50-pitrac-board-lm-stop.rules`. `& $P -B "$R/Hardware/firmware/tools/check_doc_links.py"` from `$T`. | **5** JS syntax checks; **4/4** UI tests; independent ordering/deadline checks; **2** Bash scripts passed. **60/60** exact polkit decisions: 3 users × 2 actions × 2 units × 5 verbs/absent verb. The rule granted only `pitrac-board` / `manage-units` / `pitrac-lm.service` / `stop`. Doc links: **23 files, 0 problems** (checkout includes ignored evidence referenced by older docs). |
| Native consumers | For `$A=x64,Win32`: `cmake -S "$D/tests/v4_replay_tests" -B "$T/$A" -G "Visual Studio 17 2022" -A $A`; `cmake --build "$T/$A" --config Release`; `ctest --test-dir "$T/$A" -C Release --output-on-failure`. `loader.ps1 x64` and `loader.ps1 Win32` linked a private C++ reader against each build's real production objects, excluding the test main; `probe.exe rig-old.json rig-4.json rig-5.json`. | Fresh MSVC **19.38.33134**, `/W4 /WX`, no build warnings; unfiltered `v4_pipeline_replay` **1/1 per architecture** (CTest totals 0.17 s / 0.21 s). On both: old effective config `loaded=0 validated=0`; 4/5-term positives `loaded=1 validated=1`, `k3=0` / `-0.006`. Original unsupported input retained in source export, not promoted to validated runtime data. |
| Independent controls | Private boardd: `& $P -B "$T/native-f19.py"`, `native63-f19.py`, `ota-guards.py`, plus `& $P -B -` for restart/disarm. Private web: `& $P -B "$T/ogs-check.py"`, plus `& $P -B -` for production-mode operator verification. `$T`: `& $P -B "$T/sensitivity.py"` (separate, disposable source copies only). | Real C/Python F19 recovery and negative cases below. Supplemental 11-case OTA guard matrix passed. Actual DB/OGS callback path, same-boot/booted success controls, dry/live restart latches and operator policy passed. **4/4 deliberately broken F19 variants** were detected; unchanged candidate passed the same drivers. |

### F19: what distinguished a fresh failure from stale history

**Source checked:** `Software/boardd/pitrac_boardd/ota.py`, `OtaIntent`, `_load_intent`, `_save_intent`, `_remember_active_apply` (line 417), `stage_and_apply` (accepted-ACK observation near line 630), and `reconcile` (lines 916–1040). Read-only counterpart: `Hardware/firmware/src/fw_update.c`, `fwu_apply`, `fwu_status`, `fwu_service`, `install_end`, `fwu_abort`; `src/link_proto.c`, `upd_status` and `link_proto_handle`.

For this gate the test did **not** simply assign `INSTALL_FAILED` to a Python mock. An x64 host DLL linked the unchanged C update state machine, hash, protocol and frame implementations against the existing firmware test fixture's RAM array, mock clock and power FSM. The real Python `pl.Link` sent framed requests over memory; decoded payloads went to the C `link_proto_handle`, and C replies returned through the frame encoder. `OtaOrchestrator` wrote and reopened its actual JSON journal. The Python power callback only recorded invocations. The fixture supplies a fixed history counter; the C fault drivers also checked no update reboot was scheduled. These are host fixtures, **not** binaries installed on a board.

Compile command in private output: `cl /nologo /std:c11 /utf-8 /W4 /WX /O2 /LD /I<fw>/tests /I<fw>/tests/mocks /I<fw>/src bridge.c <fw>/src/fw_update.c <fw>/src/sha256.c <fw>/src/link_proto.c <fw>/src/link_frame.c /Fe:bridge.dll`. The bridge includes the existing `fw_update_test.c` fixture under a renamed test main. Ran once at its default version identity **1.1/A → 1.77**, then recompiled with `/DPICO_CRT0_VERSION_MINOR=63` for the original **1.63/A → 1.69** case. Each replay ran **12 attempts over 7 sequences**, staging a valid **16,384-byte** fixture image per attempt. For timeout, advanced the mock clock just beyond `FWU_ARM_TIMEOUT_MS` (120 s); for failed flash verification, used the fixture's stuck-sector fault. The MCU itself reported ARMED with no terminal note, then VERIFIED with the failure, and IDLE after one explicitly confirmed abort. After abort, volatile size/received/version were zero but result/from/to/detail remained intact.

| Independent sequence | Observed outcome with `boots` delta 0 |
|---|---|
| First failure; same failure a second time | Both `ARM_TIMEOUT` (11) and `FLASH` (13) settled as **`RECONCILED_FAILED`, `matched=True`, `installed=False`**. First failure changed the pre-attempt tuple. On repetition that tuple was identical; the durable post-ACK observation of the cleared note distinguished the new failure. Two host reopens preserved receipt bytes. Explicit fresh preflight passed; no automatic APPLY. |
| Different second failure | Timeout followed by flash verification failure remained distinguishable and recoverable. |
| Optional read missed, then seen by monitor | After the second ACK, an unavailable immediate observation did not cancel the acknowledged handoff. A monitor on the same boot observed the matching active stage and empty terminal note. The subsequent repeated timeout remained attributable after host reopen. |
| Optional read missed, no monitor observation | Identical terminal tuple stayed **`RECONCILE_MISMATCH`, `matched=False`**; preflight returned `APPLY_UNCERTAIN`. Loss of evidence did not become proof. |
| Cleanup failure; lost ACK | `CLEANUP` (15) kept `auto_reset_forbidden=True` and retry blocked. With the APPLY acknowledgment dropped after the C code accepted it, the new timeout note did **not** release host uncertainty. Exactly one APPLY and one confirmed abort per attempt; no power callback on lost ACK. |
| Additional controls | With a genuine durable cleared-note observation, wrong source/target/slot and apparent success with **zero boots** still did not match. A true matching target on the changed slot **with a boot** passed. A legacy journal missing the optional snapshot stayed uncertain; partial snapshot and integer-instead-of-boolean witness were quarantined. An equal-size/version but different-digest cancellation did not discharge an uncertain APPLY. |

**Sensitivity:** On independent private copies, removing the cleared-note alternative reproduced the repeated-timeout lockout; trusting unchanged stale notes broke the no-observation negative; allowing `APPLY_UNCERTAIN` to use the new rule broke the lost-ACK negative; removing the reboot test for success broke the no-boot-install negative. All failed at assertions, not at compile/import. No mutation was made to the executed release copy or checkout. This is focused verification of the Wave 2 change, not the separate Wave 1 firmware-wide campaign.

### Requirements disposition

| Item | Disposition and evidence |
|---|---|
| **W2-1** | **Closed.** Lease ownership includes connection, UID and PID. Same-PID monitor disconnect did not release another connection's exclusive lease. Actual owner disconnect requires affirmative OFF/idle evidence; ambiguous disarm does not claim DRY. |
| **W2-2** | **Closed.** Option A retained (`run.sh:19`, `main.py:33`, `0.0.0.0`). Checked token/PIN, same-origin and media checks, loopback-only internal routing, typed diagnostics, upload caps, confined regular OTA files and digest-bound approval. Production-mode auth verification returned **401, 403, 403, 415, 200** for missing token, missing origin, foreign origin, missing media, and valid request. No privileged actuator was called. |
| **W2-3** | **Closed offline.** Daemon enforces readiness, status freshness and attestation at arm; probes capabilities on reconnect; positively disarms protocol 5; bounds IPC reads/timeouts; retains recovery and prunes terminal tickets. Camera release can complete cooperatively and is checked at OTA operation time. Native installed credentials remain N1. |
| **W2-4** | **Closed.** Refused BEGIN leaves other stages alone; abort requires confirmed staging and IDLE readback. Pre-APPLY interruption, post-APPLY uncertainty, a verified successful install and an attributable same-boot **failure** remain distinct. F16, F18 and F19 controls passed. |
| **W2-5** | **Closed.** Literal confirmations, positive prechecks and pulse tickets, plateau vs peak, post-pulse load proof, solved calibration, V3 cap and DAC readback covered. Cockpit clears readiness/rail/approval on unreachable, superseded or expired observations. |
| **W2-6** | **Closed.** Direct/bulk and stored calibration validation, physical witnesses and mono-to-stereo invalidation/binding exercised. Hardware profile disagreement fails closed; reset retains provisioned identity; legacy routes do not actuate v4. Actual worker and native loaders checked. |
| **W2-7** | **Closed.** Atomic persist-first session/event/ledger admission, measured zero vs null, tombstones, monotonic IDs and stranded PENDING handling covered. Connector validity, unarmed E6 and delayed OGS results tested. Status calls are offloaded; update branches checked against allowed refs; process cleanup and RAW12 pair/world publication exercised. |

### Prior findings disposition

| ID | Round 7 result |
|---|---|
| **F1** | **Closed offline; native credentials deferred.** Packaging/unit tests plus 60 policy decisions covered the `2750` directory, stable `0640` sentinel, read-only exclusive flock, stop-only permission, cooperative LM shutdown and inaccessible/held-lock denial. See N1. |
| **F2** | **Closed.** A corrupt ticket journal, failed marker writes or unresolved entries cannot silently erase recovery obligations across restarts. |
| **F3** | **Closed.** Unknown/corrupt host intent cannot certify prior MCU success; cleanup remains critical. Partial new F19 snapshot and malformed witness also failed closed. |
| **F4** | **Closed.** Failed/empty beam or ADC prechecks prevented guided calibration from arming. |
| **F5** | **Closed.** Invalid flat, dotted, nested and mixed calibration records, including ancestor/leaf conflicts, could not activate a calibration through a different import representation. |
| **F6** | **Closed.** Missing/invalid carry remained null in detail/history, valid explicit zero survived, including migration/recovery coverage. |
| **F7** | **Closed.** Web calls the GPL-3 worker via CLI/JSON. Production AST inspection, real subprocess output, a clean web-process import and failed-worker-exit tests all supported the boundary. |
| **F8** | **Closed.** Independently restarted boardd after live and owned-dry-beam operation on the fake framed port. Empty disarm evidence kept the latch; success required `strobe live off`, positive `strobe live` readback and `shot disarm`; the dry-owned path additionally required `beam off`. |
| **F9** | **Closed.** Actual worker output bound to both active mono revisions/witnesses; CAM0 refocus invalidated the stereo result and reimport of the unchanged file failed. |
| **F10** | **Closed.** Contradictory nested stereo holdout/world data rejected on direct and bulk paths; real positive accepted. |
| **F11** | **Closed.** With two real admission/OGS callback paths and only transport writes mocked, reversed/duplicate echoes assigned exactly **147 to A, 152 to B**; untagged reply dropped. Tombstone blocked replay, deleted ID was not reused, and a late reply did not modify a withheld replacement. |
| **F12** | **Closed.** Mono nested/summary failures, malformed evidence or inconsistent RMS could not validate directly or in bulk; the unrelated good camera remained usable. |
| **F13** | **Closed.** Unsupported coefficient counts/skew rejected, old eight-term model retained for export but deactivated at runtime. Real x64/Win32 readers accepted four/five terms without truncating a validated model. |
| **F14** | **Closed.** Nonliteral eligibility/metric flags did not authorize a send or valid zero. Independent trace: four malformed events withheld, three legitimate mock sends; missing vs measured zero remained distinct. |
| **F15** | **Closed.** 63-file whitespace gate passed and rejected the isolated EOF negative for the expected reason. |
| **F16** | **Closed, including same-version cancellation.** Refused BEGIN sent zero aborts; guarded abort reports the observed staged version, not a historical success. Cancelling a second 4,096-byte image of equal version but different SHA left the first image's SHA and uncertain APPLY intact. The first attempt's own matched boot evidence alone could certify it. |
| **F17** | **Closed.** Eight independent pairs of poll outcomes/completion orders respected the newer completed observation. A six-second deadline invalidated late status/slot/preflight; a genuinely fresh status restored **5.140 V**. |
| **F18** | **Closed.** Interrupted framed RAM transfer after **240 bytes**, zero APPLY calls. RECEIVING stayed pending; a later IDLE state with a historical installation did not certify that transfer and allowed a new explicit preflight. Suite also covered write failure at `APPLYING` vs `ACCEPTED`, live/disk agreement, and preservation of cleanup warnings. |
| **F19** | **Closed, including identical repeated failures.** C/Python controls above demonstrated truthful failed-not-installed recovery, durable byte-stable receipts, exact missing-evidence behavior and preserved success/cleanup barriers. |

## 2. Blocking findings

**None.** No unresolved blocker or failed applicable Wave 2 gate for the identified candidate.

## 3. Non-blocking findings — post-prototype and on-Pi checks

- **N1 — Native credential check remains due before relying on installed service permissions.** Run `packaging/tests/test_camera_lock_permissions.py` on disposable root-capable Linux/Pi 5 with systemd-tmpfiles and util-linux. Policy evaluation and host mocks do not demonstrate effective Linux user/group/flock behavior. The owner accepted this Windows deferral (reported WSL `0x80070569`); no Linux execution is claimed.
- **N2 — Closed.** API docs use `mat_flat` and document the configured operator token/PIN and Option A origin/media checks.
- **N3 — Deployed OGS echo.** Confirm what the installed simulator echoes for delayed results. The tested fallback drops ambiguous carries rather than guessing; there was no real simulator connection.
- **Protocol limit, not an additional blocker:** UPD_STATUS identifies a staged version and byte counts, not an image SHA or global attempt ID. A repeated identical historical note with no observed transition remains uncertain by design. The host does not automatically reset or re-apply to manufacture evidence. Physical bring-up remains governed by `CAPABILITY_MATRIX.md`.

## Candidate inventory

Canonical size, SHA-256, path relative to `Software/pitrac-rpi5/`. Report excluded.

<details><summary>All 63 changed files</summary>

```text
  34059  b0e75e662718fb9007cf6f37ce33e0a297a35be243f9af84771b1a984a4f28ca  Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py
  19295  d88a58fc6b1396b6c92b8e1c60dc883433cb39d54ee0870ee31340c187f858b7  Software/LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py
   9655  c33261a310c07feb89eb408eaea6f592b193e9ee16a1129c29a1fd2742ece153  Software/boardd/README.md
  70996  5f9542838aa19922056de14c19b47a4c046cbcc368e763947eeeee714442e797  Software/boardd/pitrac_boardd/daemon.py
  18700  d375718cfc0412abf9da052fab1ae2e96a613c9c66c14013ed1dad0d11257c3e  Software/boardd/pitrac_boardd/leases.py
  53310  06f9698eef4837bd26270b03d42a9fb7d9bedcf35dc04da6b105e94705796d13  Software/boardd/pitrac_boardd/ota.py
  10943  5e980bee30ca120cd48bb4231cd5a214ca933fbc56bf8489d3ba6fd40a2f8814  Software/boardd/pitrac_boardd/ticket_journal.py
 142316  ae2a0fa3e60cc807464fa5ba53243878f1977fd3c2ad2d51cc645389f0174659  Software/boardd/tests/test_pitrac_boardd.py
  19067  49bd8bd14bb7be0a0ce9310ffe88eea367ea9a4e415f1d4d453ee7959ba6d531  Software/web-server/API_DOCUMENTATION.md
   6722  7eeaa7da89fb3463ce2ddc9e8d814c883ba126575e4a01ed96e33d8a121775ae  Software/web-server/CONFIGURATIONS.md
  49892  a7f721e91d7364ed571b5947cbd9fda8e88978a79dd5d980249fc2d7cd5e645a  Software/web-server/config_manager.py
   2152  cc68124b597e9f60d18ef0745f3f36f325d699e26094494913409c4b1a14970b  Software/web-server/db/database.py
   1197  97d48aa189124fde04623254b0247e954da89fe388428eef19feb661e771b626  Software/web-server/db/migrations/006_board_v4_event_tombstones.sql
    447  391713450ddc2efa224b0371962644ff670bc78098f9708b4bb316a6683d102a  Software/web-server/db/migrations/007_board_v4_carry_validity.sql
    706  aa263388e8534e37b830e43df84e0118d8d137c1022ae53c915516a7beca642a  Software/web-server/db/migrations/008_board_v4_monotonic_shot_ids.sql
  26794  82dd1246bf48f50eb5baefd5060d6f800be99f0a9053793493b9c423482018d5  Software/web-server/db/repositories.py
   6466  aad9792127b24af8fa336d93b249f88444ff41224b049b6f76f1114da42e5a0e  Software/web-server/hardware_profile.py
  12979  009d292d91d4b7ddc42c49eaf53b798f83c9db937f33031cda908f5f7c440166  Software/web-server/pitrac_manager.py
 136957  97e497d7be4d0fccbf255656871e6293cac90c9b7cd401123e670b23c4683b59  Software/web-server/server.py
   7901  0b98b52b57aeab62349268e206d01aab87ba679159eecb77b77da1826dcf2f62  Software/web-server/shot_admission.py
   2473  63060bdd5ef2a06445b9622bc2b270b1e5fc2a6db77be7ca8d385f0b41704d07  Software/web-server/sim_interface.py
  21730  096e7d262274890082dc5f7aaaf89b3b5a0d3b52f25d6e5e5908768a0d1d960d  Software/web-server/sim_manager.py
   6857  346c9bf65d7bf30c9f1758624f48086823eb499304a288762d16ffff3e241afe  Software/web-server/sims/e6_sim.py
   4800  46b8c264d9a92cf7ceca8e1857c9f177977f7fb15613dc891d02b84ffa0335d8  Software/web-server/sims/gspro_sim.py
   7664  0edc3823bacce69a3145a98c8d60b2346076508db2e88189898527922cc9e7d0  Software/web-server/sims/ogs_sim.py
  48198  bb58dce2184f31f4b1d0294bfe5487b1c044bb6a4b164279b357c087518bba99  Software/web-server/static/js/board_v4.js
  13633  666eeb5140a38c22674ee549f960513a458abd72e356d560f420fa7c5bb404cc  Software/web-server/static/js/common.js
  18295  c67cd8681d6e8de6475a6f67ec9b84ca6f4605ed9d1b9d8c94b39cd454de5eaf  Software/web-server/static/js/distortion_calibration.js
  36008  c209674d05fe2cb5a2b4823f37e4f6635eca24b8d3c2c74657f8cbeee2184af8  Software/web-server/static/js/pico.js
  10565  d8c5fdb64715389449fbe5aad8635d3fd6074b6cae8e485a4d3998a6fe8a6219  Software/web-server/static/js/testing.js
  41551  c60b1ae5401fd919c7e997baf1f1dfa4e1940e29c699e8e005707c584a08d26d  Software/web-server/strobe_calibration_manager.py
  10251  8749e5678ef530762037568d1fd284082e5affba7dce0e97c776ff177d602e0e  Software/web-server/templates/base.html
  26850  1b802c1ee39787369edd9a25351024ea6eb13c0c836dbcefa97eacd35892d5c9  Software/web-server/templates/board_v4.html
  23295  4b5642b5b752e58538ae5731839e3250e39c236c18e5b610b7bbcf3c38cb74e7  Software/web-server/testing_tools_manager.py
   8009  91f8eb31fb4b0566b39bf464d583972fb4ab99490d281f402e19378467a845ac  Software/web-server/tests/board_v4_status.test.cjs
   3272  6db17565a844c353f4caa9a3f0180c25680b694255a8acb4023d659535958474  Software/web-server/tests/conftest.py
  38507  8338f4e10b66a03c5308792f93363924463a49a7017a0911dc8ef6f8b60ce42c  Software/web-server/tests/test_board_v4_integration.py
   2748  b476a529af8f56830bb6b65f2332adf0a70b3b4fbd01a3dd18dcaba934fa5937  Software/web-server/tests/test_camera_autodetect.py
  12435  6615c052343171389cebe424771d3c6fd88958e517262762ae55fba16372127e  Software/web-server/tests/test_camera_detector.py
  43006  68b49d58796a38b8ed3963e9898885f6c879f0f10e34064e7ace80bd29222628  Software/web-server/tests/test_config_manager.py
   6088  c3e3156cc03d4d89ca991405d7894faa95d3fdb57437e3e63c70f6cb19541138  Software/web-server/tests/test_database.py
  11353  529836fdcb2d916be0a021308d2614434a759adb253cab7a3f65441d1eaadb83  Software/web-server/tests/test_e6_sim.py
   8233  d9e6bead1912139fd943a45f3dc49dd795939e40b5e478f4438d66f430ec65b5  Software/web-server/tests/test_log_files.py
  18025  0b969ab7a840c29ab2595691268189d75b66a85e7f5dd5c5bc3be27c9412b73e  Software/web-server/tests/test_logs_api.py
  11308  6045226fed1aa691e4bf5b2ec803a87068ce8881cfe00a06e17b828c68ebc40b  Software/web-server/tests/test_ogs_sim.py
  17750  408a5fdd6051a844392354807ff2ce62a0153921ffda8e7063d70da511dcfc1a  Software/web-server/tests/test_pitrac_manager.py
   4524  8d7d550a61a42453d4088ed8092990b052fd74958bfe7be3d6eb7358820a63f5  Software/web-server/tests/test_shot_persistence.py
   9571  a95d36a4ab257082179c0617d3cf0b06bfbc4cd7ac027585b41a2e3c4b87d02e  Software/web-server/tests/test_sims_api.py
  13803  e238efd19d9480a1bb8f8b80d6a7f3facdc1b71092990a41a8cc1bcd09d89075  Software/web-server/tests/test_update_manager.py
 108602  8a966f85954c248dd2dc8d9f452e922dff0329189173b976eb10e5f7256b5061  Software/web-server/tests/test_wave2_remediation.py
  22573  27556ce4b07bc7a946f5d6e25a5f6bdbbc5a7725efc65c01016103bfb10dd0e0  Software/web-server/update_manager.py
  41068  1edd301f3eda628abc03acf8e96a4ca1a9ffca595371958ae3776a24cebe4cf6  Software/web-server/v2_board_manager.py
  39784  7c625d873700845108eb7a316a48d553f5c94378274788b5265255673402cfb6  Software/web-server/v2_calibration_importer.py
  47181  1402ac31e64332317d7e863924e16245e31475767db1393b0df82b70488ea03e  Software/web-server/v2_camera_manager.py
  37868  179b83d54caf756984d23e4218f09258156290cbf4919ba5381f120637a325db  packaging/build.sh
  14405  7cae072a1963c2f97465a4658034de040a05331ce3094ed8e3eac2f00dc16353  packaging/lib/hardware-profile.sh
    562  5ef8c001a8159de22cffbf7b7657ea9e8e6c07bc430fd6699b891ebc5ed38b7b  packaging/polkit/50-pitrac-board-lm-stop.rules
   1349  9e6a862648950f8d14e0fd1b6dcaeb1a92599afd92729f6b06da95a9ec38815c  packaging/templates/pitrac-boardd.service.template
   1837  678dbe69cfc8c2b4119720a307e0d6e04ee5aa90da5e380c7337dabc7a26ed85  packaging/templates/pitrac-camd.service.template
   1670  017a59e7c2e9d6587502941023beb72f30d74188cf8c25a72d6c3c3ef7358357  packaging/templates/pitrac-lm.service.template
   5080  6191b9c99f1d89be00f0d743f5d937701cd29f93437569302d4c52a9d8b79d7b  packaging/tests/test_camera_lock_permissions.py
  10994  95197e34c4e2b994c7ba378018022dd0a133c9b54200ac746e9c1ee30dd83669  packaging/tests/test_m0_installer.py
    680  bda62b558568eaffc0d0b7300750b849a689b4ba840e3e80bf3a0ab7a286d09b  packaging/tmpfiles/pitrac-v4.conf
```

</details>

## 4. Final verdict

Wave 2 passes the agreed offline prototype gate for tree `646a5114e3ef08d57dd3bff7c1a3c5e33499eab5`. The remaining on-Pi checks are not represented as completed.

VERDICT: PASS
